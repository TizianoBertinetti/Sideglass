package com.twinscreen.app.ui.screens.connect

import androidx.compose.animation.AnimatedVisibility
import androidx.compose.animation.core.LinearEasing
import androidx.compose.animation.core.RepeatMode
import androidx.compose.animation.core.animateFloat
import androidx.compose.animation.core.infiniteRepeatable
import androidx.compose.animation.core.rememberInfiniteTransition
import androidx.compose.animation.core.tween
import androidx.compose.foundation.Canvas
import androidx.compose.foundation.background
import androidx.compose.foundation.clickable
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.BoxWithConstraints
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.aspectRatio
import androidx.compose.foundation.layout.fillMaxHeight
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.layout.systemBarsPadding
import androidx.compose.foundation.layout.width
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.shape.CircleShape
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.foundation.verticalScroll
import androidx.compose.material3.Button
import androidx.compose.material3.ButtonDefaults
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.OutlinedTextField
import androidx.compose.material3.OutlinedTextFieldDefaults
import androidx.compose.material3.Surface
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.saveable.rememberSaveable
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.geometry.CornerRadius
import androidx.compose.ui.geometry.Offset
import androidx.compose.ui.geometry.Size
import androidx.compose.ui.graphics.Brush
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.graphics.StrokeCap
import androidx.compose.ui.graphics.drawscope.Stroke
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.text.style.TextAlign
import androidx.compose.ui.unit.dp
import com.twinscreen.app.BuildConfig
import com.twinscreen.app.domain.model.HostEndpoint
import com.twinscreen.app.ui.theme.LocalSideglassColors
import com.twinscreen.app.ui.theme.SgType
import java.util.Locale

@Composable
fun ConnectScreen(
    state: ConnectUiState,
    onManualIpChanged: (String) -> Unit,
    onManualPortChanged: (String) -> Unit,
    onConnectHost: (HostEndpoint) -> Unit,
    onConnectManual: () -> Unit,
    onPairingCodeChanged: (String) -> Unit,
    onPairCode: () -> Unit,
    onScanQr: () -> Unit,
    modifier: Modifier = Modifier,
) {
    val pairing: @Composable () -> Unit = { PairingSection(state, onPairingCodeChanged, onPairCode, onScanQr) }
    Surface(
        modifier = modifier.fillMaxSize(),
        color = MaterialTheme.colorScheme.background,
    ) {
        BoxWithConstraints(
            modifier = Modifier
                .fillMaxSize()
                .systemBarsPadding(),
        ) {
            val isTablet = maxWidth >= 600.dp
            if (isTablet) {
                Row(
                    modifier = Modifier
                        .fillMaxSize()
                        .padding(horizontal = 36.dp, vertical = 28.dp),
                    horizontalArrangement = Arrangement.spacedBy(36.dp),
                ) {
                    Column(
                        modifier = Modifier
                            .weight(1.2f)
                            .fillMaxHeight(),
                        verticalArrangement = Arrangement.spacedBy(20.dp),
                    ) {
                        BrandHeader()
                        Box(
                            modifier = Modifier
                                .weight(1f)
                                .fillMaxWidth(),
                            contentAlignment = Alignment.Center,
                        ) {
                            Viewfinder(
                                found = state.discoveredHosts.size,
                                modifier = Modifier.aspectRatio(1.6f, matchHeightConstraintsFirst = true),
                            )
                        }
                    }
                    Column(
                        modifier = Modifier
                            .weight(1f)
                            .fillMaxHeight()
                            .verticalScroll(rememberScrollState()),
                        verticalArrangement = Arrangement.Center,
                    ) {
                        ConnectionList(
                            state = state,
                            onManualIpChanged = onManualIpChanged,
                            onManualPortChanged = onManualPortChanged,
                            onConnectHost = onConnectHost,
                            onConnectManual = onConnectManual,
                        )
                        pairing()
                    }
                }
            } else {
                Column(
                    modifier = Modifier
                        .fillMaxSize()
                        .verticalScroll(rememberScrollState())
                        .padding(20.dp),
                    verticalArrangement = Arrangement.spacedBy(20.dp),
                ) {
                    BrandHeader()
                    Viewfinder(
                        found = state.discoveredHosts.size,
                        modifier = Modifier
                            .fillMaxWidth()
                            .aspectRatio(1.45f),
                    )
                    ConnectionList(
                        state = state,
                        onManualIpChanged = onManualIpChanged,
                        onManualPortChanged = onManualPortChanged,
                        onConnectHost = onConnectHost,
                        onConnectManual = onConnectManual,
                    )
                    pairing()
                }
            }
        }
    }
}

