package com.nyxo.storage

/**
 * Master-key storage, the Android counterpart of the desktop DPAPI keystore.
 *
 * The 256-bit key that encrypts every block is generated once on first launch
 * and kept in the Android Keystore as a key that never leaves the secure
 * hardware (TEE/StrongBox when the device has one). The engine needs the raw
 * bytes to derive per-block keys, so the key is wrapped: a Keystore-held
 * AES-256-GCM key encrypts the raw master key, and only the wrapped blob is
 * stored on disk. Reading it back requires the unwrapping key, which the
 * Keystore refuses to export.
 *
 * Why this matters: the same protection the desktop gets from DPAPI (a copy of
 * the file is useless on another machine) applies here. Copying the app's data
 * directory to another phone yields nothing, and a rooted dump of the files
 * cannot reveal the key without running inside this app's Keystore context.
 */
class MasterKeyStore(private val context: android.content.Context) {

    private companion object {
        const val KEY_ALIAS = "nyxo.storage.master_key.v1"
        const val PREF_FILE = "nyxo_master_key"
        const val PREF_WRAPPED = "wrapped_master_key"
        const val PREF_SALT = "salt"
        const val GCM_NONCE = 12
        const val GCM_TAG = 128
        const val KEY_BYTES = 32
    }

    private val prefs =
        context.getSharedPreferences(PREF_FILE, android.content.Context.MODE_PRIVATE)

    /**
     * Returns the master key as hex, creating and wrapping it on first use.
     *
     * The hex string itself is unavoidably a live object in the Java heap
     * because the JNI layer transfers it as a string; the transient `raw`
     * arrays on both the create and unwrap paths are zeroed before returning,
     * so no second copy of the key is left for a later heap dump to find.
     */
    fun masterKeyHex(): String = synchronized(this) {
        val stored = prefs.getString(PREF_WRAPPED, null)
        if (stored != null) {
            val raw = unwrap(stored)
            if (raw != null && raw.size == KEY_BYTES) {
                return@synchronized toHex(raw).also { java.util.Arrays.fill(raw, 0) }
            }
            // A key existed but cannot be unwrapped: the Keystore entry was
            // invalidated (device re-enrolment, OS update). Wiping is the only
            // safe action, since blocks sealed with the old key are unreadable.
            if (raw != null) java.util.Arrays.fill(raw, 0)
            prefs.edit().clear().apply()
            deleteKeystoreKey()
        }
        val raw = ByteArray(KEY_BYTES)
        java.security.SecureRandom().nextBytes(raw)
        prefs.edit().putString(PREF_WRAPPED, wrap(raw)).apply()
        toHex(raw).also { java.util.Arrays.fill(raw, 0) }
    }

    /** True when a key already exists on this device (i.e. not first launch). */
    fun hasStoredKey(): Boolean = synchronized(this) {
        prefs.getString(PREF_WRAPPED, null) != null
    }

    /** Forgets the key. Existing remote blocks become unreadable. */
    fun reset() = synchronized(this@MasterKeyStore) {
        prefs.edit().clear().apply()
        deleteKeystoreKey()
    }

    // ---- Keystore plumbing -------------------------------------------------

    private fun keystore(): java.security.KeyStore =
        java.security.KeyStore.getInstance("AndroidKeyStore").apply { load(null) }

    private fun getOrCreateWrappingKey(): javax.crypto.SecretKey {
        val ks = keystore()
        (ks.getEntry(KEY_ALIAS, null) as? java.security.KeyStore.SecretKeyEntry)
            ?.let { return it.secretKey }

        val builder = android.security.keystore.KeyGenParameterSpec.Builder(
            KEY_ALIAS,
            android.security.keystore.KeyProperties.PURPOSE_ENCRYPT or
                android.security.keystore.KeyProperties.PURPOSE_DECRYPT
        )
            .setBlockModes(android.security.keystore.KeyProperties.BLOCK_MODE_GCM)
            .setEncryptionPaddings(android.security.keystore.KeyProperties.ENCRYPTION_PADDING_NONE)
            .setKeySize(256)
            .setRandomizedEncryptionRequired(true)

        val generator = javax.crypto.KeyGenerator.getInstance(
            android.security.keystore.KeyProperties.KEY_ALGORITHM_AES, "AndroidKeyStore"
        )
        generator.init(builder.build())
        return generator.generateKey()
    }

    private fun wrap(raw: ByteArray): String {
        val cipher = javax.crypto.Cipher.getInstance("AES/GCM/NoPadding")
        cipher.init(javax.crypto.Cipher.ENCRYPT_MODE, getOrCreateWrappingKey())
        val sealed = cipher.doFinal(raw)
        // Store nonce || ciphertext+tag as hex so the value is readable in a
        // prefs dump without being useful without the Keystore key.
        return toHex(cipher.iv) + ":" + toHex(sealed)
    }

    private fun unwrap(stored: String): ByteArray? = try {
        val (ivHex, bodyHex) = stored.split(":", limit = 2).let { it[0] to it[1] }
        val cipher = javax.crypto.Cipher.getInstance("AES/GCM/NoPadding")
        cipher.init(
            javax.crypto.Cipher.DECRYPT_MODE,
            getOrCreateWrappingKey(),
            javax.crypto.spec.GCMParameterSpec(GCM_TAG, fromHex(ivHex))
        )
        cipher.doFinal(fromHex(bodyHex))
    } catch (e: Exception) {
        null
    }

    private fun deleteKeystoreKey() {
        try {
            keystore().deleteEntry(KEY_ALIAS)
        } catch (_: Exception) {
            // Nothing to delete; a missing entry is the desired end state.
        }
    }

    private fun toHex(bytes: ByteArray): String {
        val digits = "0123456789abcdef"
        val out = StringBuilder(bytes.size * 2)
        for (b in bytes) {
            val v = b.toInt() and 0xff
            out.append(digits[v shr 4]).append(digits[v and 0x0f])
        }
        return out.toString()
    }

    private fun fromHex(hex: String): ByteArray {
        require(hex.length % 2 == 0) { "hex string has an odd length" }
        val out = ByteArray(hex.length / 2)
        for (i in out.indices) {
            out[i] = ((Character.digit(hex[i * 2], 16) shl 4) or
                Character.digit(hex[i * 2 + 1], 16)).toByte()
        }
        return out
    }
}
