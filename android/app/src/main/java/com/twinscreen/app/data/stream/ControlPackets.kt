package com.twinscreen.app.data.stream

import java.nio.ByteBuffer
import java.nio.ByteOrder

/** Lo que la tablet le manda a la PC, byte por byte como lo lee `host/src/protocol.hpp`. */
internal object ControlPackets {
    const val MAGIC = 0x54574E53 // "TWNS"
    const val HEADER_SIZE = 12

    private const val TYPE_TOUCH = 0x03
    private const val TYPE_REQUEST_KEYFRAME = 0x05
    private const val TYPE_CLIENT_HELLO = 0x06
    private const val TYPE_FEEDBACK = 0x07

    fun touch(action: Int, xNorm: Int, yNorm: Int): ByteArray = packet(TYPE_TOUCH, 8) {
        put(action.toByte())
        put(0)
        putU16(xNorm)
        putU16(yNorm)
        putShort(0)
    }

    fun requestKeyFrame(): ByteArray = packet(TYPE_REQUEST_KEYFRAME, 0) {}

    fun feedback(queueDelayMs: Int, lostFrames: Int, recvKbps: Int, rendered: Int): ByteArray = packet(TYPE_FEEDBACK, 10) {
        putU16(queueDelayMs)
        putU16(lostFrames)
        putInt(recvKbps.coerceAtLeast(0))
        putU16(rendered)
    }

    /** @param screenMm physical size of the screen (width, height); 0 = unknown. */
    fun clientHello(udpPort: Int, flags: Int, limits: DecoderLimits, screenMm: Pair<Int, Int>): ByteArray =
        packet(TYPE_CLIENT_HELLO, 16) {
            putU16(udpPort)
            putU16(flags)
            putU16(limits.maxWidth)
            putU16(limits.maxHeight)
            putInt(limits.maxBlocksPerFrame)
            putU16(screenMm.first)
            putU16(screenMm.second)
        }

    private fun packet(type: Int, size: Int, payload: ByteBuffer.() -> Unit): ByteArray =
        ByteBuffer.allocate(HEADER_SIZE + size).order(ByteOrder.BIG_ENDIAN).apply {
            putInt(MAGIC)
            put(type.toByte())
            put(0)
            putShort(0)
            putInt(size)
            payload()
        }.array()

    private fun ByteBuffer.putU16(value: Int) {
        putShort(value.coerceIn(0, 0xFFFF).toShort())
    }
}
