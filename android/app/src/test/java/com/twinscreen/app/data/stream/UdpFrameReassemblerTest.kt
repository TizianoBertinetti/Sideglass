package com.twinscreen.app.data.stream

import com.twinscreen.app.data.security.vector
import com.twinscreen.app.data.security.vectors
import org.junit.Assert.assertArrayEquals
import org.junit.Assert.assertEquals
import org.junit.Assert.assertTrue
import org.junit.Test
import kotlin.random.Random

class UdpFrameReassemblerTest {

    private fun makeDatagram(
        frameId: Int,
        fragIdx: Int,
        fragCount: Int,
        frameSize: Int,
        payload: ByteArray,
        flags: Int = 0,
    ): ByteArray {
        val out = ByteArray(UdpFrameReassembler.UDP_HEADER_SIZE + payload.size)
        out[0] = UdpFrameReassembler.UDP_MAGIC_0
        out[1] = UdpFrameReassembler.UDP_MAGIC_1
        out[2] = flags.toByte()
        out[3] = 0
        out[4] = ((frameId ushr 24) and 0xFF).toByte()
        out[5] = ((frameId ushr 16) and 0xFF).toByte()
        out[6] = ((frameId ushr 8) and 0xFF).toByte()
        out[7] = (frameId and 0xFF).toByte()
        out[8] = ((fragIdx ushr 8) and 0xFF).toByte()
        out[9] = (fragIdx and 0xFF).toByte()
        out[10] = ((fragCount ushr 8) and 0xFF).toByte()
        out[11] = (fragCount and 0xFF).toByte()
        out[12] = ((frameSize ushr 24) and 0xFF).toByte()
        out[13] = ((frameSize ushr 16) and 0xFF).toByte()
        out[14] = ((frameSize ushr 8) and 0xFF).toByte()
        out[15] = (frameSize and 0xFF).toByte()
        System.arraycopy(payload, 0, out, UdpFrameReassembler.UDP_HEADER_SIZE, payload.size)
        return out
    }

    @Test
    fun `single fragment frame completes immediately`() {
        val reassembler = UdpFrameReassembler()
        val payload = byteArrayOf(0, 0, 0, 1, 0x65, 0x11, 0x22)
        val dgram = makeDatagram(
            frameId = 1,
            fragIdx = 0,
            fragCount = 1,
            frameSize = payload.size,
            payload = payload,
            flags = UdpFrameReassembler.FLAG_KEYFRAME,
        )

        val res = reassembler.onDatagram(dgram, dgram.size)
        assertTrue(res is UdpFrameReassembler.ReassemblyResult.Complete)
        val complete = res as UdpFrameReassembler.ReassemblyResult.Complete
        assertTrue(complete.isKeyFrame)
        assertEquals(payload.size, complete.size)
        assertArrayEquals(payload, complete.data.copyOf(complete.size))
    }

    @Test
    fun `multi fragment frame reassembles out of order`() {
        val reassembler = UdpFrameReassembler()
        val totalSize = UdpFrameReassembler.UDP_MAX_PAYLOAD * 2 + 120
        val expected = ByteArray(totalSize) { (it % 251).toByte() }

        val p0 = expected.copyOfRange(0, UdpFrameReassembler.UDP_MAX_PAYLOAD)
        val p1 = expected.copyOfRange(UdpFrameReassembler.UDP_MAX_PAYLOAD, UdpFrameReassembler.UDP_MAX_PAYLOAD * 2)
        val p2 = expected.copyOfRange(UdpFrameReassembler.UDP_MAX_PAYLOAD * 2, totalSize)

        val d2 = makeDatagram(10, 2, 3, totalSize, p2)
        val d0 = makeDatagram(10, 0, 3, totalSize, p0)
        val d1 = makeDatagram(10, 1, 3, totalSize, p1)

        assertTrue(reassembler.onDatagram(d2, d2.size) is UdpFrameReassembler.ReassemblyResult.Incomplete)
        assertTrue(reassembler.onDatagram(d0, d0.size) is UdpFrameReassembler.ReassemblyResult.Incomplete)

        val res = reassembler.onDatagram(d1, d1.size)
        assertTrue(res is UdpFrameReassembler.ReassemblyResult.Complete)
        val complete = res as UdpFrameReassembler.ReassemblyResult.Complete
        assertEquals(totalSize, complete.size)
        assertArrayEquals(expected, complete.data.copyOf(complete.size))
    }

