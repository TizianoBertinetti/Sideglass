package com.twinscreen.app.data.stream

import android.media.MediaFormat
import android.util.Log
import android.view.Surface
import com.twinscreen.app.data.security.Secure
import com.twinscreen.app.domain.model.StreamStats
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.Job
import kotlinx.coroutines.NonCancellable
import kotlinx.coroutines.awaitCancellation
import kotlinx.coroutines.cancelAndJoin
import kotlinx.coroutines.coroutineScope
import kotlinx.coroutines.ensureActive
import kotlinx.coroutines.isActive
import kotlinx.coroutines.launch
import kotlinx.coroutines.withContext
import kotlinx.coroutines.withTimeoutOrNull
import java.io.DataInputStream
import java.io.OutputStream
import java.net.DatagramSocket
import java.net.InetSocketAddress
import java.net.Socket
import java.util.concurrent.CancellationException
import java.util.concurrent.atomic.AtomicReference

/**
 * One connection to the PC, from connect() until it ends. Used once.
 *
 * @param activeDecoder decoder shared with the client, which releases it when the surface goes away.
 * @param isCurrent false once a newer session replaced this one.
 */
internal class StreamSession(
    private val hostIp: String,
    private val port: Int,
    private val surface: Surface,
    private val control: ControlWriter,
    private val activeDecoder: AtomicReference<H264Decoder?>,
    private val screenSizeMm: () -> Pair<Int, Int>,
    private val keyFor: (String) -> ByteArray?,
    private val onStats: (StreamStats) -> Unit,
    private val isCurrent: () -> Boolean,
) {
    private class Packet(val type: Int, val flags: Int, val size: Int)

    private val overWifi = hostIp != "127.0.0.1" && hostIp != "localhost"
    private val socket = Socket().apply {
        tcpNoDelay = true
        receiveBufferSize = SOCKET_BUFFER
        // The host sends at least a Ping every 2 s: a silent link for this long is dead
        // (e.g. Wi-Fi dropped without a FIN) and must end the session so it reconnects.
        soTimeout = READ_TIMEOUT_MS
    }

    @Volatile private var udpSocket: DatagramSocket? = null
    @Volatile private var format = StreamFormat()
    private val decoder = AtomicReference<H264Decoder?>(null)
    private var output: OutputStream? = null
    private var receiver: UdpVideoReceiver? = null
    private var receiving: Job? = null
    private val stats = StatsWindow("TCP")
    private val clean = CleanFrameTracker()
    private var frameBuffer = ByteArray(FIRST_FRAME_BUFFER)

    /** Throws when the link ends, for whatever reason. */
    suspend fun run() = coroutineScope {
        // Blocking socket calls ignore coroutine cancellation. Close the socket as soon as this
        // session is cancelled so connect()/reads end and the decoder (only one 1080p60 session
        // fits in the Snapdragon 680 VPU) is released before the next session needs it.
        val closer = launch {
            try {
                awaitCancellation()
            } finally {
                closeSockets()
            }
        }
        try {
            val input = connect()
            while (isActive) handle(readHeader(input), input)
        } finally {
            closer.cancel()
            cleanUp()
        }
    }

    private suspend fun CoroutineScope.connect(): DataInputStream {
        socket.connect(InetSocketAddress(hostIp, port), CONNECT_TIMEOUT_MS)
        // Nothing is read or written before both sides prove they share the pairing key.
        val link = Secure.clientHandshake(socket, keyFor)
        // connect() blocks and ignores coroutine cancellation: if this session was superseded
        // meanwhile (surface recreated, new launch intent), give up before touching shared state.
        ensureActive()
        if (!isCurrent()) throw CancellationException("superseded")

        val udp = if (overWifi) DatagramSocket(0) else null
        udpSocket = udp
        control.sendTo(link.output, hello(udp?.localPort ?: 0))
        output = link.output
        control.open(link.output)
        if (udp != null) startReceiver(udp, link.udpKey)
        return DataInputStream(link.input)
    }

    private fun hello(udpPort: Int): ByteArray {
        val limits = H264Decoder.commonLimits()
        val flags = (if (overWifi) FLAG_UDP else 0) or (if (H264Decoder.supportsHardwareHevc()) FLAG_HEVC else 0)
        Log.i("TwinScreen", "Decoder limits: $limits flags=$flags")
        return ControlPackets.clientHello(udpPort, flags, limits, screenSizeMm())
    }

    private fun CoroutineScope.startReceiver(udp: DatagramSocket, key: ByteArray) {
        udp.receiveBufferSize = SOCKET_BUFFER
        udp.soTimeout = UdpVideoReceiver.RECEIVE_TIMEOUT_MS
        val video = UdpVideoReceiver(udp, key, control, decoder::get, { format }, onStats) { runCatching { socket.close() } }
        receiver = video
        receiving = launch(Dispatchers.IO) { video.run() }
    }

    private fun readHeader(input: DataInputStream): Packet {
        val magic = input.readInt()
        check(magic == ControlPackets.MAGIC) { "Protocol desync (bad magic: 0x${magic.toString(16)})" }
        val type = input.readUnsignedByte()
        val flags = input.readUnsignedByte()
        input.readUnsignedShort() // reserved
        val size = input.readInt()
        check(size in 0..MAX_PAYLOAD) { "Invalid payload length: $size" }
        return Packet(type, flags, size)
    }

    private fun handle(packet: Packet, input: DataInputStream) {
        when {
            packet.type == TYPE_CONFIG && packet.size >= CONFIG_SIZE -> onConfig(input, packet.size)
            packet.type == TYPE_VIDEO_FRAME -> onFrame(input, packet)
            else -> input.skipBytes(packet.size) // Ping, or something newer than this app
        }
    }

    private fun onConfig(input: DataInputStream, size: Int) {
        val new = StreamFormat(input.readUnsignedShort(), input.readUnsignedShort(), input.readUnsignedShort())
        val hevc = input.readUnsignedShort() and FLAG_HEVC != 0
        input.skipBytes(size - CONFIG_SIZE)
        format = new
        receiver?.onNewFormat()
        clean.restart()
        releaseDecoder()
        val created = newDecoder(if (hevc) MediaFormat.MIMETYPE_VIDEO_HEVC else MediaFormat.MIMETYPE_VIDEO_AVC)
        if (overWifi) control.requestKeyFrame()
        val transport = if (overWifi) "UDP" else "TCP"
        onStats(StreamStats(new.width, new.height, new.fps, 0, 0, transport, codec = created.codecName))
    }

    private fun onFrame(input: DataInputStream, packet: Packet) {
        if (packet.size > frameBuffer.size) frameBuffer = ByteArray(packet.size)
        input.readFully(frameBuffer, 0, packet.size)
        val dec = decoder.get() ?: newDecoder(MediaFormat.MIMETYPE_VIDEO_AVC)
        check(!dec.isFailed) { "Hardware decoder failed" }
        val isKeyFrame = packet.flags and FLAG_KEYFRAME != 0
        if (clean.accepts(isKeyFrame)) decode(dec, packet.size, isKeyFrame)
        if (clean.shouldRequest(System.currentTimeMillis())) control.requestKeyFrame()
        stats.onFrame(packet.size)
        stats.takeIfDue(dec, format)?.let(onStats)
    }

    private fun decode(dec: H264Decoder, size: Int, isKeyFrame: Boolean) {
        if (!dec.decodeAccessUnit(frameBuffer, size, isKeyFrame)) {
            clean.onLoss()
            return
        }
        clean.onDecoded(isKeyFrame)
        if (isKeyFrame) clean.onKeyFrame()
    }

    private fun newDecoder(mime: String): H264Decoder =
        H264Decoder(surface, format.width, format.height, format.fps, mime).also {
            activeDecoder.set(it)
            decoder.set(it)
        }

    private fun releaseDecoder() {
        decoder.getAndSet(null)?.let {
            activeDecoder.compareAndSet(it, null)
            it.release()
        }
    }

    private fun closeSockets() {
        runCatching { socket.close() }
        runCatching { udpSocket?.close() }
    }

    private suspend fun cleanUp() {
        output?.let(control::close)
        runCatching { udpSocket?.close() }
        withContext(NonCancellable) {
            withTimeoutOrNull(1000L) { receiving?.cancelAndJoin() }
        }
        releaseDecoder()
        runCatching { socket.close() }
    }

    private companion object {
        const val TYPE_CONFIG = 0x01
        const val TYPE_VIDEO_FRAME = 0x02
        const val CONFIG_SIZE = 8
        const val MAX_PAYLOAD = 8 * 1024 * 1024
        const val FLAG_KEYFRAME = 0x01
        const val FLAG_UDP = 0x0001
        const val FLAG_HEVC = 0x0002
        const val CONNECT_TIMEOUT_MS = 5_000
        const val READ_TIMEOUT_MS = 10_000
        const val SOCKET_BUFFER = 1024 * 1024
        const val FIRST_FRAME_BUFFER = 256 * 1024
    }
}
