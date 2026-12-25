package com.twinscreen.app.ui.screens.connect

import androidx.compose.animation.AnimatedVisibility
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
import androidx.compose.foundation.layout.imePadding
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
import androidx.compose.ui.graphics.drawscope.Stroke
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
    val connectionPanel: @Composable () -> Unit = {
        ConnectionList(
            state = state,
            onManualIpChanged = onManualIpChanged,
            onManualPortChanged = onManualPortChanged,
            onConnectHost = onConnectHost,
            onConnectManual = onConnectManual,
        )
        PairingSection(state, onPairingCodeChanged, onPairCode, onScanQr)
    }
    Surface(
        modifier = modifier.fillMaxSize(),
        color = MaterialTheme.colorScheme.background,
    ) {
        BoxWithConstraints(
            modifier = Modifier
                .fillMaxSize()
                .systemBarsPadding()
                .imePadding(),
        ) {
            if (maxWidth >= 600.dp) {
                TabletConnectLayout(
                    discoveredCount = state.discoveredHosts.size,
                    connectionPanel = connectionPanel,
                )
            } else {
                CompactConnectLayout(
                    discoveredCount = state.discoveredHosts.size,
                    connectionPanel = connectionPanel,
                )
            }
        }
    }
}

@Composable
private fun TabletConnectLayout(
    discoveredCount: Int,
    connectionPanel: @Composable () -> Unit,
) {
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
                    found = discoveredCount,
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
            connectionPanel()
        }
    }
}

@Composable
private fun CompactConnectLayout(
    discoveredCount: Int,
    connectionPanel: @Composable () -> Unit,
) {
    Column(
        modifier = Modifier
            .fillMaxSize()
            .verticalScroll(rememberScrollState())
            .padding(20.dp),
        verticalArrangement = Arrangement.spacedBy(20.dp),
    ) {
        BrandHeader()
        Viewfinder(
            found = discoveredCount,
            modifier = Modifier
                .fillMaxWidth()
                .aspectRatio(1.45f),
        )
        connectionPanel()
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

/** El monitor y, delante, la tablet: la franja de color es el pedazo de escritorio que muestra. */
@Composable
private fun SideglassLogoMark(modifier: Modifier = Modifier) {
    val line = MaterialTheme.colorScheme.onBackground
    val background = MaterialTheme.colorScheme.background
    val accent = MaterialTheme.colorScheme.primary
    Canvas(modifier = modifier) {
        val s = size.width
        val stroke = Stroke(width = (s * 0.085f).coerceAtLeast(2f))
        val radius = CornerRadius(s * 0.04f)
        val tablet = Offset(s * 0.56f, s * 0.36f)
        val tabletSize = Size(s * 0.40f, s * 0.52f)
        drawRoundRect(line, Offset(s * 0.04f, s * 0.12f), Size(s * 0.70f, s * 0.50f), radius, style = stroke)
        drawRect(line, Offset(s * 0.20f, s * 0.76f), Size(s * 0.27f, s * 0.09f))
        drawRoundRect(background, tablet, tabletSize, radius)
        drawRect(accent, Offset(s * 0.60f, s * 0.40f), Size(s * 0.18f, s * 0.26f))
        drawRoundRect(line, tablet, tabletSize, radius, style = stroke)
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
        ManualConnectionHeader(
            index = manualIndex,
            open = open,
            onToggle = { manualOpen = !manualOpen },
        )
        AnimatedVisibility(visible = open) {
            ManualConnectionForm(
                manualIp = state.manualIp,
                manualPort = state.manualPort,
                onManualIpChanged = onManualIpChanged,
                onManualPortChanged = onManualPortChanged,
                onConnectManual = onConnectManual,
            )
        }
        HairLine()

        if (state.errorMessage != null) {
            ConnectionErrorBanner(message = state.errorMessage)
        }
    }
}

@Composable
private fun ManualConnectionHeader(
    index: Int,
    open: Boolean,
    onToggle: () -> Unit,
) {
    val muted = MaterialTheme.colorScheme.onSurfaceVariant
    Row(
        modifier = Modifier
            .fillMaxWidth()
            .clickable(onClick = onToggle)
            .padding(vertical = 16.dp),
        verticalAlignment = Alignment.CenterVertically,
    ) {
        Text(
            text = String.format(Locale.ROOT, "%02d", index),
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
}

@Composable
private fun ManualConnectionForm(
    manualIp: String,
    manualPort: String,
    onManualIpChanged: (String) -> Unit,
    onManualPortChanged: (String) -> Unit,
    onConnectManual: () -> Unit,
) {
    Column(
        modifier = Modifier.padding(start = 44.dp, bottom = 18.dp),
        verticalArrangement = Arrangement.spacedBy(12.dp),
    ) {
        val fieldColors = OutlinedTextFieldDefaults.colors(
            unfocusedBorderColor = MaterialTheme.colorScheme.outline,
            focusedBorderColor = MaterialTheme.colorScheme.primary,
        )
        OutlinedTextField(
            value = manualIp,
            onValueChange = onManualIpChanged,
            label = { Text("IP de la PC (ej. 192.168.1.50)") },
            singleLine = true,
            textStyle = SgType.mono.copy(color = MaterialTheme.colorScheme.onBackground),
            shape = RoundedCornerShape(6.dp),
            colors = fieldColors,
            modifier = Modifier.fillMaxWidth(),
        )
        OutlinedTextField(
            value = manualPort,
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

@Composable
private fun ConnectionErrorBanner(message: String) {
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
            text = message,
            style = MaterialTheme.typography.bodySmall,
            color = MaterialTheme.colorScheme.error,
        )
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