@Composable
private fun BrandHeader() {
    Row(
        verticalAlignment = Alignment.CenterVertically,
        horizontalArrangement = Arrangement.spacedBy(14.dp),
    ) {
        SideglassLogoMark(modifier = Modifier.size(30.dp))
        Column {
            Text(
                text = "SIDEGLASS",
                style = SgType.wordmark,
                color = MaterialTheme.colorScheme.onBackground,
            )
            Text(
                text = "SEGUNDO MONITOR · USB O WI-FI · ${BuildConfig.VERSION_NAME}",
                style = SgType.label,
                color = MaterialTheme.colorScheme.onSurfaceVariant,
            )
        }
    }
}

@Composable
private fun SideglassLogoMark(modifier: Modifier = Modifier) {
    val muted = MaterialTheme.colorScheme.onSurfaceVariant
    val primaryText = MaterialTheme.colorScheme.onBackground
    val accent = MaterialTheme.colorScheme.primary
    Canvas(modifier = modifier) {
        val w = size.width
        val h = size.height
        val stroke = (w * 0.08f).coerceAtLeast(2f)
        val radius = CornerRadius(w * 0.08f, w * 0.08f)
        drawRoundRect(
            color = muted,
            topLeft = Offset(w * 0.06f, h * 0.24f),
            size = Size(w * 0.50f, h * 0.44f),
            cornerRadius = radius,
            style = Stroke(width = stroke),
        )
        drawRoundRect(
            color = primaryText,
            topLeft = Offset(w * 0.62f, h * 0.14f),
            size = Size(w * 0.32f, h * 0.70f),
            cornerRadius = radius,
            style = Stroke(width = stroke),
        )
        val cy = h * 0.48f
        val x0 = w * 0.36f
        val x1 = w * 0.72f
        val aw = w * 0.14f
        drawLine(accent, Offset(x0, cy), Offset(x1, cy), strokeWidth = stroke * 1.15f, cap = StrokeCap.Round)
        drawLine(accent, Offset(x1, cy), Offset(x1 - aw, cy - aw), strokeWidth = stroke * 1.15f, cap = StrokeCap.Round)
        drawLine(accent, Offset(x1, cy), Offset(x1 - aw, cy + aw), strokeWidth = stroke * 1.15f, cap = StrokeCap.Round)
    }
}

/**
 * The tablet as an optical viewfinder: corner brackets, ruler ticks and a scan line that sweeps
 * while no PC has been found yet. The bottom right shows this screen's real resolution.
 */
