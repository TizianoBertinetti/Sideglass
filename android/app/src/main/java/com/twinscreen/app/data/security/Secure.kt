package com.twinscreen.app.data.security

import java.io.DataInputStream
import java.io.EOFException
import java.io.IOException
import java.io.InputStream
import java.io.OutputStream
import java.net.Socket
import java.net.SocketTimeoutException
import java.net.URI
import java.net.URLDecoder
import java.security.GeneralSecurityException
import java.security.MessageDigest
import java.security.SecureRandom
import java.util.Base64
import javax.crypto.Cipher
import javax.crypto.Mac
import javax.crypto.spec.GCMParameterSpec
import javax.crypto.spec.SecretKeySpec

/** Errores que no se arreglan reintentando: hay que emparejar o actualizar. */
open class PairingException(message: String) : IOException(message)

class NotPairedException :
    PairingException("Esta tablet no está emparejada con esa PC: escaneá el QR que muestra SideGlass en la PC")

class VersionMismatchException(message: String) : PairingException(message)

/**
 * Lado app del protocolo SGL2 (ver host/src/secure.hpp: se cambian juntos, con protocol/vectors.txt).
 * Sin dependencias de Android, así se prueba en la JVM.
 */
object Secure {
    const val PROTOCOL_VERSION = 2
    const val KEY_SIZE = 32
    const val NONCE_SIZE = 16
    const val TAG_SIZE = 16
    const val HOST_HELLO_SIZE = 32
    const val UDP_COUNTER_SIZE = 8
    private const val CODE_CHECKSUM = 3
    private const val CROCKFORD = "0123456789ABCDEFGHJKMNPQRSTVWXYZ"
    private val MAGIC = "SGL2".toByteArray()
    private val OLD_MAGIC = "TWNS".toByteArray()
    private val random = SecureRandom()

    private fun hmac(key: ByteArray, vararg parts: ByteArray): ByteArray {
        val mac = Mac.getInstance("HmacSHA256")
        mac.init(SecretKeySpec(key, "HmacSHA256"))
        parts.forEach { mac.update(it) }
        return mac.doFinal()
    }

    private fun sha256(vararg parts: ByteArray): ByteArray {
        val digest = MessageDigest.getInstance("SHA-256")
        parts.forEach { digest.update(it) }
        return digest.digest()
    }

    fun hex(data: ByteArray): String = data.joinToString("") { "%02x".format(it) }

    /** Identificador público de la clave (el que anuncia la PC). */
    fun keyId(key: ByteArray): String = hex(sha256("sideglass2|id|".toByteArray(), key).copyOf(8))

    fun clientMac(key: ByteArray, hello: ByteArray, replyPrefix: ByteArray): ByteArray =
        hmac(key, "sideglass2|client|".toByteArray(), hello, replyPrefix)

    fun hostMac(key: ByteArray, hello: ByteArray, replyPrefix: ByteArray): ByteArray =
        hmac(key, "sideglass2|host|".toByteArray(), hello, replyPrefix)

    fun sessionKey(key: ByteArray, channel: String, noncePc: ByteArray, nonceClient: ByteArray): ByteArray =
        hmac(key, "sideglass2|enc|$channel|".toByteArray(), noncePc, nonceClient)

    /** Acepta minúsculas, espacios o guiones y O/I/L por 0/1. null si el control no coincide. */
    fun parsePairingCode(text: String): ByteArray? {
        val data = ByteArray(KEY_SIZE + CODE_CHECKSUM)
        var size = 0
        var acc = 0
        var bits = 0
        for (raw in text) {
            if (raw == '-' || raw.isWhitespace()) continue
            val c = when (val u = raw.uppercaseChar()) {
                'O' -> '0'
                'I', 'L' -> '1'
                else -> u
            }
            val value = CROCKFORD.indexOf(c)
            if (value < 0) return null
            acc = ((acc shl 5) or value) and 0xFFFF
            bits += 5
            if (bits >= 8) {
                bits -= 8
                if (size == data.size) return null
                data[size++] = (acc shr bits).toByte()
            }
        }
        if (size != data.size) return null
        val key = data.copyOf(KEY_SIZE)
        val check = sha256(key).copyOf(CODE_CHECKSUM)
        return if (check.contentEquals(data.copyOfRange(KEY_SIZE, data.size))) key else null
    }

