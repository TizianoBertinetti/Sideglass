package com.twinscreen.app.data.security

import android.content.ContentProvider
import android.content.ContentValues
import android.database.Cursor
import android.net.Uri
import android.os.Binder
import android.os.ParcelFileDescriptor
import android.os.Process
import android.util.Log
import java.io.IOException
import kotlin.concurrent.thread

/**
 * Emparejamiento por USB: la PC escribe el enlace con `adb shell content write`, por la entrada
 * estándar (la clave no aparece en argumentos, registros ni almacenamiento compartido). Solo el shell
 * de adb puede usarlo: el manifiesto exige el permiso DUMP y además se comprueba quién llama.
 */
class PairingProvider : ContentProvider() {
    override fun onCreate(): Boolean = true

    override fun openFile(uri: Uri, mode: String): ParcelFileDescriptor {
        val caller = Binder.getCallingUid()
        if (caller != Process.SHELL_UID && caller != 0) throw SecurityException("Solo adb")
        require(uri.path == "/key" && mode.contains('w')) { "Solo escritura de /key" }
        val store = PairingStore(requireNotNull(context))
        val (read, write) = ParcelFileDescriptor.createPipe()
        thread(name = "SideGlass-pair") {
            try {
                ParcelFileDescriptor.AutoCloseInputStream(read).use { input ->
                    val buffer = ByteArray(512)
                    var size = 0
                    while (size < buffer.size) {
                        val n = input.read(buffer, size, buffer.size - size)
                        if (n < 0) break
                        size += n
                    }
                    val parsed = Secure.parsePairingUri(String(buffer, 0, size))
                    val saved = parsed != null && store.save(parsed.first)
                    Log.i("SideGlass", if (saved) "Emparejado por USB" else "Emparejamiento por USB inválido")
                }
            } catch (e: IOException) {
                Log.w("SideGlass", "Emparejamiento por USB interrumpido: ${e.message}")
            }
        }
        return write
    }

    override fun query(uri: Uri, p: Array<out String>?, s: String?, a: Array<out String>?, o: String?): Cursor? = null
    override fun getType(uri: Uri): String? = null
    override fun insert(uri: Uri, values: ContentValues?): Uri? = null
    override fun delete(uri: Uri, s: String?, a: Array<out String>?): Int = 0
    override fun update(uri: Uri, v: ContentValues?, s: String?, a: Array<out String>?): Int = 0
}