@Composable
private fun Viewfinder(found: Int, modifier: Modifier = Modifier) {
    val accent = MaterialTheme.colorScheme.primary
    val muted = MaterialTheme.colorScheme.onSurfaceVariant
    val border = MaterialTheme.colorScheme.outline
    val extra = LocalSideglassColors.current
    val searching = found == 0

    val transition = rememberInfiniteTransition(label = "scan")
    val scan by transition.animateFloat(
        initialValue = 0f,
        targetValue = 1f,
        animationSpec = infiniteRepeatable(tween(2600, easing = LinearEasing), RepeatMode.Reverse),
        label = "scanY",
    )
    val metrics = LocalContext.current.resources.displayMetrics
    val screenW = maxOf(metrics.widthPixels, metrics.heightPixels)
    val screenH = minOf(metrics.widthPixels, metrics.heightPixels)

    Box(modifier = modifier) {
        Canvas(modifier = Modifier.fillMaxSize()) {
            val inset = 12.dp.toPx()
            val left = inset
            val top = inset
            val right = size.width - inset
            val bottom = size.height - inset
            drawRect(extra.well, topLeft = Offset(left, top), size = Size(right - left, bottom - top))
            drawRect(
                border,
                topLeft = Offset(left, top),
                size = Size(right - left, bottom - top),
                style = Stroke(width = 1.dp.toPx()),
            )

            // Ruler ticks along the top and left edges.
            val step = 16.dp.toPx()
            var i = 1
            var x = left + step
            while (x < right - step * 0.5f) {
                val len = if (i % 5 == 0) 8.dp.toPx() else 4.dp.toPx()
                drawLine(border, Offset(x, top), Offset(x, top + len), strokeWidth = 1.dp.toPx())
                x += step
                i++
            }
            i = 1
            var y = top + step
            while (y < bottom - step * 0.5f) {
                val len = if (i % 5 == 0) 8.dp.toPx() else 4.dp.toPx()
                drawLine(border, Offset(left, y), Offset(left + len, y), strokeWidth = 1.dp.toPx())
                y += step
                i++
            }

            // Centre crosshair.
            val cx = size.width / 2f
            val cy = size.height / 2f
            val ch = 9.dp.toPx()
            drawLine(muted.copy(alpha = 0.5f), Offset(cx - ch, cy), Offset(cx + ch, cy), strokeWidth = 1.dp.toPx())
            drawLine(muted.copy(alpha = 0.5f), Offset(cx, cy - ch), Offset(cx, cy + ch), strokeWidth = 1.dp.toPx())

            // Scan line with a fading trail.
            if (searching) {
                val sy = top + (bottom - top) * scan
                val trail = 56.dp.toPx()
                drawRect(
                    brush = Brush.verticalGradient(
                        colors = listOf(Color.Transparent, accent.copy(alpha = 0.10f)),
                        startY = sy - trail,
                        endY = sy,
                    ),
                    topLeft = Offset(left + 1, (sy - trail).coerceAtLeast(top)),
                    size = Size(right - left - 2, (sy - (sy - trail).coerceAtLeast(top)).coerceAtLeast(0f)),
                )
                drawLine(accent.copy(alpha = 0.75f), Offset(left, sy), Offset(right, sy), strokeWidth = 1.5.dp.toPx())
            }

            // Viewfinder corner brackets just outside the frame.
            val off = 6.dp.toPx()
            val len = 30.dp.toPx()
            val th = 2.5.dp.toPx()
            val l = left - off
            val t = top - off
            val r = right + off
            val b = bottom + off
            val bracket = if (searching) accent else extra.ok
            drawLine(bracket, Offset(l, t), Offset(l + len, t), strokeWidth = th)
            drawLine(bracket, Offset(l, t), Offset(l, t + len), strokeWidth = th)
            drawLine(bracket, Offset(r, t), Offset(r - len, t), strokeWidth = th)
            drawLine(bracket, Offset(r, t), Offset(r, t + len), strokeWidth = th)
            drawLine(bracket, Offset(l, b), Offset(l + len, b), strokeWidth = th)
            drawLine(bracket, Offset(l, b), Offset(l, b - len), strokeWidth = th)
            drawLine(bracket, Offset(r, b), Offset(r - len, b), strokeWidth = th)
            drawLine(bracket, Offset(r, b), Offset(r, b - len), strokeWidth = th)
        }

        Column(
            modifier = Modifier
                .align(Alignment.Center)
                .padding(horizontal = 40.dp)
                .padding(top = 64.dp),
            horizontalAlignment = Alignment.CenterHorizontally,
            verticalArrangement = Arrangement.spacedBy(6.dp),
        ) {
            Text(
                text = when {
                    searching -> "BUSCANDO TU PC"
                    found == 1 -> "1 PC ENCONTRADA"
                    else -> "$found PCS ENCONTRADAS"
                },
                style = SgType.title,
                color = if (searching) accent else extra.ok,
            )
            Text(
                text = if (searching) {
                    "Abrí SideGlass en Windows. Por cable USB la conexión es automática."
                } else {
                    "Elegila en la lista para usar esta pantalla como monitor."
                },
                style = MaterialTheme.typography.bodyMedium,
                color = muted,
                textAlign = TextAlign.Center,
            )
        }

        Text(
            text = if (searching) "WI-FI · UDP 55100" else "WI-FI · LISTO",
            style = SgType.label,
            color = muted,
            modifier = Modifier
                .align(Alignment.BottomStart)
                .padding(start = 28.dp, bottom = 24.dp),
        )
        Text(
            text = "$screenW × $screenH",
            style = SgType.mono,
            color = muted,
            modifier = Modifier
                .align(Alignment.BottomEnd)
                .padding(end = 28.dp, bottom = 24.dp),
        )
    }
}

