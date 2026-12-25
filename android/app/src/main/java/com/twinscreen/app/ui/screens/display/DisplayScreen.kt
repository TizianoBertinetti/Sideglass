package com.twinscreen.app.ui.screens.display

import android.content.Context
import android.util.DisplayMetrics
import android.view.Surface
import android.view.SurfaceHolder
import android.view.SurfaceView
import android.view.WindowManager
import androidx.compose.foundation.background
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.BoxScope
import androidx.compose.foundation.layout.aspectRatio
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.padding
import androidx.compose.runtime.Composable
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.rememberUpdatedState
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.graphics.Color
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
import java.util.concurrent.atomic.AtomicReference
import kotlin.math.hypot
import kotlin.math.roundToInt
import kotlinx.coroutines.Job
import kotlinx.coroutines.delay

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
    val touchQueue = remember { TouchQueue() }
    val touchEnabledState by rememberUpdatedState(touchEnabled)
    val density = LocalDensity.current

    TouchSenderEffect(streamClient = streamClient, touchQueue = touchQueue)

    LaunchedEffect(Unit) {
        delay(3000)
        showHint = false
    }

    val overUsb = host.ip == "127.0.0.1"
    var cableOut by remember(host) { mutableStateOf(false) }
    UsbDisconnectEffect(host = host, overUsb = overUsb, onCableOut = { cableOut = true })

    StreamSessionEffect(
        host = host,
        surfaceState = StreamSurfaceState(surface, surfaceCount, cableOut),
        streamClient = streamClient,
        streamJob = streamJob,
        hostKeyId = hostKeyId,
        callbacks = StreamSessionCallbacks(
            onStats = { stats = it },
            onReconnectingChange = { reconnectingAttempt = it },
            onSearchingWifiChange = { searchingWifi = it },
            findOverWifi = findOverWifi,
            onSwitchHost = onSwitchHost,
            onDisconnect = onDisconnect,
        ),
    )

    val videoRatio = if (stats.width > 0 && stats.height > 0) {
        stats.width.toFloat() / stats.height.toFloat()
    } else {
        null
    }

    Box(modifier = modifier.fillMaxSize().background(Color.Black)) {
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
                .displayTouchInput(
                    density = density,
                    getViewSize = { viewSize },
                    isTouchEnabled = { touchEnabledState },
                    touchQueue = touchQueue,
                    onToggleOverlay = { showOverlay = !showOverlay },
                ),
        ) {
            DisplaySurfaceView(
                streamClient = streamClient,
                streamJob = streamJob,
                onSurfaceCreated = {
                    surface = it
                    surfaceCount++
                },
                onSurfaceChanged = { surface = it },
                onSurfaceDestroyed = { surface = null },
            )
        }

        DisplayOverlays(
            host = host,
            stats = stats,
            overlayState = DisplayOverlayState(showOverlay, showHint, touchEnabled, reconnectingAttempt, searchingWifi),
            onToggleOverlay = { showOverlay = !showOverlay },
            onToggleTouch = { touchEnabled = !touchEnabled },
            onDisconnect = { onDisconnect(null) },
        )
    }
}

private data class DisplayOverlayState(
    val showOverlay: Boolean,
    val showHint: Boolean,
    val touchEnabled: Boolean,
    val reconnectingAttempt: Int?,
    val searchingWifi: Boolean,
)

@Composable
private fun BoxScope.DisplayOverlays(
    host: HostEndpoint,
    stats: StreamStats,
    overlayState: DisplayOverlayState,
    onToggleOverlay: () -> Unit,
    onToggleTouch: () -> Unit,
    onDisconnect: () -> Unit,
) {
    EdgeHandle(
        showOverlay = overlayState.showOverlay,
        onToggle = onToggleOverlay,
        modifier = Modifier.align(Alignment.CenterStart),
    )
    OverlayHintBanner(
        visible = overlayState.showHint && !overlayState.showOverlay,
        modifier = Modifier.align(Alignment.BottomCenter).padding(bottom = 24.dp),
    )
    ConnectionStatusBanner(
        reconnectingAttempt = overlayState.reconnectingAttempt,
        searchingWifi = overlayState.searchingWifi,
        modifier = Modifier.align(Alignment.Center),
    )
    ControlOverlayPanel(
        host = host,
        stats = stats,
        touchEnabled = overlayState.touchEnabled,
        visible = overlayState.showOverlay,
        onToggleTouch = onToggleTouch,
        onDisconnect = onDisconnect,
        modifier = Modifier.align(Alignment.CenterStart).padding(start = 24.dp),
    )
}

@Composable
private fun DisplaySurfaceView(
    streamClient: TwinScreenStreamClient,
    streamJob: AtomicReference<Job?>,
    onSurfaceCreated: (Surface) -> Unit,
    onSurfaceChanged: (Surface) -> Unit,
    onSurfaceDestroyed: () -> Unit,
) {
    AndroidView(
        modifier = Modifier.fillMaxSize(),
        factory = { context ->
            SurfaceView(context).apply {
                keepScreenOn = true
                holder.addCallback(object : SurfaceHolder.Callback {
                    override fun surfaceCreated(holder: SurfaceHolder) {
                        onSurfaceCreated(holder.surface)
                    }

                    override fun surfaceChanged(
                        holder: SurfaceHolder,
                        format: Int,
                        width: Int,
                        height: Int,
                    ) {
                        onSurfaceChanged(holder.surface)
                    }

                    override fun surfaceDestroyed(holder: SurfaceHolder) {
                        // Compose does not recompose in the background: without this the PC keeps sending video.
                        streamJob.get()?.cancel()
                        streamClient.releaseDecoderSync()
                        onSurfaceDestroyed()
                    }
                })
            }
        },
    )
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
