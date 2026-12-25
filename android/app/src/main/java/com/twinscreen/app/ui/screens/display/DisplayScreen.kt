package com.twinscreen.app.ui.screens.display

import android.content.BroadcastReceiver
import android.content.Context
import android.content.Intent
import android.content.IntentFilter
import android.util.DisplayMetrics
import android.view.Surface
import android.view.SurfaceHolder
import android.view.SurfaceView
import android.view.WindowManager
import androidx.compose.animation.AnimatedVisibility
import androidx.compose.foundation.BorderStroke
import androidx.compose.foundation.background
import androidx.compose.foundation.border
import androidx.compose.foundation.clickable
import androidx.compose.foundation.gestures.awaitEachGesture
import androidx.compose.foundation.gestures.awaitFirstDown
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.IntrinsicSize
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.aspectRatio
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.layout.width
import androidx.compose.foundation.shape.CircleShape
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.material3.ButtonDefaults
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
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.platform.LocalDensity
import androidx.compose.ui.unit.IntSize
import androidx.compose.ui.unit.dp
import androidx.compose.ui.viewinterop.AndroidView
import com.twinscreen.app.data.security.PairingStore
import com.twinscreen.app.data.stream.TwinScreenStreamClient
import com.twinscreen.app.domain.model.HostEndpoint
import com.twinscreen.app.domain.model.StreamStats
import com.twinscreen.app.ui.theme.SgOverlay
import com.twinscreen.app.ui.theme.SgType
import java.util.Locale
import androidx.core.content.ContextCompat
import java.util.concurrent.atomic.AtomicReference
import kotlin.math.hypot
import kotlin.math.roundToInt
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.Job
import kotlinx.coroutines.channels.Channel
import kotlinx.coroutines.delay
import kotlinx.coroutines.isActive
import kotlinx.coroutines.withContext
import kotlinx.coroutines.withTimeoutOrNull

/** Lo que se espera al segundo dedo antes de apretar el botón: si llega después, ya hubo un clic. */
private const val SECOND_FINGER_MS = 90L

