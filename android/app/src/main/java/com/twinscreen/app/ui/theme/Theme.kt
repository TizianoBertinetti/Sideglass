package com.twinscreen.app.ui.theme

import androidx.compose.foundation.isSystemInDarkTheme
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.darkColorScheme
import androidx.compose.material3.lightColorScheme
import androidx.compose.runtime.Composable
import androidx.compose.runtime.CompositionLocalProvider
import androidx.compose.runtime.staticCompositionLocalOf
import androidx.compose.ui.graphics.Color

data class SideglassExtraColors(
    val well: Color,
    val ok: Color,
    val okSoft: Color,
    val accentSoft: Color,
)

val LocalSideglassColors = staticCompositionLocalOf {
    SideglassExtraColors(
        well = Color(0xFF07080A),
        ok = Color(0xFF4ADE80),
        okSoft = Color(0x264ADE80),
        accentSoft = Color(0x2660A5FA),
    )
}

private val SideglassDarkColors = darkColorScheme(
    primary = Color(0xFF60A5FA),
    onPrimary = Color(0xFF081C3A),
    secondary = Color(0xFF4ADE80),
    background = Color(0xFF0A0B0D),
    surface = Color(0xFF141518),
    surfaceVariant = Color(0xFF1D2026),
    outline = Color(0xFF23262D),
    outlineVariant = Color(0xFF23262D),
    onBackground = Color(0xFFF7F8F8),
    onSurface = Color(0xFFF7F8F8),
    onSurfaceVariant = Color(0xFF8A8F98),
    error = Color(0xFFF87171),
)

private val SideglassLightColors = lightColorScheme(
    primary = Color(0xFF2563EB),
    onPrimary = Color(0xFFFFFFFF),
    secondary = Color(0xFF16A34A),
    background = Color(0xFFF8F9FA),
    surface = Color(0xFFFFFFFF),
    surfaceVariant = Color(0xFFF1F3F5),
    outline = Color(0xFFDEE2E6),
    outlineVariant = Color(0xFFDEE2E6),
    onBackground = Color(0xFF111827),
    onSurface = Color(0xFF111827),
    onSurfaceVariant = Color(0xFF6B7280),
    error = Color(0xFFDC2626),
)

private val DarkExtra = SideglassExtraColors(
    well = Color(0xFF07080A),
    ok = Color(0xFF4ADE80),
    okSoft = Color(0x244ADE80),
    accentSoft = Color(0x2460A5FA),
)

private val LightExtra = SideglassExtraColors(
    well = Color(0xFFF1F3F5),
    ok = Color(0xFF16A34A),
    okSoft = Color(0x1F16A34A),
    accentSoft = Color(0x1A2563EB),
)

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
