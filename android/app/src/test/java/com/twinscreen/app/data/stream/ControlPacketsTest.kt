package com.twinscreen.app.data.stream

import org.junit.Assert.assertEquals
import org.junit.Test

/** Los bytes tienen que ser los que lee `host/src/protocol.hpp`: 12 de encabezado y los datos, en big endian. */
class ControlPacketsTest {
    private fun hex(bytes: ByteArray) = bytes.joinToString("") { "%02x".format(it) }

    @Test
    fun touchCarriesActionAndPosition() {
        assertEquals("54574e53" + "03000000" + "00000008" + "0200" + "ffff" + "0001" + "0000", hex(ControlPackets.touch(2, 65535, 1)))
    }

    @Test
    fun positionsOutsideTheScreenStayAtTheEdge() {
        assertEquals(hex(ControlPackets.touch(1, 0, 65535)), hex(ControlPackets.touch(1, -40, 70_000)))
    }

    @Test
    fun keyFrameRequestHasNoPayload() {
        assertEquals("54574e53" + "05000000" + "00000000", hex(ControlPackets.requestKeyFrame()))
    }

    @Test
    fun feedbackReportsDelayLossSpeedAndFrames() {
        assertEquals("54574e53" + "07000000" + "0000000a" + "0050" + "0003" + "00001f40" + "0016", hex(ControlPackets.feedback(80, 3, 8000, 22)))
    }

    @Test
    fun helloCarriesPortDecoderLimitsAndScreenSize() {
        val hello = ControlPackets.clientHello(50_000, 3, DecoderLimits(1920, 1088, 8160), 230 to 144)
        assertEquals("54574e53" + "06000000" + "00000010" + "c350" + "0003" + "0780" + "0440" + "00001fe0" + "00e6" + "0090", hex(hello))
    }
}
