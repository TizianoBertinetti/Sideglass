package com.twinscreen.app.ui.theme

import android.graphics.Typeface
import androidx.compose.foundation.isSystemInDarkTheme
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.darkColorScheme
import androidx.compose.material3.lightColorScheme
import androidx.compose.runtime.Composable
import androidx.compose.runtime.CompositionLocalProvider
import androidx.compose.runtime.staticCompositionLocalOf
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.text.TextStyle
import androidx.compose.ui.text.font.FontFamily
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.unit.em
import androidx.compose.ui.unit.sp

// Tokens from DESIGN.md: graphite + crystal cyan ("optical instrument").

data class SideglassExtraColors(
    val well: Color,
    val ok: Color,
    val warn: Color,
    val accentSoft: Color,
)

val LocalSideglassColors = staticCompositionLocalOf {
    SideglassExtraColors(
        well = Color(0xFF07090B),
        ok = Color(0xFF5BE49B),
        warn = Color(0xFFF5B94A),
        accentSoft = Color(0x246FD8F2),
    )
}

private val SideglassDarkColors = darkColorScheme(
    primary = Color(0xFF6FD8F2),
    onPrimary = Color(0xFF04212A),
    secondary = Color(0xFF5BE49B),
    background = Color(0xFF0B0D10),
    surface = Color(0xFF12151A),
    surfaceVariant = Color(0xFF1A1E25),
    outline = Color(0xFF252A33),
    outlineVariant = Color(0xFF252A33),
    onBackground = Color(0xFFEEF1F4),
    onSurface = Color(0xFFEEF1F4),
    onSurfaceVariant = Color(0xFF7D8693),
    error = Color(0xFFFF6B6B),
)

private val SideglassLightColors = lightColorScheme(
    primary = Color(0xFF0A7EA4),
    onPrimary = Color(0xFFFFFFFF),
    secondary = Color(0xFF15803D),
    background = Color(0xFFF3F5F7),
    surface = Color(0xFFFFFFFF),
    surfaceVariant = Color(0xFFE3E8ED),
    outline = Color(0xFFCBD3DB),
    outlineVariant = Color(0xFFCBD3DB),
    onBackground = Color(0xFF0E1318),
    onSurface = Color(0xFF0E1318),
    onSurfaceVariant = Color(0xFF5B6672),
    error = Color(0xFFDC2626),
)

private val DarkExtra = SideglassExtraColors(
    well = Color(0xFF07090B),
    ok = Color(0xFF5BE49B),
    warn = Color(0xFFF5B94A),
    accentSoft = Color(0x246FD8F2),
)

private val LightExtra = SideglassExtraColors(
    well = Color(0xFFE9EDF1),
    ok = Color(0xFF15803D),
    warn = Color(0xFFB45309),
    accentSoft = Color(0x1F0A7EA4),
)

/** Colors for the floating panel over the streamed desktop: always the dark set, whatever the theme. */
object SgOverlay {
    val panel = Color(0xEB0B0D10)
    val border = Color(0xFF252A33)
    val text = Color(0xFFEEF1F4)
    val muted = Color(0xFF7D8693)
    val accent = Color(0xFF6FD8F2)
    val ok = Color(0xFF5BE49B)
    val warn = Color(0xFFF5B94A)
    val danger = Color(0xFFFF6B6B)
}

/** Instrument typography: condensed uppercase labels, readouts with tabular digits, monospace data. */
object SgType {
    val condensed: FontFamily = FontFamily(Typeface.create("sans-serif-condensed", Typeface.NORMAL))

    val wordmark = TextStyle(
        fontFamily = condensed,
        fontWeight = FontWeight.Medium,
        fontSize = 20.sp,
        letterSpacing = 0.28.em,
    )
    val label = TextStyle(
        fontFamily = condensed,
        fontWeight = FontWeight.Medium,
        fontSize = 12.sp,
        letterSpacing = 0.14.em,
    )
    val title = TextStyle(
        fontFamily = condensed,
        fontWeight = FontWeight.Medium,
        fontSize = 16.sp,
        letterSpacing = 0.12.em,
    )
    val readout = TextStyle(
        fontFamily = condensed,
        fontWeight = FontWeight.Normal,
        fontSize = 30.sp,
        fontFeatureSettings = "tnum",
    )
    val mono = TextStyle(
        fontFamily = FontFamily.Monospace,
        fontSize = 13.sp,
        fontFeatureSettings = "tnum",
    )
}

@Composable
fun TwinScreenTheme(
    darkTheme: Boolean = isSystemInDarkTheme(),
    content: @Composable () -> Unit,
) {
    val colors = if (darkTheme) SideglassDarkColors else SideglassLightColors
    val extra = if (darkTheme) DarkExtra else LightExtra
    CompositionLocalProvider(LocalSideglassColors provides extra) {
        MaterialTheme(
            colorScheme = colors,
            content = content,
        )
    }
}
