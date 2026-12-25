package com.twinscreen.app.data.stream

import android.util.Log
import android.view.Surface
import com.twinscreen.app.data.security.PairingException
import com.twinscreen.app.domain.model.StreamStats
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.currentCoroutineContext
import kotlinx.coroutines.isActive
import kotlinx.coroutines.withContext
import java.util.concurrent.CancellationException
import java.util.concurrent.atomic.AtomicInteger
import java.util.concurrent.atomic.AtomicReference

/**
 * @param screenSizeMm physical size of this screen (width, height in mm, current orientation),
 *   sent in the hello so the PC can draw the tablet to scale next to its monitors. 0 = unknown.
 * @param keyFor pairing key for the key id announced by the PC (null = not paired).
 */
class TwinScreenStreamClient(
    private val screenSizeMm: () -> Pair<Int, Int> = { 0 to 0 },
    private val keyFor: (String) -> ByteArray?,
) {
    private val control = ControlWriter()
    private val activeDecoder = AtomicReference<H264Decoder?>(null)

    /** Incremented by every session; only the newest one may own [control]. */
    private val sessionGeneration = AtomicInteger(0)

    fun sendTouch(action: Int, xNorm: Int, yNorm: Int) = control.touch(action, xNorm, yNorm)

    fun releaseDecoderSync() {
        activeDecoder.getAndSet(null)?.release()
    }

    fun close() {
        releaseDecoderSync()
        control.shutdown()
    }

    /** Shows the PC on [surface] until the link ends or the caller cancels. */
    suspend fun streamToSurface(
        hostIp: String,
        port: Int,
        surface: Surface,
        onStats: (StreamStats) -> Unit,
        onError: (message: String, needsUser: Boolean) -> Unit,
    ) = withContext(Dispatchers.IO) {
        val generation = sessionGeneration.incrementAndGet()
        val session = StreamSession(
            hostIp, port, surface, control, activeDecoder, screenSizeMm, keyFor, onStats,
            isCurrent = { generation == sessionGeneration.get() },
        )
        try {
            session.run()
        } catch (ex: Exception) {
            Log.w("TwinScreen", "Stream ended: ${ex.javaClass.simpleName}: ${ex.message}")
            if (currentCoroutineContext().isActive && ex !is CancellationException) {
                onError(ex.message ?: "Conexión perdida", ex is PairingException)
            }
        }
    }
}
