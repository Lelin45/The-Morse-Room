package com.morsenepal.board

import expo.modules.kotlin.Promise
import expo.modules.kotlin.exception.CodedException
import expo.modules.kotlin.functions.Coroutine
import expo.modules.kotlin.modules.Module
import expo.modules.kotlin.modules.ModuleDefinition
import expo.modules.kotlin.records.Field
import expo.modules.kotlin.records.Record
import expo.modules.kotlin.types.OptimizedRecord
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.withContext
import java.io.IOException
import kotlin.concurrent.thread

@OptimizedRecord
class BoardConnectOptions : Record {
  @Field var password: String = ""
}

@OptimizedRecord
class BoardRequestOptions : Record {
  @Field var method: String = "GET"
  @Field var path: String = ""
  @Field var body: String? = null
}

class MorseBoardModule : Module() {
  private val context get() = requireNotNull(appContext.reactContext) { "Android app context is unavailable." }
  private var link: BoardLink? = null
  @Volatile private var alive = false

  override fun definition() = ModuleDefinition {
    Name("MorseBoard")
    Events("onBoardEvent")

    OnCreate {
      alive = true
      link = BoardLink(context, ::emit)
    }
    OnDestroy {
      alive = false
      link?.disconnect()
      link = null
    }

    AsyncFunction("getStateAsync") { mapOf("supported" to true, "connected" to requireNotNull(link).connected()) }
    AsyncFunction("connectAsync") { options: BoardConnectOptions, promise: Promise ->
      val board = requireNotNull(link)
      // Looking for a board that is already joined can take a few seconds.
      thread(name = "morse-board-connect") { board.connect(options.password, promise) }
      Unit
    }
    AsyncFunction("disconnectAsync") { requireNotNull(link).disconnect() }
    AsyncFunction("requestAsync") Coroutine { options: BoardRequestOptions ->
      val board = requireNotNull(link)
      withContext(Dispatchers.IO) {
        try {
          val answer = board.request(options.method, options.path, options.body)
          mapOf("status" to answer.status, "body" to answer.body)
        } catch (error: IOException) {
          throw CodedException("ERR_BOARD_REQUEST", "The board did not answer.", error)
        }
      }
    }
  }

  private fun emit(event: Map<String, Any?>) {
    if (alive) try { sendEvent("onBoardEvent", event) } catch (_: Exception) { }
  }
}