@Composable
private fun ConnectionList(
    state: ConnectUiState,
    onManualIpChanged: (String) -> Unit,
    onManualPortChanged: (String) -> Unit,
    onConnectHost: (HostEndpoint) -> Unit,
    onConnectManual: () -> Unit,
) {
    var manualOpen by rememberSaveable { mutableStateOf(false) }
    val muted = MaterialTheme.colorScheme.onSurfaceVariant

    Column(modifier = Modifier.fillMaxWidth()) {
        Text(
            text = "CONEXIONES",
            style = SgType.label,
            color = muted,
            modifier = Modifier.padding(bottom = 10.dp),
        )
        HairLine()
        ConnectionRow(
            index = 1,
            title = "USB",
            detail = "127.0.0.1:55101 · por cable",
            onClick = {
                onConnectHost(HostEndpoint(hostname = "USB (PC Local)", ip = "127.0.0.1", port = 55101))
            },
        )
        state.discoveredHosts.forEachIndexed { i, host ->
            ConnectionRow(
                index = i + 2,
                title = host.hostname.uppercase(Locale.ROOT),
                detail = "${host.ip}:${host.port} · ${host.width}×${host.height} @ ${host.fps} Hz" + when {
                    !host.compatible -> " · ACTUALIZAR SIDEGLASS EN LA PC"
                    host.keyId !in state.pairedIds -> " · SIN EMPAREJAR"
                    else -> ""
                },
                live = true,
                onClick = { onConnectHost(host) },
            )
        }
        if (state.discoveredHosts.isEmpty()) {
            Text(
                text = "Las PCs con SideGlass abierto en tu red Wi-Fi aparecen acá.",
                style = MaterialTheme.typography.bodySmall,
                color = muted,
                modifier = Modifier.padding(start = 44.dp, top = 14.dp, bottom = 14.dp),
            )
            HairLine()
        }

        val manualIndex = state.discoveredHosts.size + 2
        val open = manualOpen || state.errorMessage != null
        Row(
            modifier = Modifier
                .fillMaxWidth()
                .clickable { manualOpen = !manualOpen }
                .padding(vertical = 16.dp),
            verticalAlignment = Alignment.CenterVertically,
        ) {
            Text(
                text = String.format(Locale.ROOT, "%02d", manualIndex),
                style = SgType.label,
                color = if (open) MaterialTheme.colorScheme.primary else muted,
                modifier = Modifier.width(44.dp),
            )
            Column(modifier = Modifier.weight(1f)) {
                Text("MANUAL", style = SgType.title, color = MaterialTheme.colorScheme.onBackground)
                Text("IP y puerto de la PC", style = SgType.mono, color = muted)
            }
            Text(
                text = if (open) "−" else "+",
                style = SgType.title,
                color = if (open) MaterialTheme.colorScheme.primary else muted,
            )
        }
        AnimatedVisibility(visible = open) {
            Column(
                modifier = Modifier.padding(start = 44.dp, bottom = 18.dp),
                verticalArrangement = Arrangement.spacedBy(12.dp),
            ) {
                val fieldColors = OutlinedTextFieldDefaults.colors(
                    unfocusedBorderColor = MaterialTheme.colorScheme.outline,
                    focusedBorderColor = MaterialTheme.colorScheme.primary,
                )
                OutlinedTextField(
                    value = state.manualIp,
                    onValueChange = onManualIpChanged,
                    label = { Text("IP de la PC (ej. 192.168.1.50)") },
                    singleLine = true,
                    textStyle = SgType.mono.copy(color = MaterialTheme.colorScheme.onBackground),
                    shape = RoundedCornerShape(6.dp),
                    colors = fieldColors,
                    modifier = Modifier.fillMaxWidth(),
                )
                OutlinedTextField(
                    value = state.manualPort,
                    onValueChange = onManualPortChanged,
                    label = { Text("Puerto TCP") },
                    singleLine = true,
                    textStyle = SgType.mono.copy(color = MaterialTheme.colorScheme.onBackground),
                    shape = RoundedCornerShape(6.dp),
                    colors = fieldColors,
                    modifier = Modifier.fillMaxWidth(),
                )
                Button(
                    onClick = onConnectManual,
                    shape = RoundedCornerShape(6.dp),
                    colors = ButtonDefaults.buttonColors(
                        containerColor = MaterialTheme.colorScheme.primary,
                        contentColor = MaterialTheme.colorScheme.onPrimary,
                    ),
                    modifier = Modifier
                        .fillMaxWidth()
                        .height(48.dp),
                ) {
                    Text("CONECTAR", style = SgType.label)
                }
            }
        }
        HairLine()

        if (state.errorMessage != null) {
            Row(
                modifier = Modifier.padding(top = 16.dp),
                verticalAlignment = Alignment.CenterVertically,
            ) {
                Box(
                    modifier = Modifier
                        .width(2.dp)
                        .height(36.dp)
                        .background(MaterialTheme.colorScheme.error),
                )
                Spacer(modifier = Modifier.width(12.dp))
                Text(
                    text = state.errorMessage,
                    style = MaterialTheme.typography.bodySmall,
                    color = MaterialTheme.colorScheme.error,
                )
            }
        }
    }
}

