package com.twinscreen.app.data.discovery

import android.util.Log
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
    fun discoverHosts(): Flow<List<HostEndpoint>> = channelFlow {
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
                    val pingBytes = "TWINSCREEN_PING".toByteArray(Charsets.UTF_8)
                    while (isActive) {
                        sendPacedSubnetProbes(probeSocket, pingBytes)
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

    private suspend fun sendPacedSubnetProbes(socket: DatagramSocket, payload: ByteArray) {
        val localIp = findLocalWifiIpv4() ?: return
        val bytes = localIp.address
        if (bytes.size != 4) return

        val selfOctet = bytes[3].toInt() and 0xFF
        val targetBytes = bytes.copyOf()

        // First try subnet broadcast (.255)
        targetBytes[3] = 255.toByte()
        runCatching {
            val bcast = InetAddress.getByAddress(targetBytes)
            socket.send(DatagramPacket(payload, payload.size, bcast, port))
        }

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

    private fun parseBeacon(text: String, ip: String): HostEndpoint? {
        val parts = text.split('|')
        if (parts.size != 6 || parts[0] != "TWINSCREEN") return null
        return HostEndpoint(
            hostname = parts[1],
            ip = ip,
            port = parts[2].toIntOrNull() ?: 55101,
            width = parts[3].toIntOrNull() ?: 1920,
            height = parts[4].toIntOrNull() ?: 1200,
            fps = parts[5].toIntOrNull() ?: 60,
            lastSeenMs = System.currentTimeMillis(),
        )
    }
}