    @Test
    fun `interleaved packets between consecutive frames complete without dropping`() {
        val reassembler = UdpFrameReassembler()
        val p0 = ByteArray(UdpFrameReassembler.UDP_MAX_PAYLOAD) { 1 }
        val p1 = ByteArray(10) { 2 }
        val d5a = makeDatagram(5, 0, 2, UdpFrameReassembler.UDP_MAX_PAYLOAD + 10, p0)
        val d6a = makeDatagram(6, 0, 2, UdpFrameReassembler.UDP_MAX_PAYLOAD + 20, p0)
        val d5b = makeDatagram(5, 1, 2, UdpFrameReassembler.UDP_MAX_PAYLOAD + 10, p1)

        assertTrue(reassembler.onDatagram(d5a, d5a.size) is UdpFrameReassembler.ReassemblyResult.Incomplete)
        assertTrue(reassembler.onDatagram(d6a, d6a.size) is UdpFrameReassembler.ReassemblyResult.Incomplete)

        val res = reassembler.onDatagram(d5b, d5b.size)
        assertTrue(res is UdpFrameReassembler.ReassemblyResult.Complete)
    }

    @Test
    fun `third frame evicts oldest incomplete frame and emits FrameDropped`() {
        val reassembler = UdpFrameReassembler()
        val p0 = ByteArray(UdpFrameReassembler.UDP_MAX_PAYLOAD) { 1 }
        val d5 = makeDatagram(5, 0, 2, UdpFrameReassembler.UDP_MAX_PAYLOAD + 10, p0)
        val d6 = makeDatagram(6, 0, 2, UdpFrameReassembler.UDP_MAX_PAYLOAD + 20, p0)
        val d7 = makeDatagram(7, 0, 2, UdpFrameReassembler.UDP_MAX_PAYLOAD + 30, p0)

        assertTrue(reassembler.onDatagram(d5, d5.size) is UdpFrameReassembler.ReassemblyResult.Incomplete)
        assertTrue(reassembler.onDatagram(d6, d6.size) is UdpFrameReassembler.ReassemblyResult.Incomplete)

        val res = reassembler.onDatagram(d7, d7.size)
        assertTrue(res is UdpFrameReassembler.ReassemblyResult.FrameDropped)
    }

    @Test
    fun `each invalid field is enough to reject a datagram`() {
        // Un datagrama válido con un solo campo roto por caso: ningún otro control lo puede tapar.
        val payload = ByteArray(UdpFrameReassembler.UDP_MAX_PAYLOAD) { 1 }
        val good = makeDatagram(1, 5, 8, 100_000, payload)
        val cases = mapOf(
            "magic" to good.copyOf().also { it[0] = 0 },
            "index" to makeDatagram(1, 8, 8, 100_000, payload),
            "size" to makeDatagram(1, 5, 8, UdpFrameReassembler.MAX_FRAME_SIZE + 1, payload),
            "offset" to makeDatagram(1, 5, 8, 5 * UdpFrameReassembler.UDP_MAX_PAYLOAD + 2, payload),
            "parity group" to makeDatagram(
                1, 2, 8, 100_000, ByteArray(UdpFrameReassembler.UDP_MAX_PAYLOAD), UdpFrameReassembler.FLAG_FEC_PARITY,
            ),
            "length" to good.copyOf(UdpFrameReassembler.UDP_HEADER_SIZE),
        )
        for ((name, datagram) in cases) {
            val reassembler = UdpFrameReassembler()
            reassembler.onDatagram(datagram, datagram.size)
            assertTrue(name, !reassembler.lastPacketAccepted && !reassembler.hasIncompleteFrame())
        }
        val reassembler = UdpFrameReassembler()
        reassembler.onDatagram(good, good.size)
        assertTrue(reassembler.lastPacketAccepted && reassembler.hasIncompleteFrame())
    }