    /** Lo que llega por el QR o por USB: `sideglass://pair?v=2&k=<base64url>&n=<PC>`. */
    fun parsePairingUri(text: String): Pair<ByteArray, String>? {
        val uri = runCatching { URI(text.trim()) }.getOrNull() ?: return null
        if (uri.scheme != "sideglass" || uri.authority != "pair") return null
        val query = runCatching {
            uri.rawQuery?.split('&')?.associate {
                it.substringBefore('=') to URLDecoder.decode(it.substringAfter('=', ""), "UTF-8")
            }
        }.getOrNull() ?: return null
        if (query["v"] != PROTOCOL_VERSION.toString()) return null
        val key = runCatching { Base64.getUrlDecoder().decode(query["k"].orEmpty()) }.getOrNull() ?: return null
        if (key.size != KEY_SIZE) return null
        return key to query["n"].orEmpty()
    }

    class Session(
        val input: InputStream,
        val output: OutputStream,
        val udpKey: ByteArray,
    )

    /**
     * Va justo después de conectar, antes de cualquier otro byte: desde ahí se lee y se escribe solo
     * por [Session.input] y [Session.output].
     */
    fun clientHandshake(
        socket: Socket,
        keyFor: (keyId: String) -> ByteArray?,
        timeoutMs: Int = 8_000,
    ): Session {
        val previousTimeout = socket.soTimeout
        socket.soTimeout = timeoutMs
        try {
            val raw = DataInputStream(socket.getInputStream())
            val hello = ByteArray(HOST_HELLO_SIZE)
            try {
                raw.readFully(hello, 0, 4)
                if (hello.copyOf(4).contentEquals(OLD_MAGIC)) throw oldPc()
                raw.readFully(hello, 4, HOST_HELLO_SIZE - 4)
            } catch (e: SocketTimeoutException) {
                throw oldPc()
            }
            if (!hello.copyOf(4).contentEquals(MAGIC)) throw IOException("Esa PC no está corriendo SideGlass")
            val version = ((hello[4].toInt() and 0xFF) shl 8) or (hello[5].toInt() and 0xFF)
            if (version != PROTOCOL_VERSION) {
                throw VersionMismatchException(
                    "La PC usa el protocolo $version y esta app el $PROTOCOL_VERSION: instalá la misma versión de SideGlass en las dos",
                )
            }
            val key = keyFor(hex(hello.copyOfRange(8, 16)))

            val nonceClient = ByteArray(NONCE_SIZE).also { random.nextBytes(it) }
            val prefix = MAGIC + byteArrayOf(0, PROTOCOL_VERSION.toByte(), 0, 0) + nonceClient
            val out = socket.getOutputStream()
            if (key == null) {
                // Sin la clave se responde con el HMAC en cero: la PC lo rechaza y lo avisa en pantalla.
                runCatching {
                    out.write(prefix + ByteArray(32))
                    out.flush()
                }
                throw NotPairedException()
            }
            out.write(prefix + clientMac(key, hello, prefix))
            out.flush()

            val proof = ByteArray(32)
            try {
                raw.readFully(proof)
            } catch (e: EOFException) {
                throw PairingException("La PC rechazó esta tablet: volvé a emparejarla")
            }
            // Una PC sin la clave no puede probarlo: no se le manda nada más.
            if (!MessageDigest.isEqual(proof, hostMac(key, hello, prefix))) {
                throw PairingException("Esa PC no tiene la clave de este emparejamiento")
            }
            val noncePc = hello.copyOfRange(16, HOST_HELLO_SIZE)
            return Session(
                input = SecureInputStream(
                    socket.getInputStream().buffered(256 * 1024),
                    sessionKey(key, "tcp-h2c", noncePc, nonceClient),
                ),
                output = SecureOutputStream(out, sessionKey(key, "tcp-c2h", noncePc, nonceClient)),
                udpKey = sessionKey(key, "udp-h2c", noncePc, nonceClient),
            )
        } finally {
            runCatching { socket.soTimeout = previousTimeout }
        }
    }

    private fun oldPc() = VersionMismatchException(
        "La PC no pidió emparejamiento: actualizá SideGlass en la PC",
    )
}

private fun gcmNonce(nonce: ByteArray, counter: Long) {
    for (i in 0 until 8) nonce[4 + i] = (counter ushr (56 - 8 * i)).toByte()
}

/**
 * Registros TCP: largo (4 bytes) + AES-256-GCM, con un contador como nonce. Un registro alterado,
 * repetido o fuera de orden tira IOException.
 */
