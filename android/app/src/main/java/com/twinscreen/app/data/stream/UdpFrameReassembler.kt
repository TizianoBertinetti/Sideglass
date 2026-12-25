package com.twinscreen.app.data.stream

/**
 * Reassembles fragmented H.264 / HEVC Access Units sent over UDP datagrams,
 * with single-loss recovery per [FEC_GROUP_SIZE] via XOR parity packets and
 * a 2-slot sliding window so out-of-order packets between consecutive frames
 * (N and N+1) do not drop frame N prematurely.
 */
class UdpFrameReassembler(
    initialCapacity: Int = 512 * 1024,
) {
    companion object {
        const val UDP_MAGIC_0: Byte = 0x54 // 'T'
        const val UDP_MAGIC_1: Byte = 0x57 // 'W'
        const val UDP_HEADER_SIZE = 20
        const val UDP_MAX_PAYLOAD = 1360
        const val FLAG_KEYFRAME = 0x01
        const val FLAG_FEC_PARITY = 0x02
        const val FEC_GROUP_SIZE = 6
        const val MAX_FRAME_SIZE = 8 * 1024 * 1024
    }

    sealed interface ReassemblyResult {
        data object Incomplete : ReassemblyResult
        data object FrameDropped : ReassemblyResult
        class Complete(
            val data: ByteArray,
            val size: Int,
            val isKeyFrame: Boolean,
            val hadGap: Boolean = false,
        ) : ReassemblyResult
    }

    private class FrameSlot(initialCapacity: Int) {
        var buffer = ByteArray(initialCapacity)
        var receivedFrags = BooleanArray(256)
        var parityBuf = ByteArray(64 * UDP_MAX_PAYLOAD)
        var receivedParity = BooleanArray(64)
        var frameId: Long = -1L
        var fragCount: Int = 0
        var groupCount: Int = 0
        var frameSize: Int = 0
        var flags: Int = 0
        var receivedCount: Int = 0

        fun isActive(): Boolean = frameId != -1L

        fun reset() {
            frameId = -1L
            receivedCount = 0
        }

        fun start(
            id: Long,
            fCount: Int,
            gCount: Int,
            fSize: Int,
            baseFlags: Int,
        ) {
            if (fSize > buffer.size) buffer = ByteArray(fSize)
            if (fCount > receivedFrags.size) {
                receivedFrags = BooleanArray(fCount)
            } else {
                receivedFrags.fill(false, 0, fCount)
            }
            if (gCount > receivedParity.size) {
                receivedParity = BooleanArray(gCount)
                parityBuf = ByteArray(gCount * UDP_MAX_PAYLOAD)
            } else {
                receivedParity.fill(false, 0, gCount)
            }
            frameId = id
            fragCount = fCount
            groupCount = gCount
            frameSize = fSize
            flags = baseFlags
            receivedCount = 0
        }
    }

    private val slots = Array(2) { FrameSlot(initialCapacity) }
    private var lastCompletedFrameId: Long = -1L
    /** Newest frame already counted, as completed or as lost (so no frame is counted twice). */
    private var lastAccountedFrameId: Long = -1L
    private var fecRecoveredCount: Int = 0
    private var lostFrames: Int = 0
    private var droppedOlderSlot: Boolean = false

    /** Send timestamp of the last accepted datagram (feeds [NetworkDelayEstimator]). */
    var lastSendTsUs: Int = 0
        private set
    var lastPacketAccepted: Boolean = false
        private set

    private fun isOlderOrEqual(a: Long, b: Long): Boolean = (a.toInt() - b.toInt()) <= 0
    private fun isStrictlyOlder(a: Long, b: Long): Boolean = (a.toInt() - b.toInt()) < 0

    fun onDatagram(packet: ByteArray, length: Int): ReassemblyResult {
        lastPacketAccepted = false
        if (length <= UDP_HEADER_SIZE || length > packet.size) {
            return ReassemblyResult.Incomplete
        }
        if (packet[0] != UDP_MAGIC_0 || packet[1] != UDP_MAGIC_1) {
            return ReassemblyResult.Incomplete
        }

        val flags = packet[2].toInt() and 0xFF
        val isFecParity = (flags and FLAG_FEC_PARITY) != 0
        val frameId = readBe32Unsigned(packet, 4)
        val indexField = readBe16Unsigned(packet, 8)
        val fragCount = readBe16Unsigned(packet, 10)
        val frameSizeLong = readBe32Unsigned(packet, 12)

        if (fragCount <= 0 || frameSizeLong <= 0L || frameSizeLong > MAX_FRAME_SIZE) {
            return ReassemblyResult.Incomplete
        }
        val frameSize = frameSizeLong.toInt()
        val groupCount = (fragCount + FEC_GROUP_SIZE - 1) / FEC_GROUP_SIZE
        val payloadLen = length - UDP_HEADER_SIZE

        if (!isValidDatagramPayload(isFecParity, frameId, indexField, fragCount, groupCount, frameSize, payloadLen)) {
            return ReassemblyResult.Incomplete
        }

        val slot = acquireSlot(frameId, fragCount, groupCount, frameSize, flags and FLAG_KEYFRAME)
            ?: return ReassemblyResult.Incomplete

        lastSendTsUs = readBe32Unsigned(packet, 16).toInt()
        lastPacketAccepted = true

        storePayload(slot, packet, isFecParity, indexField, payloadLen)

        if (slot.receivedCount == slot.fragCount) {
            return completeSlot(slot)
        }

        return if (droppedOlderSlot) ReassemblyResult.FrameDropped else ReassemblyResult.Incomplete
    }

    private fun isValidDatagramPayload(
        isFecParity: Boolean,
        frameId: Long,
        indexField: Int,
        fragCount: Int,
        groupCount: Int,
        frameSize: Int,
        payloadLen: Int,
    ): Boolean {
        if (isFecParity) {
            if (indexField >= groupCount) return false
        } else {
            if (indexField >= fragCount) return false
        }

        // Ignore stale datagrams from already-completed or older evicted frames (modular 32-bit)
        if (lastCompletedFrameId >= 0L && isOlderOrEqual(frameId, lastCompletedFrameId)) {
            return false
        }

        if (isFecParity) {
            if (payloadLen != UDP_MAX_PAYLOAD) return false
        } else {
            val offset = indexField * UDP_MAX_PAYLOAD
            // Un fragmento recortado se daría por bueno con bytes del cuadro anterior en el resto
            if (offset < 0 || payloadLen != minOf(UDP_MAX_PAYLOAD, frameSize - offset)) return false
        }
        return true
    }

    private fun acquireSlot(
        frameId: Long,
        fragCount: Int,
        groupCount: Int,
        frameSize: Int,
        keyFlag: Int,
    ): FrameSlot? {
        droppedOlderSlot = false
        val existing = slots.firstOrNull { it.frameId == frameId }
        if (existing != null) {
            return if (fragCount == existing.fragCount && frameSize == existing.frameSize) existing else null
        }

        val freeSlot = slots.firstOrNull { !it.isActive() }
        if (freeSlot != null) {
            freeSlot.start(frameId, fragCount, groupCount, frameSize, keyFlag)
            return freeSlot
        }

        // Evict the oldest active slot
        val oldest = if (isOlderOrEqual(slots[0].frameId, slots[1].frameId)) slots[0] else slots[1]
        if (isStrictlyOlder(frameId, oldest.frameId)) {
            return null
        }
        if (oldest.receivedCount in 1 until oldest.fragCount) {
            droppedOlderSlot = true
        }
        accountAbandoned(oldest.frameId)
        oldest.start(frameId, fragCount, groupCount, frameSize, keyFlag)
        return oldest
    }

    private fun storePayload(
        slot: FrameSlot,
        packet: ByteArray,
        isFecParity: Boolean,
        indexField: Int,
        payloadLen: Int,
    ) {
        if (isFecParity) {
            if (!slot.receivedParity[indexField]) {
                System.arraycopy(
                    packet,
                    UDP_HEADER_SIZE,
                    slot.parityBuf,
                    indexField * UDP_MAX_PAYLOAD,
                    UDP_MAX_PAYLOAD,
                )
                slot.receivedParity[indexField] = true
                tryRecoverGroup(slot, indexField)
            }
        } else {
            val offset = indexField * UDP_MAX_PAYLOAD
            if (!slot.receivedFrags[indexField]) {
                System.arraycopy(packet, UDP_HEADER_SIZE, slot.buffer, offset, payloadLen)
                slot.receivedFrags[indexField] = true
                slot.receivedCount++
                tryRecoverGroup(slot, indexField / FEC_GROUP_SIZE)
            }
        }
    }

    private fun completeSlot(slot: FrameSlot): ReassemblyResult.Complete {
        val gap = if (lastCompletedFrameId >= 0L) {
            ((slot.frameId.toInt() - lastCompletedFrameId.toInt()) - 1).coerceIn(0, 1000)
        } else {
            0
        }
        val completedId = slot.frameId
        if (lastAccountedFrameId >= 0L) {
            val missed = (completedId.toInt() - lastAccountedFrameId.toInt()) - 1
            if (missed > 0) lostFrames += missed.coerceAtMost(1000)
        }
        if (lastAccountedFrameId < 0L || isStrictlyOlder(lastAccountedFrameId, completedId)) {
            lastAccountedFrameId = completedId
        }
        val completedSize = slot.frameSize
        val isKey = (slot.flags and FLAG_KEYFRAME) != 0
        val outData = slot.buffer
        lastCompletedFrameId = completedId
        slot.reset()

        // Drop any older incomplete slot behind the completed frame
        for (other in slots) {
            if (other.isActive() && isStrictlyOlder(other.frameId, completedId)) {
                other.reset()
            }
        }
        return ReassemblyResult.Complete(outData, completedSize, isKey, hadGap = gap > 0)
    }

    fun hasIncompleteFrame(): Boolean = slots.any { it.isActive() && it.receivedCount > 0 }

    fun resetIncomplete() {
        slots.filter { it.isActive() }
            .sortedWith { a, b -> a.frameId.toInt() - b.frameId.toInt() }
            .forEach { accountAbandoned(it.frameId) }
        for (s in slots) {
            s.reset()
        }
    }

    fun resetAll() {
        lastCompletedFrameId = -1L
        lastAccountedFrameId = -1L
        lastPacketAccepted = false
        for (s in slots) {
            s.reset()
        }
    }

    /** Frames lost since the previous call. */
    fun takeLostFrames(): Int {
        val v = lostFrames
        lostFrames = 0
        return v
    }

    /**
     * Counts a frame given up on (evicted or timed out) as lost, together with any frames between
     * it and the last counted one that never showed up. Without this, a link where no frame ever
     * completes reports zero losses and the host never lowers the bitrate.
     */
    private fun accountAbandoned(frameId: Long) {
        if (lastAccountedFrameId < 0L) {
            lostFrames++
            lastAccountedFrameId = frameId
            return
        }
        val delta = frameId.toInt() - lastAccountedFrameId.toInt()
        if (delta > 0) {
            lostFrames += delta.coerceAtMost(1000)
            lastAccountedFrameId = frameId
        }
    }

    fun takeFecRecoveredCount(): Int {
        val v = fecRecoveredCount
        fecRecoveredCount = 0
        return v
    }

    private fun tryRecoverGroup(slot: FrameSlot, groupIdx: Int) {
        if (groupIdx !in 0 until slot.groupCount || !slot.receivedParity[groupIdx]) return
        val start = groupIdx * FEC_GROUP_SIZE
        val end = minOf(start + FEC_GROUP_SIZE, slot.fragCount)
        var missingIdx = -1
        var missingCount = 0
        for (i in start until end) {
            if (!slot.receivedFrags[i]) {
                missingIdx = i
                missingCount++
                if (missingCount > 1) return
            }
        }
        if (missingCount != 1 || missingIdx < 0) return

        val dstOffset = missingIdx * UDP_MAX_PAYLOAD
        val copyLen = minOf(UDP_MAX_PAYLOAD, slot.frameSize - dstOffset)
        if (copyLen <= 0) return

        val parityOffset = groupIdx * UDP_MAX_PAYLOAD
        System.arraycopy(slot.parityBuf, parityOffset, slot.buffer, dstOffset, copyLen)

        for (i in start until end) {
            if (i == missingIdx) continue
            val srcOffset = i * UDP_MAX_PAYLOAD
            val srcLen = minOf(UDP_MAX_PAYLOAD, slot.frameSize - srcOffset)
            val xorLen = minOf(copyLen, srcLen)
            for (b in 0 until xorLen) {
                slot.buffer[dstOffset + b] =
                    (slot.buffer[dstOffset + b].toInt() xor slot.buffer[srcOffset + b].toInt()).toByte()
            }
        }

        slot.receivedFrags[missingIdx] = true
        slot.receivedCount++
        fecRecoveredCount++
    }

    private fun readBe16Unsigned(buf: ByteArray, offset: Int): Int {
        return ((buf[offset].toInt() and 0xFF) shl 8) or
            (buf[offset + 1].toInt() and 0xFF)
    }

    private fun readBe32Unsigned(buf: ByteArray, offset: Int): Long {
        return ((buf[offset].toLong() and 0xFFL) shl 24) or
            ((buf[offset + 1].toLong() and 0xFFL) shl 16) or
            ((buf[offset + 2].toLong() and 0xFFL) shl 8) or
            (buf[offset + 3].toLong() and 0xFFL)
    }
}
