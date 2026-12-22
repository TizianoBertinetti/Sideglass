package com.twinscreen.app.data.security

import android.content.Context
import android.security.keystore.KeyGenParameterSpec
import android.security.keystore.KeyProperties
import java.security.KeyStore
import java.util.Base64
import javax.crypto.Cipher
import javax.crypto.KeyGenerator
import javax.crypto.SecretKey
import javax.crypto.spec.GCMParameterSpec

/**
 * Claves de las PCs emparejadas, cifradas con una clave del Keystore de Android que no sale del
 * equipo. Si el Keystore falla no se guardan en claro: el emparejamiento falla con un aviso.
 */
class PairingStore(context: Context) {
    private val prefs = context.applicationContext.getSharedPreferences("sideglass_pairing", Context.MODE_PRIVATE)

    fun pairedIds(): Set<String> = prefs.all.keys.toSet()

    fun key(keyId: String): ByteArray? {
        val stored = prefs.getString(keyId, null) ?: return null
        return runCatching {
            val raw = Base64.getDecoder().decode(stored)
            val cipher = Cipher.getInstance("AES/GCM/NoPadding")
            cipher.init(Cipher.DECRYPT_MODE, keystoreKey(), GCMParameterSpec(128, raw, 0, 12))
            cipher.doFinal(raw, 12, raw.size - 12)
        }.getOrNull()
    }

    fun save(key: ByteArray): Boolean = runCatching {
        val cipher = Cipher.getInstance("AES/GCM/NoPadding")
        cipher.init(Cipher.ENCRYPT_MODE, keystoreKey())
        val sealed = cipher.iv + cipher.doFinal(key)
        prefs.edit().putString(Secure.keyId(key), Base64.getEncoder().encodeToString(sealed)).commit()
    }.getOrDefault(false)

    private fun keystoreKey(): SecretKey {
        val store = KeyStore.getInstance("AndroidKeyStore").apply { load(null) }
        (store.getKey(ALIAS, null) as? SecretKey)?.let { return it }
        val generator = KeyGenerator.getInstance(KeyProperties.KEY_ALGORITHM_AES, "AndroidKeyStore")
        generator.init(
            KeyGenParameterSpec.Builder(ALIAS, KeyProperties.PURPOSE_ENCRYPT or KeyProperties.PURPOSE_DECRYPT)
                .setBlockModes(KeyProperties.BLOCK_MODE_GCM)
                .setEncryptionPaddings(KeyProperties.ENCRYPTION_PADDING_NONE)
                .build(),
        )
        return generator.generateKey()
    }

    private companion object {
        const val ALIAS = "sideglass_pair"
    }
}