    @Test
    fun `datagrams made by the PC are understood, also with one lost`() {
        assertEquals(UdpFrameReassembler.UDP_MAX_PAYLOAD.toString(), vectors["udp_max_payload"])
        assertEquals(UdpFrameReassembler.FEC_GROUP_SIZE.toString(), vectors["udp_fec_group"])
        val sent = List(3) { vector("udp_frame$it") }
        val expected = ByteArray(UdpFrameReassembler.UDP_MAX_PAYLOAD + 40) { (it * 7 + 13).toByte() }
        for (lost in 0..2) {
            val reassembler = UdpFrameReassembler()
            val results = sent.filterIndexed { i, _ -> i != lost }.map { reassembler.onDatagram(it, it.size) }
            val complete = results.last() as UdpFrameReassembler.ReassemblyResult.Complete
            assertArrayEquals(expected, complete.data.copyOf(complete.size))
            assertTrue(complete.isKeyFrame)
            assertEquals(0x01020304, reassembler.lastSendTsUs)
        }
    }

    @Test
    fun `incomplete frame state can be detected and reset on timeout`() {
        val reassembler = UdpFrameReassembler()
        val p0 = ByteArray(UdpFrameReassembler.UDP_MAX_PAYLOAD) { 7 }
        val d0 = makeDatagram(42, 0, 2, UdpFrameReassembler.UDP_MAX_PAYLOAD + 16, p0)

        assertTrue(reassembler.onDatagram(d0, d0.size) is UdpFrameReassembler.ReassemblyResult.Incomplete)
        assertTrue(reassembler.hasIncompleteFrame())

        reassembler.resetIncomplete()
        assertTrue(!reassembler.hasIncompleteFrame())
    }

    @Test
    fun `xor fec recovers one lost packet per group across multi-group frame`() {
        val reassembler = UdpFrameReassembler()
        val maxP = UdpFrameReassembler.UDP_MAX_PAYLOAD
        val fragCount = 14 // 3 groups: [0..5], [6..11], [12..13]
        val totalSize = (fragCount - 1) * maxP + 321
        val expected = ByteArray(totalSize) { ((it * 7 + 13) % 251).toByte() }

        // Drop 1 fragment in each group: 2, 9, 13
        val dropped = setOf(2, 9, 13)

        for (groupIdx in 0 until 3) {
            val start = groupIdx * UdpFrameReassembler.FEC_GROUP_SIZE
            val end = minOf(start + UdpFrameReassembler.FEC_GROUP_SIZE, fragCount)
            val parity = ByteArray(maxP)

            for (i in start until end) {
                val offset = i * maxP
                val len = minOf(maxP, totalSize - offset)
                val chunk = expected.copyOfRange(offset, offset + len)
                for (b in 0 until len) {
                    parity[b] = (parity[b].toInt() xor chunk[b].toInt()).toByte()
                }
                if (i !in dropped) {
                    val dgram = makeDatagram(77, i, fragCount, totalSize, chunk, UdpFrameReassembler.FLAG_KEYFRAME)
                    val res = reassembler.onDatagram(dgram, dgram.size)
                    assertTrue(res is UdpFrameReassembler.ReassemblyResult.Incomplete)
                }
            }

            val pgram = makeDatagram(
                frameId = 77,
                fragIdx = groupIdx,
                fragCount = fragCount,
                frameSize = totalSize,
                payload = parity,
                flags = UdpFrameReassembler.FLAG_KEYFRAME or UdpFrameReassembler.FLAG_FEC_PARITY,
            )
            val res = reassembler.onDatagram(pgram, pgram.size)
            if (groupIdx < 2) {
                assertTrue(res is UdpFrameReassembler.ReassemblyResult.Incomplete)
            } else {
                assertTrue(res is UdpFrameReassembler.ReassemblyResult.Complete)
                val complete = res as UdpFrameReassembler.ReassemblyResult.Complete
                assertTrue(complete.isKeyFrame)
                assertEquals(totalSize, complete.size)
                assertArrayEquals(expected, complete.data.copyOf(complete.size))
                assertEquals(3, reassembler.takeFecRecoveredCount())
            }
        }
    }

