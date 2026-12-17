package com.twinscreen.app.ui.screens.display

import android.view.Surface
import android.view.SurfaceHolder
import android.view.SurfaceView
import androidx.compose.animation.AnimatedVisibility
import androidx.compose.foundation.background
import androidx.compose.foundation.gestures.awaitEachGesture
import androidx.compose.foundation.gestures.awaitFirstDown
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.aspectRatio
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.material3.Button
import androidx.compose.material3.ButtonDefaults
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.OutlinedButton
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.runtime.DisposableEffect
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.rememberUpdatedState
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.input.pointer.pointerInput
import androidx.compose.ui.layout.onSizeChanged
import androidx.compose.ui.platform.LocalDensity
import androidx.compose.ui.unit.IntSize
import androidx.compose.ui.unit.dp
import androidx.compose.ui.viewinterop.AndroidView
import com.twinscreen.app.data.stream.TwinScreenStreamClient
import com.twinscreen.app.domain.model.HostEndpoint
import com.twinscreen.app.domain.model.StreamStats
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.channels.Channel
import kotlinx.coroutines.delay
import kotlinx.coroutines.isActive
import kotlinx.coroutines.withContext
import kotlinx.coroutines.withTimeoutOrNull
import java.util.Locale
import java.util.concurrent.atomic.AtomicReference