/** Pairing with the PC: its QR, or the code it shows below the QR. */
@Composable
private fun PairingSection(
    state: ConnectUiState,
    onCodeChanged: (String) -> Unit,
    onPairCode: () -> Unit,
    onScanQr: () -> Unit,
) {
    val muted = MaterialTheme.colorScheme.onSurfaceVariant
    Column(
        modifier = Modifier
            .fillMaxWidth()
            .padding(top = 24.dp),
        verticalArrangement = Arrangement.spacedBy(12.dp),
    ) {
        Text("EMPAREJAR", style = SgType.label, color = muted)
        Text(
            "Por Wi-Fi hace falta una vez por PC: en la PC, sección Tablet, mostrá el QR. Por USB es automático.",
            style = MaterialTheme.typography.bodySmall,
            color = muted,
        )
        Button(
            onClick = onScanQr,
            shape = RoundedCornerShape(6.dp),
            modifier = Modifier
                .fillMaxWidth()
                .height(48.dp),
        ) {
            Text("ESCANEAR QR", style = SgType.label)
        }
        OutlinedTextField(
            value = state.pairingCode,
            onValueChange = onCodeChanged,
            label = { Text("O escribí el código de la PC") },
            textStyle = SgType.mono.copy(color = MaterialTheme.colorScheme.onBackground),
            shape = RoundedCornerShape(6.dp),
            modifier = Modifier.fillMaxWidth(),
        )
        if (state.pairingCode.isNotBlank()) {
            Button(onClick = onPairCode, shape = RoundedCornerShape(6.dp), modifier = Modifier.fillMaxWidth()) {
                Text("GUARDAR CÓDIGO", style = SgType.label)
            }
        }
        state.pairingMessage?.let {
            Text(it, style = MaterialTheme.typography.bodySmall, color = MaterialTheme.colorScheme.primary)
        }
    }
}

@Composable
private fun ConnectionRow(
    index: Int,
    title: String,
    detail: String,
    onClick: () -> Unit,
    live: Boolean = false,
) {
    val muted = MaterialTheme.colorScheme.onSurfaceVariant
    val accent = MaterialTheme.colorScheme.primary
    Row(
        modifier = Modifier
            .fillMaxWidth()
            .clickable(onClick = onClick)
            .padding(vertical = 16.dp),
        verticalAlignment = Alignment.CenterVertically,
    ) {
        Text(
            text = String.format(Locale.ROOT, "%02d", index),
            style = SgType.label,
            color = muted,
            modifier = Modifier.width(44.dp),
        )
        Column(modifier = Modifier.weight(1f)) {
            Row(verticalAlignment = Alignment.CenterVertically) {
                if (live) {
                    Box(
                        modifier = Modifier
                            .size(7.dp)
                            .background(LocalSideglassColors.current.ok, CircleShape),
                    )
                    Spacer(modifier = Modifier.width(8.dp))
                }
                Text(title, style = SgType.title, color = MaterialTheme.colorScheme.onBackground)
            }
            Text(detail, style = SgType.mono, color = muted)
        }
        Text("CONECTAR  →", style = SgType.label, color = accent)
    }
    HairLine()
}

@Composable
private fun HairLine() {
    Box(
        modifier = Modifier
            .fillMaxWidth()
            .height(1.dp)
            .background(MaterialTheme.colorScheme.outline),
    )
}