    @Test
    fun `gaps in completed frame ids are counted as lost frames and flagged`() {
        val reassembler = UdpFrameReassembler()
        val payload = byteArrayOf(0, 0, 0, 1, 0x65)
        for (id in listOf(1, 2)) {
            val d = makeDatagram(frameId = id, fragIdx = 0, fragCount = 1, frameSize = payload.size, payload = payload)
            val res = reassembler.onDatagram(d, d.size) as UdpFrameReassembler.ReassemblyResult.Complete
            assertTrue(!res.hadGap)
        }
        val d5 = makeDatagram(frameId = 5, fragIdx = 0, fragCount = 1, frameSize = payload.size, payload = payload)
        val res5 = reassembler.onDatagram(d5, d5.size) as UdpFrameReassembler.ReassemblyResult.Complete
        assertTrue(res5.hadGap)
        assertEquals(2, reassembler.takeLostFrames())
        assertEquals(0, reassembler.takeLostFrames())

        reassembler.resetAll()
        val d1 = makeDatagram(frameId = 1, fragIdx = 0, fragCount = 1, frameSize = payload.size, payload = payload)
        assertTrue(reassembler.onDatagram(d1, d1.size) is UdpFrameReassembler.ReassemblyResult.Complete)
    }

    @Test
    fun `timeout reset followed by next frame does not double count loss`() {
        val reassembler = UdpFrameReassembler()
        val p = byteArrayOf(0, 0, 0, 1, 0x65)
        val f1 = makeDatagram(1, 0, 1, p.size, p)
        assertTrue(reassembler.onDatagram(f1, f1.size) is UdpFrameReassembler.ReassemblyResult.Complete)

        val f2Part = makeDatagram(2, 0, 2, UdpFrameReassembler.UDP_MAX_PAYLOAD + 4, ByteArray(UdpFrameReassembler.UDP_MAX_PAYLOAD))
        assertTrue(reassembler.onDatagram(f2Part, f2Part.size) is UdpFrameReassembler.ReassemblyResult.Incomplete)
        reassembler.resetIncomplete()

        val f3 = makeDatagram(3, 0, 1, p.size, p)
        assertTrue(reassembler.onDatagram(f3, f3.size) is UdpFrameReassembler.ReassemblyResult.Complete)
        assertEquals(1, reassembler.takeLostFrames())
    }

    @Test
    fun `invalid payload length does not evict active slot or mark packet accepted`() {
        val reassembler = UdpFrameReassembler()
        val p0 = ByteArray(UdpFrameReassembler.UDP_MAX_PAYLOAD) { 1 }
        val p1 = ByteArray(10) { 2 }
        val d5a = makeDatagram(5, 0, 2, UdpFrameReassembler.UDP_MAX_PAYLOAD + 10, p0)
        val d6a = makeDatagram(6, 0, 2, UdpFrameReassembler.UDP_MAX_PAYLOAD + 20, p0)
        assertTrue(reassembler.onDatagram(d5a, d5a.size) is UdpFrameReassembler.ReassemblyResult.Incomplete)
        assertTrue(reassembler.onDatagram(d6a, d6a.size) is UdpFrameReassembler.ReassemblyResult.Incomplete)

        // Corrupt FEC parity with wrong length should not evict slot 5
        val badFec = makeDatagram(7, 0, 2, UdpFrameReassembler.UDP_MAX_PAYLOAD + 10, ByteArray(12), UdpFrameReassembler.FLAG_FEC_PARITY)
        assertTrue(reassembler.onDatagram(badFec, badFec.size) is UdpFrameReassembler.ReassemblyResult.Incomplete)
        assertTrue(!reassembler.lastPacketAccepted)

        val d5b = makeDatagram(5, 1, 2, UdpFrameReassembler.UDP_MAX_PAYLOAD + 10, p1)
        assertTrue(reassembler.onDatagram(d5b, d5b.size) is UdpFrameReassembler.ReassemblyResult.Complete)
    }

