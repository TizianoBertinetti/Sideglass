package com.twinscreen.app.data.security

import com.google.zxing.BarcodeFormat
import com.google.zxing.BinaryBitmap
import com.google.zxing.DecodeHintType
import com.google.zxing.RGBLuminanceSource
import com.google.zxing.common.HybridBinarizer
import com.google.zxing.qrcode.QRCodeReader
import com.twinscreen.app.data.discovery.parseBeacon
import com.twinscreen.app.data.discovery.shouldSweep
import org.junit.Assert.assertArrayEquals
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Assert.assertThrows
import org.junit.Assert.assertTrue
import org.junit.Test
import java.io.ByteArrayInputStream
import java.io.ByteArrayOutputStream
import java.io.File
import java.io.IOException

/** Vectores que calculó el host en C++ (BCrypt): la app tiene que coincidir byte por byte. */
internal val vectors: Map<String, String> by lazy {
    generateSequence(File("").absoluteFile) { it.parentFile }
        .map { File(it, "protocol/vectors.txt") }
        .first { it.isFile }
        .readLines()
        .filter { !it.startsWith("#") && '=' in it }
        .associate { it.substringBefore('=') to it.substringAfter('=') }
}

internal fun vector(name: String): ByteArray =
    vectors.getValue(name).chunked(2).map { it.toInt(16).toByte() }.toByteArray()

class SecureTest {

    private val key = vector("key")
    private val noncePc = vector("nonce_pc")
    private val nonceClient = vector("nonce_client")

    @Test
    fun `derivations match the host`() {
        val hello = vector("host_hello")
        val prefix = "SGL2".toByteArray() + byteArrayOf(0, 2, 0, 0) + nonceClient
        assertEquals(vectors["key_id"], Secure.keyId(key))
        assertArrayEquals(vector("client_mac"), Secure.clientMac(key, hello, prefix))
        assertArrayEquals(vector("host_mac"), Secure.hostMac(key, hello, prefix))
        for ((channel, name) in listOf("tcp-h2c" to "tcp_h2c", "tcp-c2h" to "tcp_c2h", "udp-h2c" to "udp_h2c")) {
            assertArrayEquals(vector(name), Secure.sessionKey(key, channel, noncePc, nonceClient))
        }
    }

    @Test
    fun `tcp records from the host decrypt in order and reject tampering and replays`() {
        val wire = vector("record0") + vector("record1")
        val input = SecureInputStream(ByteArrayInputStream(wire), vector("tcp_h2c"))
        assertEquals("hola tabletsegundo", String(input.readBytes()))

        val altered = wire.copyOf().also { it[10] = (it[10].toInt() xor 1).toByte() }
        assertThrows(IOException::class.java) {
            SecureInputStream(ByteArrayInputStream(altered), vector("tcp_h2c")).read()
        }
        val replayed = vector("record0") + vector("record0")
        assertThrows(IOException::class.java) {
            SecureInputStream(ByteArrayInputStream(replayed), vector("tcp_h2c")).readBytes()
        }
        // El otro sentido usa otra clave: un registro reflejado no abre.
        assertThrows(IOException::class.java) {
            SecureInputStream(ByteArrayInputStream(wire), vector("tcp_c2h")).read()
        }
    }

    @Test
    fun `records written by the app open with the matching key`() {
        val sink = ByteArrayOutputStream()
        val out = SecureOutputStream(sink, vector("tcp_c2h"))
        out.write("toque".toByteArray())
        out.flush()
        out.write("otro".toByteArray())
        out.flush()
        assertFalse(String(sink.toByteArray()).contains("toque"))
        val input = SecureInputStream(ByteArrayInputStream(sink.toByteArray()), vector("tcp_c2h"))
        assertEquals("toqueotro", String(input.readBytes()))
    }