@Composable
fun DisplayScreen(
    host: HostEndpoint,
    onDisconnect: (String?) -> Unit,
    modifier: Modifier = Modifier,
) {
    var surface by remember { mutableStateOf<Surface?>(null) }
    var stats by remember { mutableStateOf(StreamStats()) }
    var showOverlay by remember { mutableStateOf(false) }
    var showHint by remember { mutableStateOf(true) }
    var touchEnabled by remember { mutableStateOf(true) }
    var reconnectingAttempt by remember { mutableStateOf<Int?>(null) }
    var viewSize by remember { mutableStateOf(IntSize.Zero) }

    val streamClient = remember { TwinScreenStreamClient() }
    val actionChannel = remember { Channel<Triple<Int, Int, Int>>(Channel.UNLIMITED) }
    val pendingMove = remember { AtomicReference<Pair<Int, Int>?>(null) }
    val wakeupChannel = remember { Channel<Unit>(Channel.CONFLATED) }
    val touchEnabledState by rememberUpdatedState(touchEnabled)
    val density = LocalDensity.current

    fun enqueueAction(action: Int, xNorm: Int, yNorm: Int) {
        if (action == 2) {
            pendingMove.set(null)
        }
        actionChannel.trySend(Triple(action, xNorm, yNorm))
        wakeupChannel.trySend(Unit)
    }

    DisposableEffect(streamClient) {
        onDispose { streamClient.close() }
    }

    LaunchedEffect(streamClient) {
        withContext(Dispatchers.IO) {
            var lastMoveSentMs = 0L
            while (isActive) {
                var drainedAction = false
                while (true) {
                    val ev = actionChannel.tryReceive().getOrNull() ?: break
                    streamClient.sendTouch(ev.first, ev.second, ev.third)
                    drainedAction = true
                }
                val mv = pendingMove.get()
                if (mv != null) {
                    val elapsed = System.currentTimeMillis() - lastMoveSentMs
                    if (elapsed >= 10L) {
                        if (pendingMove.compareAndSet(mv, null)) {
                            streamClient.sendTouch(1, mv.first, mv.second)
                            lastMoveSentMs = System.currentTimeMillis()
                        }
                    } else {
                        withTimeoutOrNull(10L - elapsed) { wakeupChannel.receive() }
                    }
                } else if (!drainedAction) {
                    wakeupChannel.receive()
                }
            }
        }
    }

    LaunchedEffect(Unit) {
        delay(3000)
        showHint = false
    }

    LaunchedEffect(host, surface) {
        val currentSurface = surface ?: return@LaunchedEffect
        var attempt = 0
        val maxRetries = 3
        while (isActive) {
            var lastError: String? = null
            streamClient.streamToSurface(
                hostIp = host.ip,
                port = host.port,
                surface = currentSurface,
                onStats = {
                    reconnectingAttempt = null
                    if (it.currentFps > 0) attempt = 0
                    stats = it
                },
                onError = { err -> lastError = err },
            )
            if (!isActive) break
            attempt++
            if (attempt > maxRetries) {
                onDisconnect(lastError ?: "Conexión perdida")
                break
            }
            reconnectingAttempt = attempt
            delay(1500)
        }
    }

    val videoRatio = if (stats.width > 0 && stats.height > 0) {
        stats.width.toFloat() / stats.height.toFloat()
    } else {
        null
    }

    Box(
        modifier = modifier
            .fillMaxSize()
            .background(Color.Black),
    ) {
        Box(
            modifier = Modifier
                .align(Alignment.Center)
                .then(
                    if (videoRatio != null) {
                        Modifier.aspectRatio(videoRatio, matchHeightConstraintsFirst = false)
                    } else {
                        Modifier.fillMaxSize()
                    },
                )
                .onSizeChanged { viewSize = it }
                .pointerInput(Unit) {
                    val scrollStepPx = with(density) { 12.dp.toPx() }
                    val dragSlopPx = with(density) { 6.dp.toPx() }
                    awaitEachGesture {
                        val firstDown = awaitFirstDown(requireUnconsumed = true)
                        val w = viewSize.width.coerceAtLeast(1)
                        val h = viewSize.height.coerceAtLeast(1)

                        fun normX(px: Float): Int = ((px / w) * 65535f).toInt().coerceIn(0, 65535)
                        fun normY(py: Float): Int = ((py / h) * 65535f).toInt().coerceIn(0, 65535)

                        var isMultiTouch = false
                        var didTwoFingerScroll = false
                        var twoFingerLastY: Float? = null
                        var prevPressedCount = 1
                        var twoFingerAccumY = 0f
                        var sentDown = false
                        val downTimeMs = System.currentTimeMillis()
                        val downX = firstDown.position.x
                        val downY = firstDown.position.y
                        var lastX = normX(downX)
                        var lastY = normY(downY)

                        try {
                            while (true) {
                                val event = if (!sentDown && !isMultiTouch && touchEnabledState) {
                                    val rem = 35L - (System.currentTimeMillis() - downTimeMs)
                                    if (rem > 0L) {
                                        val ev = withTimeoutOrNull(rem) { awaitPointerEvent() }
                                        if (ev == null) {
                                            enqueueAction(0, normX(downX), normY(downY))
                                            sentDown = true
                                            continue
                                        }
                                        ev
                                    } else {
                                        enqueueAction(0, normX(downX), normY(downY))
                                        sentDown = true
                                        awaitPointerEvent()
                                    }
                                } else {
                                    awaitPointerEvent()
                                }
                                val pressedChanges = event.changes.filter { it.pressed }
                                val pressed = pressedChanges.size
                                if (pressed >= 2) {
                                    isMultiTouch = true
                                    if (sentDown) {
                                        sentDown = false
                                        enqueueAction(2, lastX, lastY)
                                    }
                                    val pair = pressedChanges.take(2)
                                    val avgY = (pair[0].position.y + pair[1].position.y) * 0.5f
                                    if (pressed != prevPressedCount) {
                                        twoFingerLastY = avgY
                                    } else {
                                        val prevY = twoFingerLastY
                                        twoFingerLastY = avgY
                                        if (prevY != null) {
                                            twoFingerAccumY += (avgY - prevY)
                                            if (kotlin.math.abs(twoFingerAccumY) >= scrollStepPx) {
                                                didTwoFingerScroll = true
                                                val steps = (twoFingerAccumY / scrollStepPx).toInt()
                                                twoFingerAccumY -= steps * scrollStepPx
                                                val wheelDelta = (steps * 120).coerceIn(-32000, 32000)
                                                if (touchEnabledState && wheelDelta != 0) {
                                                    enqueueAction(
                                                        4,
                                                        lastX,
                                                        (32768 + wheelDelta).coerceIn(0, 65535),
                                                    )
                                                }
                                            }
                                        }
                                    }
                                } else {
                                    twoFingerLastY = null
                                }
                                prevPressedCount = pressed

                                val mainChange = event.changes.firstOrNull { it.id == firstDown.id }
                                if (mainChange != null) {
                                    lastX = normX(mainChange.position.x)
                                    lastY = normY(mainChange.position.y)
                                    if (mainChange.pressed && !isMultiTouch && touchEnabledState) {
                                        val movedFar = kotlin.math.hypot(
                                            (mainChange.position.x - downX).toDouble(),
                                            (mainChange.position.y - downY).toDouble(),
                                        ) >= dragSlopPx
                                        if (!sentDown && (movedFar || System.currentTimeMillis() - downTimeMs >= 35L)) {
                                            enqueueAction(0, normX(downX), normY(downY))
                                            sentDown = true
                                        }
                                        if (sentDown) {
                                            pendingMove.set(lastX to lastY)
                                            wakeupChannel.trySend(Unit)
                                        }
                                    }
                                }
                                if (pressed == 0) {
                                    if (isMultiTouch) {
                                        if (!didTwoFingerScroll) {
                                            showOverlay = !showOverlay
                                        }
                                    } else if (touchEnabledState) {
                                        if (!sentDown) {
                                            enqueueAction(0, lastX, lastY)
                                        }
                                        enqueueAction(2, lastX, lastY)
                                        sentDown = false
                                    }
                                    break
                                }
                            }
                        } finally {
                            if (sentDown) {
                                enqueueAction(2, lastX, lastY)
                                sentDown = false
                            }
                        }
                    }
                },
        ) {
            AndroidView(
                modifier = Modifier.fillMaxSize(),
                factory = { context ->
                    SurfaceView(context).apply {
                        keepScreenOn = true
                        holder.addCallback(object : SurfaceHolder.Callback {
                            override fun surfaceCreated(holder: SurfaceHolder) {
                                surface = holder.surface
                            }

                            override fun surfaceChanged(
                                holder: SurfaceHolder,
                                format: Int,
                                width: Int,
                                height: Int,
                            ) {
                                surface = holder.surface
                            }

                            override fun surfaceDestroyed(holder: SurfaceHolder) {
                                streamClient.releaseDecoderSync()
                                surface = null
                            }
                        })
                    }
                },
            )
        }

        // Discreet corner button to toggle HUD
        OutlinedButton(
            onClick = { showOverlay = !showOverlay },
            modifier = Modifier
                .align(Alignment.TopEnd)
                .padding(12.dp),
            colors = ButtonDefaults.outlinedButtonColors(
                containerColor = Color(0x66161B22),
                contentColor = Color.White,
            ),
        ) {
            Text(if (showOverlay) "Ocultar" else "HUD")
        }

        AnimatedVisibility(
            visible = showHint && !showOverlay,
            modifier = Modifier
                .align(Alignment.BottomCenter)
                .padding(bottom = 24.dp),
        ) {
            Text(
                text = "Tocá con 2 dedos (o HUD) para ver estadísticas y opciones",
                color = Color.White,
                style = MaterialTheme.typography.bodySmall,
                modifier = Modifier
                    .background(Color(0xAA161B22), RoundedCornerShape(10.dp))
                    .padding(horizontal = 14.dp, vertical = 8.dp),
            )
        }

        if (reconnectingAttempt != null) {
            Text(
                text = "Reconectando (${reconnectingAttempt}/3)...",
                color = Color.White,
                style = MaterialTheme.typography.bodyMedium,
                modifier = Modifier
                    .align(Alignment.Center)
                    .background(Color(0xCC161B22), RoundedCornerShape(12.dp))
                    .padding(horizontal = 20.dp, vertical = 12.dp),
            )
        }

        AnimatedVisibility(
            visible = showOverlay,
            modifier = Modifier
                .align(Alignment.TopCenter)
                .padding(top = 16.dp),
        ) {
            Row(
                modifier = Modifier
                    .background(Color(0xCC161B22), RoundedCornerShape(12.dp))
                    .padding(horizontal = 16.dp, vertical = 10.dp),
                verticalAlignment = Alignment.CenterVertically,
                horizontalArrangement = Arrangement.spacedBy(12.dp),
            ) {
                val mbpsText = String.format(Locale.US, "%.1f", stats.kbps / 1000.0)
                Text(
                    text = "${host.hostname} • ${stats.transport} • ${stats.width}×${stats.height} • ${stats.currentFps} fps • $mbpsText Mbps • decode ${String.format(Locale.US, "%.1f", stats.decodeMs)} ms" +
                        if (stats.transport == "UDP") " • red +${stats.netQueueMs} ms" else "",
                    color = Color.White,
                    style = MaterialTheme.typography.bodySmall,
                )
                OutlinedButton(
                    onClick = { touchEnabled = !touchEnabled },
                    colors = ButtonDefaults.outlinedButtonColors(
                        contentColor = if (touchEnabled) Color(0xFF58A6FF) else Color.LightGray,
                    ),
                ) {
                    Text(if (touchEnabled) "Táctil: ON" else "Táctil: OFF")
                }
                Button(
                    onClick = { onDisconnect(null) },
                    colors = ButtonDefaults.buttonColors(
                        containerColor = MaterialTheme.colorScheme.error,
                    ),
                ) {
                    Text("Desconectar")
                }
            }
        }
    }
}