    @Test
    fun `32-bit frameId wraparound continues accepting new frames`() {
        val reassembler = UdpFrameReassembler()
        val p = byteArrayOf(0, 0, 0, 1, 0x65)
        val maxId = makeDatagram(-1, 0, 1, p.size, p) // 0xFFFFFFFF
        assertTrue(reassembler.onDatagram(maxId, maxId.size) is UdpFrameReassembler.ReassemblyResult.Complete)

        val zeroId = makeDatagram(0, 0, 1, p.size, p)
        val res0 = reassembler.onDatagram(zeroId, zeroId.size) as UdpFrameReassembler.ReassemblyResult.Complete
        assertTrue(!res0.hadGap)
        assertEquals(0, reassembler.takeLostFrames())
    }
    @Test
    fun `frames that never complete are still reported as lost`() {
        // Lossy Wi-Fi: every frame misses its 2nd fragment and none completes. The host's rate
        // controller only learns about losses through takeLostFrames(), so this must not stay 0.
        val reassembler = UdpFrameReassembler()
        val size = UdpFrameReassembler.UDP_MAX_PAYLOAD + 4
        for (id in 1..10) {
            val part = makeDatagram(id, 0, 2, size, ByteArray(UdpFrameReassembler.UDP_MAX_PAYLOAD))
            reassembler.onDatagram(part, part.size)
        }
        reassembler.resetIncomplete() // receive timeout
        assertEquals(10, reassembler.takeLostFrames())

        // A later complete frame must not count the same frames again.
        val p = byteArrayOf(0, 0, 0, 1, 0x65)
        val f11 = makeDatagram(11, 0, 1, p.size, p)
        assertTrue(reassembler.onDatagram(f11, f11.size) is UdpFrameReassembler.ReassemblyResult.Complete)
        assertEquals(0, reassembler.takeLostFrames())
    }

    @Test
    fun `any frame survives shuffling, duplicates and one loss per group`() {
        val max = UdpFrameReassembler.UDP_MAX_PAYLOAD
        val group = UdpFrameReassembler.FEC_GROUP_SIZE
        val random = Random(20261225)
        val reassembler = UdpFrameReassembler()
        repeat(400) { round ->
            // Bordes de fragmento incluidos: ahí el último pedazo es completo o de un solo byte
            val size = (random.nextInt(0, 3 * group) * max + listOf(1, max - 1, max, random.nextInt(1, max)).random(random))
            val frame = random.nextBytes(size)
            val pieces = (size + max - 1) / max
            fun piece(i: Int) = frame.copyOfRange(i * max, minOf(size, (i + 1) * max))
            val sent = ArrayList<ByteArray>()
            for (first in 0 until pieces step group) {
                val members = (first until minOf(first + group, pieces)).toList()
                val parity = ByteArray(max)
                members.forEach { i -> piece(i).forEachIndexed { at, b -> parity[at] = (parity[at].toInt() xor b.toInt()).toByte() } }
                val lost = if (random.nextBoolean()) members.random(random) else -1
                members.filter { it != lost }.forEach { sent += makeDatagram(round + 1, it, pieces, size, piece(it)) }
                sent += makeDatagram(round + 1, first / group, pieces, size, parity, UdpFrameReassembler.FLAG_FEC_PARITY)
            }
            sent += sent.random(random)
            val complete = sent.shuffled(random).map { reassembler.onDatagram(it, it.size) }
                .filterIsInstance<UdpFrameReassembler.ReassemblyResult.Complete>()
            assertEquals("tamaño $size", 1, complete.size)
            assertArrayEquals("tamaño $size", frame, complete.single().data.copyOf(complete.single().size))
        }
    }

    @Test
    fun `a cut fragment is refused instead of leaving old bytes in the frame`() {
        val max = UdpFrameReassembler.UDP_MAX_PAYLOAD
        val reassembler = UdpFrameReassembler()
        for ((index, length) in listOf(0 to max - 1, 1 to 49, 1 to 51)) {
            val cut = makeDatagram(1, index, 2, max + 50, ByteArray(length))
            assertEquals(UdpFrameReassembler.ReassemblyResult.Incomplete, reassembler.onDatagram(cut, cut.size))
            assertTrue(!reassembler.lastPacketAccepted)
        }
    }
}
