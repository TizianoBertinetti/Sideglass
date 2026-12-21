package com.twinscreen.app.ui.screens.connect

import androidx.compose.animation.AnimatedVisibility
import androidx.compose.foundation.BorderStroke
import androidx.compose.foundation.Canvas
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.BoxWithConstraints
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.layout.systemBarsPadding
import androidx.compose.foundation.layout.width
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.foundation.verticalScroll
import androidx.compose.material3.Button
import androidx.compose.material3.ButtonDefaults
import androidx.compose.material3.Card
import androidx.compose.material3.CardDefaults
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.OutlinedButton
import androidx.compose.material3.OutlinedTextField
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
import androidx.compose.ui.graphics.StrokeCap
import androidx.compose.ui.graphics.drawscope.Stroke
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.unit.dp
import com.twinscreen.app.domain.model.HostEndpoint

@Composable
fun ConnectScreen(
    state: ConnectUiState,
    onManualIpChanged: (String) -> Unit,
    onManualPortChanged: (String) -> Unit,
    onConnectHost: (HostEndpoint) -> Unit,
    onConnectManual: () -> Unit,
    modifier: Modifier = Modifier,
) {
    var showManualMobile by rememberSaveable { mutableStateOf(false) }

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
                        .padding(28.dp),
                    horizontalArrangement = Arrangement.spacedBy(24.dp),
                ) {
                    Column(
                        modifier = Modifier
                            .weight(1.2f)
                            .verticalScroll(rememberScrollState()),
                        verticalArrangement = Arrangement.spacedBy(16.dp),
                    ) {
                        BrandHeader()
                        UsbPrimaryButton(onConnectHost = onConnectHost)
                        DiscoveredHostsSection(
                            hosts = state.discoveredHosts,
                            onConnectHost = onConnectHost,
                        )
                    }
                    Column(
                        modifier = Modifier
                            .weight(0.85f)
                            .verticalScroll(rememberScrollState()),
                        verticalArrangement = Arrangement.Center,
                    ) {
                        ManualConnectionCard(
                            state = state,
                            onManualIpChanged = onManualIpChanged,
                            onManualPortChanged = onManualPortChanged,
                            onConnectManual = onConnectManual,
                        )
                    }
                }
            } else {
                Column(
                    modifier = Modifier
                        .fillMaxSize()
                        .verticalScroll(rememberScrollState())
                        .padding(20.dp),
                    verticalArrangement = Arrangement.spacedBy(16.dp),
                ) {
                    BrandHeader()
                    UsbPrimaryButton(onConnectHost = onConnectHost)
                    DiscoveredHostsSection(
                        hosts = state.discoveredHosts,
                        onConnectHost = onConnectHost,
                    )
                    OutlinedButton(
                        onClick = { showManualMobile = !showManualMobile },
                        shape = RoundedCornerShape(10.dp),
                        border = BorderStroke(1.dp, MaterialTheme.colorScheme.outline),
                        modifier = Modifier.fillMaxWidth(),
                    ) {
                        Text(if (showManualMobile) "Ocultar conexión manual" else "Conexión manual (IP / Puerto)")
                    }
                    AnimatedVisibility(visible = showManualMobile || state.errorMessage != null) {
                        ManualConnectionCard(
                            state = state,
                            onManualIpChanged = onManualIpChanged,
                            onManualPortChanged = onManualPortChanged,
                            onConnectManual = onConnectManual,
                        )
                    }
                }
            }
        }
    }
}

