package com.twinscreen.app

import android.content.Context
import android.content.Intent
import android.net.wifi.WifiManager
import android.os.Build
import android.os.Bundle
import android.view.WindowManager
import androidx.activity.ComponentActivity
import androidx.activity.compose.setContent
import androidx.activity.viewModels
import androidx.compose.foundation.isSystemInDarkTheme
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.setValue
import androidx.core.view.WindowCompat
import androidx.core.view.WindowInsetsCompat
import androidx.core.view.WindowInsetsControllerCompat
import androidx.lifecycle.compose.collectAsStateWithLifecycle
import androidx.lifecycle.viewmodel.compose.viewModel
import com.google.mlkit.common.MlKitException
import com.google.mlkit.vision.barcode.common.Barcode
import com.google.mlkit.vision.codescanner.GmsBarcodeScannerOptions
import com.google.mlkit.vision.codescanner.GmsBarcodeScanning
import com.twinscreen.app.domain.model.HostEndpoint
import com.twinscreen.app.ui.screens.connect.ConnectScreen
import com.twinscreen.app.ui.screens.connect.ConnectViewModel
import com.twinscreen.app.ui.screens.display.DisplayScreen
import com.twinscreen.app.ui.theme.TwinScreenTheme

class MainActivity : ComponentActivity() {
    private var multicastLock: WifiManager.MulticastLock? = null
    private var wifiLock: WifiManager.WifiLock? = null
    private val vm: ConnectViewModel by viewModels()
    private var isForeground = false
    private var isStreamingState = false

    /** Set by `adb shell am start ... --es host 127.0.0.1` (TwinScreen.exe over USB) to connect at once. */
    private var autoConnect by mutableStateOf<HostEndpoint?>(null)

    private fun parseAutoConnect(intent: Intent?): HostEndpoint? {
        intent?.getStringExtra("decoder")?.let { com.twinscreen.app.data.stream.DecoderOverrides.forcedName = it }
        intent?.getStringExtra("decoderAttempt")?.toIntOrNull()?.let {
            com.twinscreen.app.data.stream.DecoderOverrides.firstAttempt = it
        }
        val host = intent?.getStringExtra("host")?.trim().orEmpty()
        if (host.isEmpty()) return null
        val port = intent?.getStringExtra("port")?.toIntOrNull() ?: 55101
        val label = if (host == "127.0.0.1") "USB" else host
        return HostEndpoint(hostname = label, ip = host, port = port)
    }

    /** Google code scanner: the camera runs inside Play services, so no camera permission. */
    private fun scanPairingQr() {
        val options = GmsBarcodeScannerOptions.Builder().setBarcodeFormats(Barcode.FORMAT_QR_CODE).build()
        GmsBarcodeScanning.getClient(this, options).startScan()
            .addOnSuccessListener { vm.pairWithQr(it.rawValue.orEmpty()) }
            .addOnFailureListener {
                when ((it as? MlKitException)?.errorCode) {
                    MlKitException.CODE_SCANNER_CANCELLED -> Unit
                    MlKitException.CODE_SCANNER_UNAVAILABLE -> vm.onPairingError(
                        "Google todavía está bajando el lector de QR: probá en un minuto o escribí el código",
                    )
                    else -> vm.onPairingError("No se pudo abrir el lector de QR (${it.message}): escribí el código")
                }
            }
    }

    override fun onNewIntent(intent: Intent) {
        super.onNewIntent(intent)
        setIntent(intent)
        autoConnect = parseAutoConnect(intent)
    }

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        WindowCompat.setDecorFitsSystemWindows(window, false)
        // Recreated (theme, font size, split screen): the old launch intent must not cut the current session.
        if (savedInstanceState == null) autoConnect = parseAutoConnect(intent)

        val wifi = applicationContext.getSystemService(Context.WIFI_SERVICE) as? WifiManager
        multicastLock = wifi?.createMulticastLock("TwinScreenDiscovery")?.apply {
            setReferenceCounted(false)
        }
        val lockMode = if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.Q) {
            WifiManager.WIFI_MODE_FULL_LOW_LATENCY
        } else {
            @Suppress("DEPRECATION")
            WifiManager.WIFI_MODE_FULL_HIGH_PERF
        }
        wifiLock = wifi?.createWifiLock(lockMode, "TwinScreenLowLatency")?.apply {
            setReferenceCounted(false)
        }

        setContent {
            TwinScreenTheme {
                val state by vm.state.collectAsStateWithLifecycle()

                val pending = autoConnect
                LaunchedEffect(pending) {
                    if (pending != null) {
                        vm.connectToHost(pending)
                        autoConnect = null
                    }
                }

                val isDark = isSystemInDarkTheme()
                val isStreaming = state.activeConnection != null
                LaunchedEffect(isStreaming, isDark) {
                    isStreamingState = isStreaming
                    setImmersiveMode(isStreaming, isDark)
                    syncLocks()
                }

                val activeHost = state.activeConnection
                if (activeHost != null) {
                    DisplayScreen(
                        host = activeHost,
                        onDisconnect = { err -> vm.disconnect(err) },
                        findOverWifi = vm::findOverWifi,
                        onSwitchHost = vm::connectToHost,
                    )
                } else {
                    ConnectScreen(
                        state = state,
                        onManualIpChanged = vm::onManualIpChanged,
                        onManualPortChanged = vm::onManualPortChanged,
                        onConnectHost = vm::connectToHost,
                        onConnectManual = vm::connectManual,
                        onPairingCodeChanged = vm::onPairingCodeChanged,
                        onPairCode = vm::pairWithCode,
                        onScanQr = ::scanPairingQr,
                    )
                }
            }
        }
    }

    private fun syncLocks() {
        runCatching {
            val wantMulticast = isForeground && !isStreamingState
            if (wantMulticast && multicastLock?.isHeld == false) multicastLock?.acquire()
            else if (!wantMulticast && multicastLock?.isHeld == true) multicastLock?.release()
        }
        runCatching {
            val wantWifi = isForeground && isStreamingState
            if (wantWifi && wifiLock?.isHeld == false) wifiLock?.acquire()
            else if (!wantWifi && wifiLock?.isHeld == true) wifiLock?.release()
        }
    }

    override fun onStart() {
        super.onStart()
        isForeground = true
        vm.setForeground(true)
        syncLocks()
    }

    override fun onStop() {
        isForeground = false
        vm.setForeground(false)
        syncLocks()
        super.onStop()
    }

    override fun onDestroy() {
        runCatching {
            if (multicastLock?.isHeld == true) {
                multicastLock?.release()
            }
        }
        runCatching {
            if (wifiLock?.isHeld == true) {
                wifiLock?.release()
            }
        }
        super.onDestroy()
    }

    private fun setImmersiveMode(enabled: Boolean, isDark: Boolean) {
        val controller = WindowInsetsControllerCompat(window, window.decorView)
        if (enabled) {
            window.addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON)
            controller.hide(WindowInsetsCompat.Type.systemBars())
            controller.systemBarsBehavior =
                WindowInsetsControllerCompat.BEHAVIOR_SHOW_TRANSIENT_BARS_BY_SWIPE
        } else {
            window.clearFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON)
            controller.show(WindowInsetsCompat.Type.systemBars())
            controller.isAppearanceLightStatusBars = !isDark
            controller.isAppearanceLightNavigationBars = !isDark
        }
    }
}
