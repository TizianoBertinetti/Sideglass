package com.twinscreen.app.data.discovery

import android.util.Log
import com.twinscreen.app.data.security.Secure
import com.twinscreen.app.domain.model.HostEndpoint
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.channels.Channel
import kotlinx.coroutines.coroutineScope
import kotlinx.coroutines.currentCoroutineContext
import kotlinx.coroutines.delay
import kotlinx.coroutines.flow.Flow
import kotlinx.coroutines.flow.channelFlow
import kotlinx.coroutines.flow.flowOn
import kotlinx.coroutines.isActive
import kotlinx.coroutines.launch
import java.net.DatagramPacket
import java.net.DatagramSocket
import java.net.Inet4Address
import java.net.InetAddress
import java.net.InetSocketAddress
import java.net.NetworkInterface
import java.net.SocketTimeoutException

class UdpDiscoveryClient(
    private val port: Int = 55100,
) {
    fun discoverHosts(sweepAfterMs: Long = SWEEP_AFTER_MS): Flow<List<HostEndpoint>> = channelFlow {
        val hosts = LinkedHashMap<String, HostEndpoint>()
        val probeSocket = DatagramSocket().apply {
            broadcast = true
            soTimeout = 300
        }
        val broadcastSocket = runCatching {
            DatagramSocket(null).apply {
                reuseAddress = true
                broadcast = true
                soTimeout = 300
                bind(InetSocketAddress(port))
            }
        }.getOrNull()

        val incoming = Channel<HostEndpoint>(Channel.BUFFERED)

        try {
            coroutineScope {
                // 1. Reader for unicast replies on probeSocket
                launch(Dispatchers.IO) {
                    receiveLoop(probeSocket, incoming)
                }

                // 2. Reader for broadcasts on :55100
                if (broadcastSocket != null) {
                    launch(Dispatchers.IO) {
                        receiveLoop(broadcastSocket, incoming)
                    }
                }

                // 3. Paced subnet prober (avoids Android kernel ARP table overflow)
                launch(Dispatchers.IO) {
                    val pingBytes = "SIDEGLASS_PING".toByteArray(Charsets.UTF_8)
                    val startMs = System.currentTimeMillis()
                    var lastSweepMs = 0L
                    while (isActive) {
                        val now = System.currentTimeMillis()
                        val sweep = shouldSweep(now - startMs, now - lastSweepMs, hosts.isNotEmpty(), sweepAfterMs)
                        if (sweep) lastSweepMs = now
                        sendProbes(probeSocket, pingBytes, sweep)
                        delay(4000L)
                    }
                }

                // 4. Aggregator emitting updated host list
                launch(Dispatchers.IO) {
                    while (isActive) {
                        val endpoint = incoming.tryReceive().getOrNull()
                        if (endpoint != null) {
                            val isNew = !hosts.containsKey(endpoint.ip)
                            hosts[endpoint.ip] = endpoint
                            if (isNew) {
                                Log.i("TwinScreen", "Discovered host: ${endpoint.hostname} (${endpoint.ip}:${endpoint.port})")
                            }
                            send(hosts.values.toList())
                        } else {
                            val now = System.currentTimeMillis()
                            val removed = hosts.entries.removeAll { (_, h) -> now - h.lastSeenMs > 12_000 }
                            if (removed) {
                                send(hosts.values.toList())
                            }
                            delay(100L)
                        }
                    }
                }
            }
        } finally {
            incoming.close()
            runCatching { probeSocket.close() }
            runCatching { broadcastSocket?.close() }
        }
    }.flowOn(Dispatchers.IO)

    private suspend fun receiveLoop(socket: DatagramSocket, out: Channel<HostEndpoint>) {
        val buffer = ByteArray(512)
        while (currentCoroutineContext().isActive) {
            try {
                val packet = DatagramPacket(buffer, buffer.size)
                socket.receive(packet)
                val text = String(packet.data, 0, packet.length, Charsets.UTF_8).trim()
                val ip = packet.address.hostAddress ?: continue
                val parsed = parseBeacon(text, ip)
                if (parsed != null) {
                    out.trySend(parsed)
                }
            } catch (_: SocketTimeoutException) {
                // Poll timeout
            } catch (_: Exception) {
                break
            }
        }
    }

    private suspend fun sendProbes(socket: DatagramSocket, payload: ByteArray, sweep: Boolean) {
        val localIp = findLocalWifiIpv4() ?: return
        val bytes = localIp.address
        if (bytes.size != 4) return

        val selfOctet = bytes[3].toInt() and 0xFF
        val targetBytes = bytes.copyOf()

        // First the subnet broadcast: .255 only on a /24, mesh and office networks are larger
        runCatching {
            targetBytes[3] = 255.toByte()
            val own = NetworkInterface.getByInetAddress(localIp)?.interfaceAddresses?.firstOrNull { it.address == localIp }
            val bcast = own?.broadcast ?: InetAddress.getByAddress(targetBytes)
            socket.send(DatagramPacket(payload, payload.size, bcast, port))
        }

        if (!sweep) return
        // Then scan 1..254 in small paced batches so Android ARP table never overflows
        for (hostOctet in 1..254) {
            if (!currentCoroutineContext().isActive) return
            if (hostOctet == selfOctet) continue
            targetBytes[3] = hostOctet.toByte()
            runCatching {
                val addr = InetAddress.getByAddress(targetBytes)
                socket.send(DatagramPacket(payload, payload.size, addr, port))
            }
            if (hostOctet % 16 == 0) {
                delay(20L)
            }
        }
    }

    private fun findLocalWifiIpv4(): Inet4Address? {
        return runCatching {
            val interfaces = NetworkInterface.getNetworkInterfaces() ?: return null
            var fallback: Inet4Address? = null
            while (interfaces.hasMoreElements()) {
                val nif = interfaces.nextElement()
                if (!nif.isUp || nif.isLoopback) continue
                val addrs = nif.inetAddresses
                while (addrs.hasMoreElements()) {
                    val addr = addrs.nextElement()
                    if (addr is Inet4Address && addr.isSiteLocalAddress) {
                        if (nif.name.startsWith("wlan")) return addr
                        if (fallback == null) fallback = addr
                    }
                }
            }
            fallback
        }.getOrNull()
    }
}

