package com.twinscreen.app.data.security

import org.junit.Assert.assertArrayEquals
import org.junit.Assert.assertEquals
import org.junit.Assert.assertThrows
import org.junit.Assume.assumeTrue
import org.junit.Test
import java.io.DataInputStream
import java.io.File
import java.io.IOException
import java.net.DatagramPacket
import java.net.DatagramSocket
import java.net.InetAddress
import java.net.ServerSocket
import java.net.Socket
import javax.crypto.Cipher
import javax.crypto.spec.GCMParameterSpec
import javax.crypto.spec.SecretKeySpec
import kotlin.concurrent.thread

class SecureInteropTest {

    /** El handshake real contra el host C++: SIDEGLASS_INTEROP_EXE = sideglass_tests.exe. */
    @Test
    fun `handshake and traffic with the C++ host over loopback`() {
        val exe = System.getenv("SIDEGLASS_INTEROP_EXE").orEmpty()
        assumeTrue("sin SIDEGLASS_INTEROP_EXE", File(exe).isFile)
        val server = ProcessBuilder(exe, "--interop").start()
        try {
            val port = server.inputStream.bufferedReader().readLine().trim().toInt()
            DatagramSocket(0, InetAddress.getByName("127.0.0.1")).use { udp ->
                udp.soTimeout = 5_000
                Socket("127.0.0.1", port).use { socket ->
                    socket.soTimeout = 5_000
                    val key = vector("key")
                    val session = Secure.clientHandshake(socket, { id -> key.takeIf { id == Secure.keyId(it) } })
                    val request = byteArrayOf((udp.localPort shr 8).toByte(), udp.localPort.toByte()) +
                        "hola PC".toByteArray()
                    session.output.write(request)
                    session.output.flush()

                    val opener = UdpOpener(session.udpKey)
                    val buffer = ByteArray(2048)
                    val plain = ByteArray(2048)
                    repeat(2) {
                        val packet = DatagramPacket(buffer, buffer.size)
                        udp.receive(packet)
                        assertEquals(request.size, opener.open(buffer, packet.length, plain))
                        assertArrayEquals(request, plain.copyOf(request.size))
                    }
                    val echo = ByteArray(request.size * 2)
                    DataInputStream(session.input).readFully(echo)
                    assertArrayEquals(request + request, echo)
                }
            }
            assertEquals(0, server.waitFor())
        } finally {
            server.destroy()
        }
    }

    @Test
    fun `without the key the app answers with a zero mac so the PC can report it`() {
        var reply = ByteArray(0)
        ServerSocket(0, 1, InetAddress.getByName("127.0.0.1")).use { listener ->
            val peer = thread {
                listener.accept().use {
                    it.soTimeout = 5_000
                    it.getOutputStream().write(vector("host_hello"))
                    it.getOutputStream().flush()
                    reply = it.getInputStream().readBytes()
                }
            }
            Socket("127.0.0.1", listener.localPort).use { socket ->
                assertThrows(NotPairedException::class.java) { Secure.clientHandshake(socket, { null }) }
            }
            peer.join()
        }
        assertEquals(56, reply.size)
        assertArrayEquals("SGL2".toByteArray() + byteArrayOf(0, 2, 0, 0), reply.copyOf(8))
        assertArrayEquals(ByteArray(32), reply.copyOfRange(24, 56))
    }

    private fun serveOnce(bytes: ByteArray, block: (Socket) -> Unit) {
        ServerSocket(0, 1, InetAddress.getByName("127.0.0.1")).use { listener ->
            val peer = thread {
                listener.accept().use {
                    it.getOutputStream().write(bytes)
                    it.getOutputStream().flush()
                    it.shutdownOutput()
                    Thread.sleep(200)
                }
            }
            Socket("127.0.0.1", listener.localPort).use(block)
            peer.join()
        }
    }

    @Test
    fun `an unpaired or old PC is refused with a clear reason`() {
        val hello = vector("host_hello")
        serveOnce(hello) { socket ->
            assertThrows(NotPairedException::class.java) { Secure.clientHandshake(socket, { null }) }
        }
        val oldConfig = "TWNS".toByteArray() + ByteArray(16)
        serveOnce(oldConfig) { socket ->
            assertThrows(VersionMismatchException::class.java) { Secure.clientHandshake(socket, { vector("key") }) }
        }
        val future = hello.copyOf().also { it[5] = 9 }
        serveOnce(future) { socket ->
            assertThrows(VersionMismatchException::class.java) { Secure.clientHandshake(socket, { vector("key") }) }
        }
        // Una PC que no puede probar que tiene la clave.
        serveOnce(hello + ByteArray(32)) { socket ->
            assertThrows(IOException::class.java) { Secure.clientHandshake(socket, { vector("key") }) }
        }
    }

    /** Referencia en la JVM de la PC, no en la tablet: un cuadro a 50 Mbps y 90 fps. */
    @Test
    fun `decrypt cost per frame`() {
        val key = SecretKeySpec(vector("key"), "AES")
        val frame = ByteArray(50_000_000 / 8 / 90)
        val cipher = Cipher.getInstance("AES/GCM/NoPadding")
        val times = mutableListOf<Long>()
        val out = ByteArray(frame.size + 16)
        repeat(1500) { i ->
            val nonce = ByteArray(12).also { it[11] = i.toByte(); it[10] = (i shr 8).toByte() }
            cipher.init(Cipher.ENCRYPT_MODE, key, GCMParameterSpec(128, nonce))
            val sealed = cipher.doFinal(frame)
            val start = System.nanoTime()
            cipher.init(Cipher.DECRYPT_MODE, key, GCMParameterSpec(128, nonce))
            cipher.doFinal(sealed, 0, sealed.size, out, 0)
            if (i >= 500) times += System.nanoTime() - start
        }
        times.sort()
        println("JVM: descifrado de ${frame.size} bytes: mediana ${times[times.size / 2] / 1e6} ms")
    }
}