class SecureInputStream(
    source: InputStream,
    key: ByteArray,
    private val maxRecord: Int = 8 * 1024 * 1024 + 64,
) : InputStream() {
    private val raw = DataInputStream(source)
    private val spec = SecretKeySpec(key, "AES")
    private val cipher = Cipher.getInstance("AES/GCM/NoPadding")
    private val nonce = ByteArray(12)
    private var counter = 0L
    private var sealed = ByteArray(64 * 1024)
    private var plain = ByteArray(64 * 1024)
    private var size = 0
    private var pos = 0

    /** False si la PC cerró justo entre registros. */
    private fun fill(): Boolean {
        while (pos >= size) {
            val first = raw.read()
            if (first < 0) return false
            var length = first
            repeat(3) { length = (length shl 8) or raw.readUnsignedByte() }
            if (length < Secure.TAG_SIZE || length > maxRecord) throw IOException("Registro cifrado inválido")
            if (length > sealed.size) {
                sealed = ByteArray(length)
                plain = ByteArray(length)
            }
            raw.readFully(sealed, 0, length)
            gcmNonce(nonce, counter)
            try {
                cipher.init(Cipher.DECRYPT_MODE, spec, GCMParameterSpec(128, nonce))
                size = cipher.doFinal(sealed, 0, length, plain, 0)
            } catch (e: GeneralSecurityException) {
                throw IOException("Registro cifrado alterado")
            }
            counter++
            pos = 0
        }
        return true
    }

    override fun read(): Int = if (!fill()) -1 else plain[pos++].toInt() and 0xFF

    override fun read(b: ByteArray, off: Int, len: Int): Int {
        if (len == 0) return 0
        if (!fill()) return -1
        val n = minOf(len, size - pos)
        System.arraycopy(plain, pos, b, off, n)
        pos += n
        return n
    }

    override fun close() = raw.close()
}

/** Junta lo escrito y lo manda como un registro en cada `flush()`. */
class SecureOutputStream(private val sink: OutputStream, key: ByteArray) : OutputStream() {
    private val spec = SecretKeySpec(key, "AES")
    private val cipher = Cipher.getInstance("AES/GCM/NoPadding")
    private val nonce = ByteArray(12)
    private var counter = 0L
    private val buffer = java.io.ByteArrayOutputStream()

    @Synchronized
    override fun write(b: Int) = buffer.write(b)

    @Synchronized
    override fun write(b: ByteArray, off: Int, len: Int) = buffer.write(b, off, len)

    @Synchronized
    override fun flush() {
        if (buffer.size() > 0) {
            val data = buffer.toByteArray()
            buffer.reset()
            gcmNonce(nonce, counter++)
            cipher.init(Cipher.ENCRYPT_MODE, spec, GCMParameterSpec(128, nonce))
            val sealed = cipher.doFinal(data)
            val n = sealed.size
            sink.write(byteArrayOf((n ushr 24).toByte(), (n ushr 16).toByte(), (n ushr 8).toByte(), n.toByte()) + sealed)
        }
        sink.flush()
    }

    override fun close() = sink.close()
}

/** Ventana deslizante anti-replay para los datagramas, que pueden llegar desordenados. */
class ReplayWindow(private val size: Int = 1024) {
    private val seen = BooleanArray(size)
    private var top = -1L

    fun isNew(counter: Long): Boolean = when {
        counter < 0 -> false
        counter > top -> true
        top - counter >= size -> false
        else -> !seen[(counter % size).toInt()]
    }

    /** Llamar solo después de verificar la etiqueta: un paquete falso no puede mover la ventana. */
    fun mark(counter: Long) {
        if (counter > top) {
            val from = maxOf(top + 1, counter - size + 1)
            for (c in from..counter) seen[(c % size).toInt()] = false
            top = counter
        }
        seen[(counter % size).toInt()] = true
    }
}

/** Datagramas de video: contador (8 bytes) + AES-256-GCM. */
class UdpOpener(key: ByteArray) {
    private val spec = SecretKeySpec(key, "AES")
    private val cipher = Cipher.getInstance("AES/GCM/NoPadding")
    private val nonce = ByteArray(12)
    private val window = ReplayWindow()

    /** Descifra en [out] y devuelve el largo, o -1 si es falso, repetido o demasiado viejo. */
    fun open(packet: ByteArray, length: Int, out: ByteArray): Int {
        if (length < Secure.UDP_COUNTER_SIZE + Secure.TAG_SIZE || length > packet.size) return -1
        var counter = 0L
        for (i in 0 until 8) counter = (counter shl 8) or (packet[i].toLong() and 0xFF)
        if (!window.isNew(counter)) return -1
        gcmNonce(nonce, counter)
        val n = try {
            cipher.init(Cipher.DECRYPT_MODE, spec, GCMParameterSpec(128, nonce))
            cipher.doFinal(packet, Secure.UDP_COUNTER_SIZE, length - Secure.UDP_COUNTER_SIZE, out, 0)
        } catch (e: GeneralSecurityException) {
            return -1
        }
        window.mark(counter)
        return n
    }
}