@Composable
fun DisplayScreen(
    host: HostEndpoint,
    onDisconnect: (String?) -> Unit,
    findOverWifi: suspend (keyId: String) -> HostEndpoint?,
    onSwitchHost: (HostEndpoint) -> Unit,
    modifier: Modifier = Modifier,
) {
    var surface by remember { mutableStateOf<Surface?>(null) }
    // Android gives back the same Surface object after locking the tablet: the count tells it is a new one.
    var surfaceCount by remember { mutableStateOf(0) }
    val streamJob = remember { AtomicReference<Job?>(null) }
    var stats by remember { mutableStateOf(StreamStats()) }
    var showOverlay by remember { mutableStateOf(false) }
    var showHint by remember { mutableStateOf(true) }
    var touchEnabled by remember { mutableStateOf(true) }
    var reconnectingAttempt by remember { mutableStateOf<Int?>(null) }
    var searchingWifi by remember { mutableStateOf(false) }
    val hostKeyId = remember { AtomicReference("") }
    var viewSize by remember { mutableStateOf(IntSize.Zero) }

    val context = LocalContext.current
    val streamClient = remember {
        val store = PairingStore(context)
        TwinScreenStreamClient({ physicalScreenMm(context) }, { id -> store.key(id)?.also { hostKeyId.set(id) } })
    }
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

    val overUsb = host.ip == "127.0.0.1"
    var cableOut by remember(host) { mutableStateOf(false) }

    // Android tells at once that the cable is out; the connection itself takes up to 10 s to notice.
    DisposableEffect(host) {
        val receiver = object : BroadcastReceiver() {
            override fun onReceive(context: Context, intent: Intent) {
                cableOut = true
            }
        }
        if (overUsb) {
            ContextCompat.registerReceiver(
                context, receiver, IntentFilter(Intent.ACTION_POWER_DISCONNECTED), ContextCompat.RECEIVER_NOT_EXPORTED,
            )
        }
        onDispose { if (overUsb) context.unregisterReceiver(receiver) }
    }

    /** Looks for the PC of this session on the Wi-Fi network and moves there. */
    suspend fun goToWifi(): Boolean {
        val keyId = hostKeyId.get()
        if (keyId.isEmpty()) return false
        reconnectingAttempt = null
        searchingWifi = true
        val wifiHost = try {
            findOverWifi(keyId)
        } finally {
            searchingWifi = false
        }
        wifiHost?.let(onSwitchHost)
        return wifiHost != null
    }

    LaunchedEffect(host, surface, surfaceCount, cableOut) {
        streamJob.set(coroutineContext[Job])
        val currentSurface = surface ?: return@LaunchedEffect
        if (cableOut) {
            if (!goToWifi()) onDisconnect("Se desconectó el cable y la PC no apareció por Wi-Fi")
            return@LaunchedEffect
        }
        var attempt = 0
        val maxRetries = 3
        reconnectingAttempt = null
        while (isActive) {
            var lastError: String? = null
            var needsUser = false
            streamClient.streamToSurface(
                hostIp = host.ip,
                port = host.port,
                surface = currentSurface,
                onStats = {
                    reconnectingAttempt = null
                    if (it.currentFps > 0) attempt = 0
                    stats = it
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
            if (overUsb && attempt == 2 && goToWifi()) break
            // Pairing and version problems need the user. One retry only: over USB the key may still
            // be on its way when the app opens.
            if (attempt > maxRetries || (needsUser && attempt > 1)) {
                onDisconnect(lastError ?: "Conexión perdida")
                break
            }
            reconnectingAttempt = attempt
            delay(if (overUsb && attempt == 1) 300 else 1500)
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
                                    val rem = SECOND_FINGER_MS - (System.currentTimeMillis() - downTimeMs)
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
                                                if (!didTwoFingerScroll && touchEnabledState) {
                                                    // La rueda de Windows actúa donde está el cursor.
                                                    val avgX = (pair[0].position.x + pair[1].position.x) * 0.5f
                                                    enqueueAction(1, normX(avgX), normY(avgY))
                                                }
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
                                        if (!sentDown && (movedFar || System.currentTimeMillis() - downTimeMs >= SECOND_FINGER_MS)) {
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
                                surfaceCount++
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
                                // Compose does not recompose in the background: without this the PC keeps sending video.
                                streamJob.get()?.cancel()
                                streamClient.releaseDecoderSync()
                                surface = null
                            }
                        })
                    }
                },
            )
        }

        // Thin edge handle on the left border (does not cover desktop corners).
        Box(
            modifier = Modifier
                .align(Alignment.CenterStart)
                .width(14.dp)
                .height(72.dp)
                .background(SgOverlay.panel, RoundedCornerShape(topEnd = 6.dp, bottomEnd = 6.dp))
                .border(1.dp, SgOverlay.border, RoundedCornerShape(topEnd = 6.dp, bottomEnd = 6.dp))
                .clickable { showOverlay = !showOverlay },
            contentAlignment = Alignment.Center,
        ) {
            Box(
                modifier = Modifier
                    .width(2.dp)
                    .height(28.dp)
                    .background(if (showOverlay) SgOverlay.accent else SgOverlay.muted),
            )
        }

        AnimatedVisibility(
            visible = showHint && !showOverlay,
            modifier = Modifier
                .align(Alignment.BottomCenter)
                .padding(bottom = 24.dp),
        ) {
            Text(
                text = "TOCÁ LA PESTAÑA DEL BORDE O USÁ 2 DEDOS PARA ABRIR EL PANEL",
                color = SgOverlay.text,
                style = SgType.label,
                modifier = Modifier
                    .background(SgOverlay.panel, RoundedCornerShape(6.dp))
                    .border(1.dp, SgOverlay.border, RoundedCornerShape(6.dp))
                    .padding(horizontal = 16.dp, vertical = 10.dp),
            )
        }

        if (reconnectingAttempt != null || searchingWifi) {
            Text(
                text = if (searchingWifi) "SIN CABLE · BUSCANDO LA PC POR WI-FI" else "RECONECTANDO · ${reconnectingAttempt}/3",
                color = SgOverlay.warn,
                style = SgType.title,
                modifier = Modifier
                    .align(Alignment.Center)
                    .background(SgOverlay.panel, RoundedCornerShape(8.dp))
                    .border(1.dp, SgOverlay.border, RoundedCornerShape(8.dp))
                    .padding(horizontal = 22.dp, vertical = 14.dp),
            )
        }

        AnimatedVisibility(
            visible = showOverlay,
            modifier = Modifier
                .align(Alignment.CenterStart)
                .padding(start = 24.dp),
        ) {
            Column(
                modifier = Modifier
                    .width(IntrinsicSize.Max)
                    .background(SgOverlay.panel, RoundedCornerShape(8.dp))
                    .border(1.dp, SgOverlay.border, RoundedCornerShape(8.dp))
                    // A tap on the panel itself must not click on the Windows desktop behind it.
                    .pointerInput(Unit) { awaitEachGesture { awaitFirstDown().consume() } }
                    .padding(18.dp),
                verticalArrangement = Arrangement.spacedBy(14.dp),
            ) {
                Row(verticalAlignment = Alignment.CenterVertically) {
                    Box(
                        modifier = Modifier
                            .size(7.dp)
                            .background(if (stats.currentFps > 0) SgOverlay.ok else SgOverlay.warn, CircleShape),
                    )
                    Spacer(modifier = Modifier.width(10.dp))
                    Text(
                        text = if (stats.currentFps > 0) "EN VIVO · ${host.hostname.uppercase(Locale.ROOT)}" else "CONECTANDO",
                        color = if (stats.currentFps > 0) SgOverlay.ok else SgOverlay.warn,
                        style = SgType.label,
                    )
                }
                Row(horizontalArrangement = Arrangement.spacedBy(22.dp)) {
                    Readout("CUADROS", "${stats.currentFps}", "fps")
                    Readout("DATOS", String.format(Locale.US, "%.1f", stats.kbps / 1000.0), "Mbps")
                    Readout("DECODIFICACIÓN", String.format(Locale.US, "%.1f", stats.decodeMs), "ms")
                    if (stats.transport == "UDP") Readout("RED", "+${stats.netQueueMs}", "ms")
                }
                Box(
                    modifier = Modifier
                        .fillMaxWidth()
                        .height(1.dp)
                        .background(SgOverlay.border),
                )
                Text(
                    text = "${if (stats.transport == "UDP") "Wi-Fi" else "USB"} · ${stats.width}×${stats.height}" +
                        if (stats.codec.isNotEmpty()) " · ${stats.codec}" else "",
                    color = SgOverlay.muted,
                    style = SgType.mono,
                )
                Row(horizontalArrangement = Arrangement.spacedBy(10.dp)) {
                    OutlinedButton(
                        onClick = { touchEnabled = !touchEnabled },
                        shape = RoundedCornerShape(6.dp),
                        border = BorderStroke(1.dp, if (touchEnabled) SgOverlay.accent else SgOverlay.border),
                        colors = ButtonDefaults.outlinedButtonColors(
                            contentColor = if (touchEnabled) SgOverlay.accent else SgOverlay.muted,
                        ),
                    ) {
                        Text(if (touchEnabled) "TÁCTIL ACTIVADO" else "TÁCTIL APAGADO", style = SgType.label)
                    }
                    OutlinedButton(
                        onClick = { onDisconnect(null) },
                        shape = RoundedCornerShape(6.dp),
                        border = BorderStroke(1.dp, SgOverlay.danger),
                        colors = ButtonDefaults.outlinedButtonColors(contentColor = SgOverlay.danger),
                    ) {
                        Text("DESCONECTAR", style = SgType.label)
                    }
                }
            }
        }
    }
}