internal const val SWEEP_AFTER_MS = 6_000L

/**
 * The beacon and the subnet broadcast find the PC on normal networks. Probing all 254 addresses (some
 * networks drop broadcasts) is left for when nothing showed up, and only every 30 s: it can trip
 * alarms on office networks and uses battery.
 */
internal fun shouldSweep(
    sinceStartMs: Long,
    sinceLastSweepMs: Long,
    foundAny: Boolean,
    afterMs: Long = SWEEP_AFTER_MS,
): Boolean = !foundAny && sinceStartMs >= afterMs && sinceLastSweepMs >= 30_000

/** `SIDEGLASS|2|name|port|w|h|fps|keyId`; `TWINSCREEN|...` is a PC with the old version. */
internal fun parseBeacon(text: String, ip: String): HostEndpoint? {
    val parts = text.split('|')
    val current = parts.size == 8 && parts[0] == "SIDEGLASS"
    val old = parts.size == 6 && parts[0] == "TWINSCREEN"
    if (!current && !old) return null
    val at = if (current) 2 else 1
    return HostEndpoint(
        hostname = parts[at],
        ip = ip,
        port = parts[at + 1].toIntOrNull() ?: 55101,
        width = parts[at + 2].toIntOrNull() ?: 1920,
        height = parts[at + 3].toIntOrNull() ?: 1200,
        fps = parts[at + 4].toIntOrNull() ?: 60,
        lastSeenMs = System.currentTimeMillis(),
        keyId = if (current) parts[7] else "",
        compatible = current && parts[1] == Secure.PROTOCOL_VERSION.toString(),
    )
}
