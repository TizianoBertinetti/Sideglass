package com.twinscreen.app.data.stream

import android.util.Log
import com.twinscreen.app.domain.model.StreamStats

/** Tamaño y cuadros por segundo que anunció la PC. */
internal data class StreamFormat(val width: Int = 1664, val height: Int = 1040, val fps: Int = 60)

/** Junta lo recibido y arma los números de la pantalla una vez por segundo. */
internal class StatsWindow(private val transport: String) {
    private var bytes = 0L
    private var drops = 0
    private var startMs = System.currentTimeMillis()

    fun onFrame(size: Int) {
        bytes += size
    }

    fun onLoss() {
        drops++
    }

    /** Null until the second is over. [fecCount] is only read then. */
    fun takeIfDue(decoder: H264Decoder?, format: StreamFormat, queueMs: Int = 0, fecCount: () -> Int = { 0 }): StreamStats? {
        val now = System.currentTimeMillis()
        val elapsed = now - startMs
        if (elapsed < WINDOW_MS) return null
        val rendered = decoder?.takeRenderedFrames() ?: 0
        val skipped = decoder?.takeDroppedFrames() ?: 0
        val decodeMs = decoder?.takeAvgDecodeLatencyMs() ?: 0f
        val fps = (rendered * 1000L / elapsed).toInt()
        val kbps = (bytes * 8L / elapsed).toInt()
        Log.i(
            "TwinScreen",
            "stats $transport fps=$fps kbps=$kbps decode=${"%.1f".format(decodeMs)}ms " +
                "skippedOld=$skipped netDrops=$drops fec=${fecCount()} codec=${decoder?.codecName}",
        )
        bytes = 0L
        drops = 0
        startMs = now
        return StreamStats(
            format.width, format.height, format.fps, fps, kbps, transport, decodeMs, decoder?.codecName ?: "",
            netQueueMs = queueMs,
        )
    }

    private companion object {
        const val WINDOW_MS = 1000L
    }
}