@Composable
private fun Readout(label: String, value: String, unit: String) {
    Column(verticalArrangement = Arrangement.spacedBy(2.dp)) {
        Text(label, color = SgOverlay.muted, style = SgType.label)
        Row(verticalAlignment = Alignment.Bottom) {
            Text(value, color = SgOverlay.text, style = SgType.readout)
            Spacer(modifier = Modifier.width(4.dp))
            Text(unit, color = SgOverlay.muted, style = SgType.label, modifier = Modifier.padding(bottom = 6.dp))
        }
    }
}

/** Physical screen size in mm (current orientation) from the panel's real pixels and dpi. */
@Suppress("DEPRECATION")
private fun physicalScreenMm(context: Context): Pair<Int, Int> {
    val wm = context.getSystemService(Context.WINDOW_SERVICE) as? WindowManager ?: return 0 to 0
    val dm = DisplayMetrics()
    wm.defaultDisplay.getRealMetrics(dm)
    if (dm.xdpi <= 0f || dm.ydpi <= 0f) return 0 to 0
    val w = dm.widthPixels / dm.xdpi * 25.4f
    val h = dm.heightPixels / dm.ydpi * 25.4f
    val diagonalInches = hypot(w, h) / 25.4f
    return if (diagonalInches in 4f..40f) w.roundToInt() to h.roundToInt() else 0 to 0
}