@Composable
private fun BrandHeader() {
    Row(
        verticalAlignment = Alignment.CenterVertically,
        horizontalArrangement = Arrangement.spacedBy(12.dp),
    ) {
        SideglassLogoMark(modifier = Modifier.size(34.dp))
        Column {
            Text(
                text = "Sideglass",
                style = MaterialTheme.typography.headlineMedium,
                fontWeight = FontWeight.Bold,
                color = MaterialTheme.colorScheme.onBackground,
            )
            Text(
                text = "Segundo monitor por USB o Wi-Fi",
                style = MaterialTheme.typography.bodySmall,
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
        val radius = CornerRadius(w * 0.10f, w * 0.10f)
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

@Composable
private fun UsbPrimaryButton(onConnectHost: (HostEndpoint) -> Unit) {
    Button(
        onClick = {
            onConnectHost(
                HostEndpoint(
                    hostname = "USB (PC Local)",
                    ip = "127.0.0.1",
                    port = 55101,
                ),
            )
        },
        shape = RoundedCornerShape(10.dp),
        colors = ButtonDefaults.buttonColors(
            containerColor = MaterialTheme.colorScheme.primary,
            contentColor = MaterialTheme.colorScheme.onPrimary,
        ),
        modifier = Modifier
            .fillMaxWidth()
            .height(48.dp),
    ) {
        Text("Conectar por USB (127.0.0.1)", fontWeight = FontWeight.SemiBold)
    }
}

@Composable
private fun DiscoveredHostsSection(
    hosts: List<HostEndpoint>,
    onConnectHost: (HostEndpoint) -> Unit,
) {
    Column(verticalArrangement = Arrangement.spacedBy(10.dp)) {
        Text(
            text = "PCs detectadas en Wi-Fi",
            style = MaterialTheme.typography.titleSmall,
            fontWeight = FontWeight.SemiBold,
            color = MaterialTheme.colorScheme.onBackground,
        )
        if (hosts.isEmpty()) {
            Card(
                colors = CardDefaults.cardColors(containerColor = MaterialTheme.colorScheme.surface),
                border = BorderStroke(1.dp, MaterialTheme.colorScheme.outlineVariant),
                shape = RoundedCornerShape(12.dp),
                modifier = Modifier.fillMaxWidth(),
            ) {
                Column(modifier = Modifier.padding(16.dp), verticalArrangement = Arrangement.spacedBy(4.dp)) {
                    Text(
                        text = "Buscando Sideglass en la red (UDP :55100)...",
                        style = MaterialTheme.typography.bodyMedium,
                    )
                    Text(
                        text = "Abrí Sideglass en tu PC conectada a la misma red Wi-Fi.",
                        style = MaterialTheme.typography.bodySmall,
                        color = MaterialTheme.colorScheme.onSurfaceVariant,
                    )
                }
            }
        } else {
            hosts.forEach { host ->
                HostCard(host = host, onConnect = { onConnectHost(host) })
            }
        }
    }
}

@Composable
private fun ManualConnectionCard(
    state: ConnectUiState,
    onManualIpChanged: (String) -> Unit,
    onManualPortChanged: (String) -> Unit,
    onConnectManual: () -> Unit,
) {
    Card(
        colors = CardDefaults.cardColors(containerColor = MaterialTheme.colorScheme.surface),
        border = BorderStroke(1.dp, MaterialTheme.colorScheme.outlineVariant),
        shape = RoundedCornerShape(12.dp),
        modifier = Modifier.fillMaxWidth(),
    ) {
        Column(
            modifier = Modifier.padding(18.dp),
            verticalArrangement = Arrangement.spacedBy(12.dp),
        ) {
            Text(
                text = "Conexión manual",
                style = MaterialTheme.typography.titleSmall,
                fontWeight = FontWeight.SemiBold,
            )
            OutlinedTextField(
                value = state.manualIp,
                onValueChange = onManualIpChanged,
                label = { Text("IP del PC (ej. 192.168.1.50)") },
                singleLine = true,
                modifier = Modifier.fillMaxWidth(),
            )
            OutlinedTextField(
                value = state.manualPort,
                onValueChange = onManualPortChanged,
                label = { Text("Puerto TCP") },
                singleLine = true,
                modifier = Modifier.fillMaxWidth(),
            )
            if (state.errorMessage != null) {
                Text(
                    text = state.errorMessage,
                    color = MaterialTheme.colorScheme.error,
                    style = MaterialTheme.typography.bodySmall,
                )
            }
            Button(
                onClick = onConnectManual,
                shape = RoundedCornerShape(10.dp),
                modifier = Modifier
                    .fillMaxWidth()
                    .height(46.dp),
            ) {
                Text("Conectar", fontWeight = FontWeight.SemiBold)
            }
        }
    }
}

@Composable
private fun HostCard(
    host: HostEndpoint,
    onConnect: () -> Unit,
    modifier: Modifier = Modifier,
) {
    Card(
        colors = CardDefaults.cardColors(containerColor = MaterialTheme.colorScheme.surface),
        border = BorderStroke(1.dp, MaterialTheme.colorScheme.outlineVariant),
        shape = RoundedCornerShape(12.dp),
        modifier = modifier.fillMaxWidth(),
    ) {
        Row(
            modifier = Modifier
                .fillMaxWidth()
                .padding(14.dp),
            verticalAlignment = Alignment.CenterVertically,
            horizontalArrangement = Arrangement.SpaceBetween,
        ) {
            Column(modifier = Modifier.weight(1f)) {
                Text(
                    text = host.hostname,
                    style = MaterialTheme.typography.titleSmall,
                    fontWeight = FontWeight.SemiBold,
                )
                Spacer(modifier = Modifier.height(2.dp))
                Text(
                    text = "${host.ip}:${host.port} · ${host.width}×${host.height} @ ${host.fps}Hz",
                    style = MaterialTheme.typography.bodySmall,
                    color = MaterialTheme.colorScheme.onSurfaceVariant,
                )
            }
            Spacer(modifier = Modifier.width(12.dp))
            OutlinedButton(
                onClick = onConnect,
                shape = RoundedCornerShape(8.dp),
                border = BorderStroke(1.dp, MaterialTheme.colorScheme.primary),
            ) {
                Text("Abrir")
            }
        }
    }
}
