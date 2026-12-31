package com.morsenepal.board

import android.net.Network
import java.io.ByteArrayOutputStream
import java.io.IOException
import java.io.InputStream
import java.net.HttpURLConnection
import java.net.URL

internal data class BoardAnswer(val status: Int, val body: String)

/** The few requests the board understands (hardware/lora-chat/main/web.c). */
internal object BoardHttp {
  private const val ADDRESS = "http://192.168.4.1"
  private const val MAX_ANSWER = 512 * 1024
  const val MAX_BODY = 1536
  private val GET = Regex("^/api/(lora|poll(\\?since=[0-9]{1,10})?)$")
  private val POST = Regex("^/api/(send|mode|morse|lora)$")

  fun allowed(method: String, path: String): Boolean = when (method) {
    "GET" -> GET.matches(path)
    "POST" -> POST.matches(path)
    else -> false
  }

  fun request(network: Network, method: String, path: String, body: String?, timeoutMs: Int = 5000): BoardAnswer {
    require(allowed(method, path)) { "This board request is unavailable." }
    val connection = network.openConnection(URL(ADDRESS + path)) as HttpURLConnection
    try {
      connection.requestMethod = method
      connection.connectTimeout = timeoutMs
      connection.readTimeout = timeoutMs
      connection.useCaches = false
      connection.instanceFollowRedirects = false
      // A kept connection could be dead after the board restarts, and Android would then quietly repeat the request.
      connection.setRequestProperty("Connection", "close")
      if (method == "POST") {
        val bytes = (body ?: "").toByteArray(Charsets.UTF_8)
        require(bytes.size <= MAX_BODY) { "Message too long" }
        connection.doOutput = true
        connection.setRequestProperty("Content-Type", "application/x-www-form-urlencoded")
        connection.setFixedLengthStreamingMode(bytes.size)
        connection.outputStream.use { it.write(bytes) }
      }
      val status = connection.responseCode
      val stream = if (status >= 400) connection.errorStream else connection.inputStream
      return BoardAnswer(status, stream?.use(::readLimited) ?: "")
    } finally {
      connection.disconnect()
    }
  }

  fun readLimited(stream: InputStream, limit: Int = MAX_ANSWER): String {
    val output = ByteArrayOutputStream()
    val buffer = ByteArray(8192)
    while (true) {
      val count = stream.read(buffer)
      if (count < 0) break
      if (output.size() + count > limit) throw IOException("The board sent too much data.")
      output.write(buffer, 0, count)
    }
    return output.toString("UTF-8")
  }
}
