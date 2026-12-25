package com.twinscreen.app.ui.screens.connect

import androidx.compose.animation.core.LinearEasing
import androidx.compose.animation.core.RepeatMode
import androidx.compose.animation.core.animateFloat
import androidx.compose.animation.core.infiniteRepeatable
import androidx.compose.animation.core.rememberInfiniteTransition
import androidx.compose.animation.core.tween
import androidx.compose.foundation.Canvas
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.padding
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.runtime.State
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.geometry.Offset
import androidx.compose.ui.geometry.Size
import androidx.compose.ui.graphics.Brush
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.graphics.drawscope.DrawScope
import androidx.compose.ui.graphics.drawscope.Stroke
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.text.style.TextAlign
import androidx.compose.ui.unit.dp
import com.twinscreen.app.ui.theme.LocalSideglassColors
import com.twinscreen.app.ui.theme.SgType

private data class ViewfinderColors(
    val well: Color,
    val border: Color,
    val muted: Color,
    val accent: Color,
    val ok: Color,
)

/**
 * The tablet as an optical viewfinder: corner brackets, ruler ticks and a scan line that sweeps
 * while no PC has been found yet. The bottom right shows this screen's real resolution.
 */
@Composable
internal fun Viewfinder(found: Int, modifier: Modifier = Modifier) {
    val extra = LocalSideglassColors.current
    val colors = ViewfinderColors(
        well = extra.well,
        border = MaterialTheme.colorScheme.outline,
        muted = MaterialTheme.colorScheme.onSurfaceVariant,
        accent = MaterialTheme.colorScheme.primary,
        ok = extra.ok,
    )
    val searching = found == 0

    val scan = if (searching) rememberScan() else null
    val metrics = LocalContext.current.resources.displayMetrics
    val screenW = maxOf(metrics.widthPixels, metrics.heightPixels)
    val screenH = minOf(metrics.widthPixels, metrics.heightPixels)

    Box(modifier = modifier) {
        ViewfinderCanvas(
            searching = searching,
            scan = scan,
            colors = colors,
            modifier = Modifier.fillMaxSize(),
        )
        ViewfinderStatusOverlay(
            found = found,
            searching = searching,
            colors = colors,
            modifier = Modifier
                .align(Alignment.Center)
                .padding(horizontal = 40.dp)
                .padding(top = 64.dp),
        )
        Text(
            text = if (searching) "WI-FI · UDP 55100" else "WI-FI · LISTO",
            style = SgType.label,
            color = colors.muted,
            modifier = Modifier
                .align(Alignment.BottomStart)
                .padding(start = 28.dp, bottom = 24.dp),
        )
        Text(
            text = "$screenW × $screenH",
            style = SgType.mono,
            color = colors.muted,
            modifier = Modifier
                .align(Alignment.BottomEnd)
                .padding(end = 28.dp, bottom = 24.dp),
        )
    }
}

@Composable
private fun rememberScan(): State<Float> =
    rememberInfiniteTransition(label = "scan").animateFloat(
        initialValue = 0f,
        targetValue = 1f,
        animationSpec = infiniteRepeatable(tween(2600, easing = LinearEasing), RepeatMode.Reverse),
        label = "scanY",
    )

/** [scan] is only read while drawing: the sweep repaints the canvas without recomposing the screen. */
@Composable
private fun ViewfinderCanvas(
    searching: Boolean,
    scan: State<Float>?,
    colors: ViewfinderColors,
    modifier: Modifier = Modifier,
) {
    Canvas(modifier = modifier) {
        val inset = 12.dp.toPx()
        val left = inset
        val top = inset
        val right = size.width - inset
        val bottom = size.height - inset
        drawRect(colors.well, topLeft = Offset(left, top), size = Size(right - left, bottom - top))
        drawRect(
            colors.border,
            topLeft = Offset(left, top),
            size = Size(right - left, bottom - top),
            style = Stroke(width = 1.dp.toPx()),
        )

        drawViewfinderRulers(left, top, right, bottom, colors.border)

        // Centre crosshair.
        val cx = size.width / 2f
        val cy = size.height / 2f
        val ch = 9.dp.toPx()
        drawLine(colors.muted.copy(alpha = 0.5f), Offset(cx - ch, cy), Offset(cx + ch, cy), strokeWidth = 1.dp.toPx())
        drawLine(colors.muted.copy(alpha = 0.5f), Offset(cx, cy - ch), Offset(cx, cy + ch), strokeWidth = 1.dp.toPx())

        if (scan != null) {
            drawViewfinderScanLine(left, top, right, bottom, scan.value, colors.accent)
        }
        drawViewfinderBrackets(left, top, right, bottom, if (searching) colors.accent else colors.ok)
    }
}

private fun DrawScope.drawViewfinderRulers(
    left: Float,
    top: Float,
    right: Float,
    bottom: Float,
    border: Color,
) {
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
}

private fun DrawScope.drawViewfinderScanLine(
    left: Float,
    top: Float,
    right: Float,
    bottom: Float,
    scan: Float,
    accent: Color,
) {
    // Scan line with a fading trail.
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

private fun DrawScope.drawViewfinderBrackets(
    left: Float,
    top: Float,
    right: Float,
    bottom: Float,
    bracket: Color,
) {
    // Viewfinder corner brackets just outside the frame.
    val off = 6.dp.toPx()
    val len = 30.dp.toPx()
    val th = 2.5.dp.toPx()
    val l = left - off
    val t = top - off
    val r = right + off
    val b = bottom + off
    drawLine(bracket, Offset(l, t), Offset(l + len, t), strokeWidth = th)
    drawLine(bracket, Offset(l, t), Offset(l, t + len), strokeWidth = th)
    drawLine(bracket, Offset(r, t), Offset(r - len, t), strokeWidth = th)
    drawLine(bracket, Offset(r, t), Offset(r, t + len), strokeWidth = th)
    drawLine(bracket, Offset(l, b), Offset(l + len, b), strokeWidth = th)
    drawLine(bracket, Offset(l, b), Offset(l, b - len), strokeWidth = th)
    drawLine(bracket, Offset(r, b), Offset(r - len, b), strokeWidth = th)
    drawLine(bracket, Offset(r, b), Offset(r, b - len), strokeWidth = th)
}

@Composable
private fun ViewfinderStatusOverlay(
    found: Int,
    searching: Boolean,
    colors: ViewfinderColors,
    modifier: Modifier = Modifier,
) {
    Column(
        modifier = modifier,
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
            color = if (searching) colors.accent else colors.ok,
        )
        Text(
            text = if (searching) {
                "Abrí SideGlass en Windows. Por cable USB la conexión es automática."
            } else {
                "Elegila en la lista para usar esta pantalla como monitor."
            },
            style = MaterialTheme.typography.bodyMedium,
            color = colors.muted,
            textAlign = TextAlign.Center,
        )
    }
}