    @Test
    fun `udp datagrams reject forgeries and repeats but accept reordering`() {
        val d0 = vector("datagram0")
        val d1 = vector("datagram1")
        val out = ByteArray(64)
        val opener = UdpOpener(vector("udp_h2c"))
        val forged = d1.copyOf().also { it[it.size - 1] = (it[it.size - 1].toInt() xor 1).toByte() }
        assertEquals(-1, opener.open(forged, forged.size, out))
        assertEquals(6, opener.open(d1, d1.size, out)) // el falso no lo marcó como visto
        assertEquals("cuadro", String(out, 0, 6))
        assertEquals(6, opener.open(d0, d0.size, out)) // llegó tarde, es válido
        assertEquals(-1, opener.open(d0, d0.size, out))
        assertEquals(-1, opener.open(d1, d1.size, out))
        assertEquals(-1, opener.open(d0, 10, out))
        assertEquals(-1, UdpOpener(vector("tcp_h2c")).open(d0, d0.size, out))
    }

    @Test
    fun `replay window forgets only what is too old`() {
        val window = ReplayWindow(8)
        for (c in listOf(0L, 2L, 1L)) {
            assertTrue(window.isNew(c))
            window.mark(c)
            assertFalse(window.isNew(c))
        }
        window.mark(100)
        assertFalse(window.isNew(92))
        assertTrue(window.isNew(93))
        window.mark(93)
        assertFalse(window.isNew(93))
        assertFalse(window.isNew(-1))
    }

    @Test
    fun `manual code and pairing link give back the key`() {
        val code = vectors.getValue("pairing_code")
        assertArrayEquals(key, Secure.parsePairingCode(code))
        assertArrayEquals(key, Secure.parsePairingCode(code.lowercase().replace("-", " ").replace('0', 'o')))
        val wrong = (if (code[0] == '0') "1" else "0") + code.substring(1)
        assertNull(Secure.parsePairingCode(wrong))
        assertNull(Secure.parsePairingCode("ABCD"))
        assertNull(Secure.parsePairingCode(code + "0000"))

        val uri = vectors.getValue("pairing_uri")
        val parsed = Secure.parsePairingUri(uri)
        assertArrayEquals(key, parsed?.first)
        assertEquals("PC-de-prueba", parsed?.second)
        assertNull(Secure.parsePairingUri(uri.replace("v=2", "v=1")))
        assertNull(Secure.parsePairingUri("https://pair?v=2&k=AAAA"))
        assertNull(Secure.parsePairingUri("sideglass://pair?v=2&k=corta"))
    }

    @Test
    fun `the QR drawn by the host reads back as the pairing link`() {
        val rows = vectors.getValue("qr").split('/')
        val scale = 4
        val side = (rows.size + 8) * scale
        val pixels = IntArray(side * side) { 0xFFFFFF }
        rows.forEachIndexed { y, row ->
            row.forEachIndexed { x, module ->
                if (module == '1') {
                    for (dy in 0 until scale) for (dx in 0 until scale) {
                        pixels[((y + 4) * scale + dy) * side + (x + 4) * scale + dx] = 0
                    }
                }
            }
        }
        val bitmap = BinaryBitmap(HybridBinarizer(RGBLuminanceSource(side, side, pixels)))
        val result = QRCodeReader().decode(bitmap, mapOf(DecodeHintType.PURE_BARCODE to true))
        assertEquals(BarcodeFormat.QR_CODE, result.barcodeFormat)
        assertEquals(vectors["pairing_uri"], result.text)
    }

    @Test
    fun `beacons carry the key id and old PCs are marked`() {
        val host = parseBeacon("SIDEGLASS|2|PC|55101|1728|1080|60|${vectors["key_id"]}", "192.168.0.2")
        assertNotNull(host)
        assertEquals(vectors["key_id"], host!!.keyId)
        assertTrue(host.compatible)
        assertFalse(parseBeacon("TWINSCREEN|PC|55101|1728|1080|60", "192.168.0.2")!!.compatible)
        assertNull(parseBeacon("otra cosa", "192.168.0.2"))
    }

    @Test
    fun `the subnet sweep waits and backs off`() {
        assertFalse(shouldSweep(sinceStartMs = 0, sinceLastSweepMs = 100_000, foundAny = false))
        assertTrue(shouldSweep(sinceStartMs = 8_000, sinceLastSweepMs = 100_000, foundAny = false))
        assertFalse(shouldSweep(sinceStartMs = 12_000, sinceLastSweepMs = 4_000, foundAny = false))
        assertFalse(shouldSweep(sinceStartMs = 60_000, sinceLastSweepMs = 100_000, foundAny = true))
    }
}
