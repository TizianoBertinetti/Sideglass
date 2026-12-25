package com.twinscreen.app.ui.screens.connect

import android.app.Application
import android.content.Context
import android.net.wifi.WifiManager
import androidx.lifecycle.AndroidViewModel
import androidx.lifecycle.viewModelScope
import com.twinscreen.app.data.discovery.UdpDiscoveryClient
import com.twinscreen.app.data.security.PairingStore
import com.twinscreen.app.data.security.Secure
import com.twinscreen.app.domain.model.HostEndpoint
import kotlinx.coroutines.Job
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow
import kotlinx.coroutines.flow.catch
import kotlinx.coroutines.flow.firstOrNull
import kotlinx.coroutines.flow.mapNotNull
import kotlinx.coroutines.flow.update
import kotlinx.coroutines.launch
import kotlinx.coroutines.withTimeoutOrNull

data class ConnectUiState(
    val discoveredHosts: List<HostEndpoint> = emptyList(),
    val manualIp: String = "",
    val manualPort: String = "55101",
    val activeConnection: HostEndpoint? = null,
    val errorMessage: String? = null,
    val pairedIds: Set<String> = emptySet(),
    val pairingCode: String = "",
    val pairingMessage: String? = null,
)

class ConnectViewModel(
    application: Application,
) : AndroidViewModel(application) {

    private val discoveryClient = UdpDiscoveryClient()
    private val prefs = application.getSharedPreferences("twinscreen_prefs", Context.MODE_PRIVATE)
    private val pairing = PairingStore(application)
    private var discoveryJob: Job? = null
    private var inForeground = true

    private companion object {
        const val WIFI_SEARCH_MS = 8_000L
    }

    private val _state = MutableStateFlow(
        ConnectUiState(
            manualIp = prefs.getString("last_manual_ip", "") ?: "",
            manualPort = prefs.getString("last_manual_port", "55101") ?: "55101",
            pairedIds = pairing.pairedIds(),
        )
    )
    val state: StateFlow<ConnectUiState> = _state.asStateFlow()

    init {
        updateDiscovery()
    }

    fun setForeground(foreground: Boolean) {
        if (inForeground == foreground) return
        inForeground = foreground
        // USB pairing happens while the app is in the background.
        if (foreground) _state.update { it.copy(pairedIds = pairing.pairedIds()) }
        updateDiscovery()
    }

    private fun updateDiscovery() {
        val shouldScan = inForeground && _state.value.activeConnection == null
        if (shouldScan) {
            if (discoveryJob?.isActive == true) return
            discoveryJob = viewModelScope.launch {
                discoveryClient.discoverHosts()
                    .catch { ex ->
                        _state.update { it.copy(errorMessage = "UDP discovery error: ${ex.message}") }
                    }
                    .collect { hosts ->
                        _state.update { it.copy(discoveredHosts = hosts) }
                    }
            }
        } else {
            discoveryJob?.cancel()
            discoveryJob = null
        }
    }

    fun onManualIpChanged(ip: String) {
        _state.update { it.copy(manualIp = ip, errorMessage = null) }
    }

    fun onManualPortChanged(port: String) {
        val clean = port.filter { ch -> ch.isDigit() }.take(5)
        _state.update { it.copy(manualPort = clean, errorMessage = null) }
    }

    fun connectToHost(host: HostEndpoint) {
        val current = _state.value.activeConnection
        // Already streaming from this host (e.g. a repeated launch intent): keep the session.
        if (current != null && current.ip == host.ip && current.port == host.port) return
        _state.update { it.copy(activeConnection = host, errorMessage = null) }
        updateDiscovery()
    }

    /** The cable was unplugged: the same PC, by its pairing key, on the Wi-Fi network. */
    suspend fun findOverWifi(keyId: String): HostEndpoint? {
        // While streaming the activity lets this lock go, and without it Android drops the PC's announcements.
        val wifi = getApplication<Application>().getSystemService(Context.WIFI_SERVICE) as? WifiManager
        val lock = wifi?.createMulticastLock("SideGlassCableOut")?.apply { setReferenceCounted(false) }
        runCatching { lock?.acquire() }
        try {
            return withTimeoutOrNull(WIFI_SEARCH_MS) {
                discoveryClient.discoverHosts(sweepAfterMs = 3_000)
                    .mapNotNull { hosts -> hosts.firstOrNull { it.compatible && it.keyId == keyId } }
                    .catch { }
                    .firstOrNull()
            }
        } finally {
            runCatching { lock?.release() }
        }
    }

    fun connectManual() {
        val current = _state.value
        val ip = current.manualIp.trim()
        val port = current.manualPort.toIntOrNull()
        if (ip.isEmpty()) {
            _state.update { it.copy(errorMessage = "Ingresá la IP local del PC") }
            return
        }
        if (port == null || port !in 1..65535) {
            _state.update { it.copy(errorMessage = "Puerto inválido (usá 55101)") }
            return
        }
        prefs.edit()
            .putString("last_manual_ip", ip)
            .putString("last_manual_port", port.toString())
            .apply()

        connectToHost(
            HostEndpoint(
                hostname = ip,
                ip = ip,
                port = port,
            )
        )
    }

    fun onPairingCodeChanged(code: String) {
        _state.update { it.copy(pairingCode = code, pairingMessage = null) }
    }

    fun pairWithCode() = save(Secure.parsePairingCode(_state.value.pairingCode), "Código incorrecto: revisalo")

    fun pairWithQr(text: String) =
        save(Secure.parsePairingUri(text)?.first, "Ese QR no es de esta versión de SideGlass")

    fun onPairingError(message: String) {
        _state.update { it.copy(pairingMessage = message) }
    }

    private fun save(key: ByteArray?, invalid: String) {
        val message = when {
            key == null -> invalid
            !pairing.save(key) -> "Android no pudo guardar la clave de forma segura"
            else -> "PC emparejada: elegila en la lista"
        }
        _state.update {
            it.copy(
                pairedIds = pairing.pairedIds(),
                pairingCode = if (key == null) it.pairingCode else "",
                pairingMessage = message,
                errorMessage = null,
            )
        }
    }

    fun disconnect(error: String? = null) {
        // The PC may have been paired over USB with the app already open.
        _state.update { it.copy(activeConnection = null, errorMessage = error, pairedIds = pairing.pairedIds()) }
        updateDiscovery()
    }
}
