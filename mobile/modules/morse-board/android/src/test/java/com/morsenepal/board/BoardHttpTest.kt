package com.morsenepal.board

import java.io.ByteArrayInputStream
import java.io.IOException
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertThrows
import org.junit.Assert.assertTrue
import org.junit.Test

class BoardHttpTest {
  @Test fun allowsOnlyTheBoardApi() {
    for (path in listOf("/api/poll", "/api/poll?since=0", "/api/poll?since=4294967295", "/api/lora")) assertTrue(path, BoardHttp.allowed("GET", path))
    for (path in listOf("/api/send", "/api/mode", "/api/morse", "/api/lora")) assertTrue(path, BoardHttp.allowed("POST", path))
    for (path in listOf("", "/", "/api/send", "/api/poll?since=x", "/api/poll?since=1&a=b", "/api/lora/../x", "@example.com/api/lora", "/api/lora\n")) {
      assertFalse(path, BoardHttp.allowed("GET", path))
    }
    assertFalse(BoardHttp.allowed("POST", "/api/poll"))
    assertFalse(BoardHttp.allowed("PUT", "/api/lora"))
  }

  @Test fun readsTextAndStopsAtTheLimit() {
    assertEquals("नमस्ते", BoardHttp.readLimited(ByteArrayInputStream("नमस्ते".toByteArray())))
    assertThrows(IOException::class.java) { BoardHttp.readLimited(ByteArrayInputStream(ByteArray(20)), 10) }
  }
}
