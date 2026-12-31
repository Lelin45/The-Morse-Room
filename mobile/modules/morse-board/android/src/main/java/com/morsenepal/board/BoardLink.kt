package com.morsenepal.board

import android.content.Context
import android.net.ConnectivityManager
import android.net.Network
import android.net.NetworkCapabilities
import android.net.NetworkRequest
import android.net.wifi.WifiManager
import android.net.wifi.WifiNetworkSpecifier
import android.os.Build
import android.os.Handler
import android.os.Looper
import android.os.PatternMatcher
import androidx.annotation.RequiresApi
import expo.modules.kotlin.Promise
import expo.modules.kotlin.exception.CodedException
import java.util.concurrent.atomic.AtomicBoolean

/**
 * The Wi-Fi connection to one board.
 *
 * Android 10 and later can join a network for a single app. The phone keeps using its normal internet, and it does not
 * drop the board's network for having none. Android shows its own window where the person chooses the board.
 * A phone that already joined the board's Wi-Fi in the settings is used as it is.
 */
internal class BoardLink(context: Context, private val emit: (Map<String, Any?>) -> Unit) {
  private val app = context.applicationContext
  private val connectivity = app.getSystemService(Context.CONNECTIVITY_SERVICE) as ConnectivityManager
  private val main = Handler(Looper.getMainLooper())
  private val lock = Any()
  private var callback: ConnectivityManager.NetworkCallback? = null
  private var pending: Reply? = null
  private var network: Network? = null

  private class Reply(private val promise: Promise) {
    private val done = AtomicBoolean(false)
    fun ok() { if (done.compareAndSet(false, true)) promise.resolve(mapOf("connected" to true)) }
    fun fail(message: String) { if (done.compareAndSet(false, true)) promise.reject(CodedException("ERR_BOARD_LINK", message, null)) }
  }

  fun connected(): Boolean = synchronized(lock) { network } != null

  fun request(method: String, path: String, body: String?): BoardAnswer {
    val current = synchronized(lock) { network } ?: throw IllegalStateException("Connect to the board first.")
    return BoardHttp.request(current, method, path, body)
  }

  /** Runs on a background thread. */
  fun connect(password: String, promise: Promise) {
    val reply = Reply(promise)
    disconnect()
    val joined = findJoinedBoard()
    if (joined != null) {
      watchJoined(joined, reply)
      return
    }
    val wifi = app.getSystemService(Context.WIFI_SERVICE) as? WifiManager
    when {
      wifi == null -> reply.fail("This device has no Wi-Fi.")
      !wifi.isWifiEnabled -> reply.fail("Turn on Wi-Fi first, then press Connect again.")
      Build.VERSION.SDK_INT < Build.VERSION_CODES.Q ->
        reply.fail("Open the Wi-Fi settings, join LoRaChat-…, then come back and press Connect again.")
      else -> joinForThisApp(password, reply)
    }
  }

  fun disconnect() {
    val (old, waiting) = synchronized(lock) {
      val result = callback to pending
      callback = null; pending = null; network = null
      result
    }
    if (old != null) try { connectivity.unregisterNetworkCallback(old) } catch (_: IllegalArgumentException) { /* Already gone. */ }
    waiting?.fail("Connecting was stopped.")
  }

  @Suppress("DEPRECATION") // The replacement needs a callback for every network, just to look once.
  private fun findJoinedBoard(): Network? = connectivity.allNetworks.firstOrNull { candidate ->
    connectivity.getNetworkCapabilities(candidate)?.hasTransport(NetworkCapabilities.TRANSPORT_WIFI) == true && isBoard(candidate)
  }

  private fun isBoard(candidate: Network): Boolean = try {
    val answer = BoardHttp.request(candidate, "GET", "/api/poll?since=4294967295", null, 2000)
    answer.status == 200 && answer.body.startsWith("{\"node\":")
  } catch (_: Exception) { false }

  private fun wifiRequest() = NetworkRequest.Builder()
    .addTransportType(NetworkCapabilities.TRANSPORT_WIFI)
    .removeCapability(NetworkCapabilities.NET_CAPABILITY_INTERNET)

  private fun watchJoined(joined: Network, reply: Reply) {
    val watcher = object : ConnectivityManager.NetworkCallback() {
      override fun onLost(lost: Network) { if (lost == joined) dropped(this) }
    }
    synchronized(lock) { callback = watcher; network = joined }
    connectivity.registerNetworkCallback(wifiRequest().build(), watcher, main)
    reply.ok()
  }

  @RequiresApi(Build.VERSION_CODES.Q)
  private fun joinForThisApp(password: String, reply: Reply) {
    val board = WifiNetworkSpecifier.Builder()
      .setSsidPattern(PatternMatcher(SSID_PREFIX, PatternMatcher.PATTERN_PREFIX))
      .apply { if (password.isNotEmpty()) setWpa2Passphrase(password) }
      .build()
    val joining = object : ConnectivityManager.NetworkCallback() {
      override fun onAvailable(available: Network) {
        synchronized(lock) {
          if (callback !== this) return
          network = available; pending = null
        }
        reply.ok()
      }
      override fun onUnavailable() {
        synchronized(lock) { if (callback === this) { callback = null; pending = null; network = null } }
        reply.fail("No board was connected. Check that the board is on and near you, and the Wi-Fi password.")
      }
      override fun onLost(lost: Network) = dropped(this)
    }
    synchronized(lock) { callback = joining; pending = reply }
    try {
      connectivity.requestNetwork(wifiRequest().setNetworkSpecifier(board).build(), joining, main, JOIN_TIMEOUT_MS)
    } catch (error: RuntimeException) {
      synchronized(lock) { if (callback === joining) { callback = null; pending = null } }
      reply.fail("Android could not start the connection. Close other apps that use Wi-Fi and try again.")
    }
  }

  private fun dropped(source: ConnectivityManager.NetworkCallback) {
    synchronized(lock) {
      if (callback !== source || network == null) return
      callback = null; network = null
    }
    try { connectivity.unregisterNetworkCallback(source) } catch (_: IllegalArgumentException) { /* Already gone. */ }
    emit(mapOf("kind" to "link", "state" to "disconnected", "message" to "The connection to the board was lost."))
  }

  private companion object {
    const val SSID_PREFIX = "LoRaChat-"
    const val JOIN_TIMEOUT_MS = 90_000
  }
}
