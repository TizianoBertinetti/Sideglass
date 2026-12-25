package com.twinscreen.app.ui.screens.display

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
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.input.pointer.pointerInput
import androidx.compose.ui.unit.dp
import com.twinscreen.app.domain.model.HostEndpoint
import com.twinscreen.app.domain.model.StreamStats
import com.twinscreen.app.ui.theme.SgOverlay
import com.twinscreen.app.ui.theme.SgType
import java.util.Locale

@Composable
internal fun EdgeHandle(
    showOverlay: Boolean,
    onToggle: () -> Unit,
    modifier: Modifier = Modifier,
) {
    // Thin edge handle on the left border (does not cover desktop corners).
    Box(
        modifier = modifier
            .width(14.dp)
            .height(72.dp)
            .background(SgOverlay.panel, RoundedCornerShape(topEnd = 6.dp, bottomEnd = 6.dp))
            .border(1.dp, SgOverlay.border, RoundedCornerShape(topEnd = 6.dp, bottomEnd = 6.dp))
            .clickable(onClick = onToggle),
        contentAlignment = Alignment.Center,
    ) {
        Box(
            modifier = Modifier
                .width(2.dp)
                .height(28.dp)
                .background(if (showOverlay) SgOverlay.accent else SgOverlay.muted),
        )
    }
}

@Composable
internal fun OverlayHintBanner(
    visible: Boolean,
    modifier: Modifier = Modifier,
) {
    AnimatedVisibility(
        visible = visible,
        modifier = modifier,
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
}

@Composable
internal fun ConnectionStatusBanner(
    reconnectingAttempt: Int?,
    searchingWifi: Boolean,
    modifier: Modifier = Modifier,
) {
    if (reconnectingAttempt == null && !searchingWifi) return
    Text(
        text = if (searchingWifi) "SIN CABLE · BUSCANDO LA PC POR WI-FI" else "RECONECTANDO · ${reconnectingAttempt}/3",
        color = SgOverlay.warn,
        style = SgType.title,
        modifier = modifier
            .background(SgOverlay.panel, RoundedCornerShape(8.dp))
            .border(1.dp, SgOverlay.border, RoundedCornerShape(8.dp))
            .padding(horizontal = 22.dp, vertical = 14.dp),
    )
}

@Composable
internal fun ControlOverlayPanel(
    host: HostEndpoint,
    stats: StreamStats,
    touchEnabled: Boolean,
    visible: Boolean,
    onToggleTouch: () -> Unit,
    onDisconnect: () -> Unit,
    modifier: Modifier = Modifier,
) {
    AnimatedVisibility(
        visible = visible,
        modifier = modifier,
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
            OverlayActionButtons(
                touchEnabled = touchEnabled,
                onToggleTouch = onToggleTouch,
                onDisconnect = onDisconnect,
            )
        }
    }
}

@Composable
private fun OverlayActionButtons(
    touchEnabled: Boolean,
    onToggleTouch: () -> Unit,
    onDisconnect: () -> Unit,
) {
    Row(horizontalArrangement = Arrangement.spacedBy(10.dp)) {
        OutlinedButton(
            onClick = onToggleTouch,
            shape = RoundedCornerShape(6.dp),
            border = BorderStroke(1.dp, if (touchEnabled) SgOverlay.accent else SgOverlay.border),
            colors = ButtonDefaults.outlinedButtonColors(
                contentColor = if (touchEnabled) SgOverlay.accent else SgOverlay.muted,
            ),
        ) {
            Text(if (touchEnabled) "TÁCTIL ACTIVADO" else "TÁCTIL APAGADO", style = SgType.label)
        }
        OutlinedButton(
            onClick = onDisconnect,
            shape = RoundedCornerShape(6.dp),
            border = BorderStroke(1.dp, SgOverlay.danger),
            colors = ButtonDefaults.outlinedButtonColors(contentColor = SgOverlay.danger),
        ) {
            Text("DESCONECTAR", style = SgType.label)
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
