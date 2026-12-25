package com.twinscreen.app.ui.screens.display

import android.content.BroadcastReceiver
import android.content.Context
import android.content.Intent
import android.content.IntentFilter
import android.view.Surface
import androidx.compose.runtime.Composable
import androidx.compose.runtime.DisposableEffect
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.ui.platform.LocalContext
import androidx.core.content.ContextCompat
import com.twinscreen.app.data.stream.TwinScreenStreamClient
import com.twinscreen.app.domain.model.HostEndpoint
import com.twinscreen.app.domain.model.StreamStats
import java.util.concurrent.atomic.AtomicReference
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.Job
import kotlinx.coroutines.channels.Channel
import kotlinx.coroutines.delay
import kotlinx.coroutines.isActive
import kotlinx.coroutines.withContext
import kotlinx.coroutines.withTimeoutOrNull

internal class TouchQueue {
    val actionChannel = Channel<Triple<Int, Int, Int>>(Channel.UNLIMITED)
    val pendingMove = AtomicReference<Pair<Int, Int>?>(null)
    val wakeupChannel = Channel<Unit>(Channel.CONFLATED)

    fun enqueueAction(action: Int, xNorm: Int, yNorm: Int) {
        if (action == 2) {
            pendingMove.set(null)
        }
        actionChannel.trySend(Triple(action, xNorm, yNorm))
        wakeupChannel.trySend(Unit)
    }

    fun enqueueMove(xNorm: Int, yNorm: Int) {
        pendingMove.set(xNorm to yNorm)
        wakeupChannel.trySend(Unit)
    }
}

internal data class StreamSurfaceState(
    val surface: Surface?,
    val surfaceCount: Int,
    val cableOut: Boolean,
)

internal data class StreamSessionCallbacks(
    val onStats: (StreamStats) -> Unit,
    val onReconnectingChange: (Int?) -> Unit,
    val onSearchingWifiChange: (Boolean) -> Unit,
    val findOverWifi: suspend (keyId: String) -> HostEndpoint?,
    val onSwitchHost: (HostEndpoint) -> Unit,
    val onDisconnect: (String?) -> Unit,
)

@Composable
internal fun TouchSenderEffect(
    streamClient: TwinScreenStreamClient,
    touchQueue: TouchQueue,
) {
    DisposableEffect(streamClient) {
        onDispose { streamClient.close() }
    }

    LaunchedEffect(streamClient) {
        withContext(Dispatchers.IO) {
            var lastMoveSentMs = 0L
            while (isActive) {
                var drainedAction = false
                while (true) {
                    val ev = touchQueue.actionChannel.tryReceive().getOrNull() ?: break
                    streamClient.sendTouch(ev.first, ev.second, ev.third)
                    drainedAction = true
                }
                val mv = touchQueue.pendingMove.get()
                if (mv != null) {
                    val elapsed = System.currentTimeMillis() - lastMoveSentMs
                    if (elapsed >= 10L) {
                        if (touchQueue.pendingMove.compareAndSet(mv, null)) {
                            streamClient.sendTouch(1, mv.first, mv.second)
                            lastMoveSentMs = System.currentTimeMillis()
                        }
                    } else {
                        withTimeoutOrNull(10L - elapsed) { touchQueue.wakeupChannel.receive() }
                    }
                } else if (!drainedAction) {
                    touchQueue.wakeupChannel.receive()
                }
            }
        }
    }
}

@Composable
internal fun UsbDisconnectEffect(
    host: HostEndpoint,
    overUsb: Boolean,
    onCableOut: () -> Unit,
) {
    val context = LocalContext.current
    // Android tells at once that the cable is out; the connection itself takes up to 10 s to notice.
    DisposableEffect(host) {
        val receiver = object : BroadcastReceiver() {
            override fun onReceive(context: Context, intent: Intent) {
                onCableOut()
            }
        }
        if (overUsb) {
            ContextCompat.registerReceiver(
                context,
                receiver,
                IntentFilter(Intent.ACTION_POWER_DISCONNECTED),
                ContextCompat.RECEIVER_NOT_EXPORTED,
            )
        }
        onDispose { if (overUsb) context.unregisterReceiver(receiver) }
    }
}

@Composable
internal fun StreamSessionEffect(
    host: HostEndpoint,
    surfaceState: StreamSurfaceState,
    streamClient: TwinScreenStreamClient,
    streamJob: AtomicReference<Job?>,
    hostKeyId: AtomicReference<String>,
    callbacks: StreamSessionCallbacks,
) {
    val overUsb = host.ip == "127.0.0.1"
    LaunchedEffect(host, surfaceState.surface, surfaceState.surfaceCount, surfaceState.cableOut) {
        streamJob.set(coroutineContext[Job])
        val currentSurface = surfaceState.surface ?: return@LaunchedEffect
        if (surfaceState.cableOut) {
            if (!switchToWifi(hostKeyId, callbacks)) {
                callbacks.onDisconnect("Se desconectó el cable y la PC no apareció por Wi-Fi")
            }
            return@LaunchedEffect
        }
        var attempt = 0
        val maxRetries = 3
        callbacks.onReconnectingChange(null)
        while (isActive) {
            var lastError: String? = null
            var needsUser = false
            streamClient.streamToSurface(
                hostIp = host.ip,
                port = host.port,
                surface = currentSurface,
                onStats = {
                    callbacks.onReconnectingChange(null)
                    if (it.currentFps > 0) attempt = 0
                    callbacks.onStats(it)
                },
                onError = { err, fatal ->
                    lastError = err
                    needsUser = fatal
                },
            )
            if (!isActive) break
            attempt++
            // The first retry tells a short cut from a dead link. Before giving up: a cable that stopped
            // working can look like an old version (the handshake never gets an answer).
            if (overUsb && attempt == 2 && switchToWifi(hostKeyId, callbacks)) break
            // Pairing and version problems need the user. One retry only: over USB the key may still
            // be on its way when the app opens.
            if (attempt > maxRetries || (needsUser && attempt > 1)) {
                callbacks.onDisconnect(lastError ?: "Conexión perdida")
                break
            }
            callbacks.onReconnectingChange(attempt)
            delay(if (overUsb && attempt == 1) 300 else 1500)
        }
    }
}

/** Looks for the PC of this session on the Wi-Fi network and moves there. */
private suspend fun switchToWifi(
    hostKeyId: AtomicReference<String>,
    callbacks: StreamSessionCallbacks,
): Boolean {
    val keyId = hostKeyId.get()
    if (keyId.isEmpty()) return false
    callbacks.onReconnectingChange(null)
    callbacks.onSearchingWifiChange(true)
    val wifiHost = try {
        callbacks.findOverWifi(keyId)
    } finally {
        callbacks.onSearchingWifiChange(false)
    }
    wifiHost?.let(callbacks.onSwitchHost)
    return wifiHost != null
}
