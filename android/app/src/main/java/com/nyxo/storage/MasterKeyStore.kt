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
 *
 * Account scopes: the first Telegram account that signs in on this device owns
 * the legacy key (alias [KEY_ALIAS], pref [PREF_WRAPPED]) so upgrades keep the
 * existing local files readable. Any additional account gets its own wrapped
 * key and its own Keystore wrapping key keyed by its Telegram user id; its
 * metadata lives under accounts/<userId>/ (see NyxoSession). The TDLib session
 * database uses a separate, stable key ([tdlibKeyHex]) so restoring a vault
 * that adopts a different account master key never locks TDLib out of its own
 * database.
 */
class MasterKeyStore(private val context: android.content.Context) {

    private companion object {
        const val KEY_ALIAS = "nyxo.storage.master_key.v1"
        const val TDLIB_KEY_ALIAS = "nyxo.storage.tdlib_db_key.v1"
        const val PREF_FILE = "nyxo_master_key"
        const val PREF_WRAPPED = "wrapped_master_key"
        const val PREF_SALT = "salt"
        const val PREF_TDLIB_WRAPPED = "wrapped_tdlib_db_key"
        const val PREF_PRIMARY_ACCOUNT = "primary_account_id"
        const val PREF_ACTIVE_ACCOUNT = "active_account_id"
        const val GCM_NONCE = 12
        const val GCM_TAG = 128
        const val KEY_BYTES = 32
    }

    private val prefs =
        context.getSharedPreferences(PREF_FILE, android.content.Context.MODE_PRIVATE)

    /** Wrapping-key alias for a scope: legacy primary, or accounts/<id>. */
    private fun aliasFor(scopeId: Long): String =
        if (scopeId <= 0L) KEY_ALIAS else "$KEY_ALIAS.$scopeId"

    private fun prefKeyFor(scopeId: Long): String =
        if (scopeId <= 0L) PREF_WRAPPED else "${PREF_WRAPPED}_$scopeId"

    private fun labelFor(scopeId: Long): String =
        if (scopeId <= 0L) "primary account" else "account $scopeId"

    /**
     * Returns the master key as hex, creating and wrapping it on first use.
     *
     * [scopeId] is 0 for the legacy primary account and the Telegram user id
     * for any additional account on this device.
     *
     * The hex string itself is unavoidably a live object in the Java heap
     * because the JNI layer transfers it as a string; the transient `raw`
     * arrays on both the create and unwrap paths are zeroed before returning,
     * so no second copy of the key is left for a later heap dump to find.
     */
    @Synchronized
    fun masterKeyHex(scopeId: Long = 0L): String {
        val alias = aliasFor(scopeId)
        val prefKey = prefKeyFor(scopeId)
        val stored = prefs.getString(prefKey, null)
        if (stored != null) {
            val raw = unwrap(stored, alias)
            if (raw != null && raw.size == KEY_BYTES) {
                return toHex(raw).also { java.util.Arrays.fill(raw, 0) }
            }
            // A key existed but cannot be unwrapped: the Keystore entry was
            // invalidated (device re-enrolment, OS update). Wiping is the only
            // safe action, since blocks sealed with the old key are unreadable.
            if (raw != null) java.util.Arrays.fill(raw, 0)
            prefs.edit().remove(prefKey).apply()
            deleteKeystoreKey(alias)
        }
        val raw = ByteArray(KEY_BYTES)
        java.security.SecureRandom().nextBytes(raw)
        // Commit synchronously: if the process dies before the wrapped key
        // reaches disk, the next launch would generate a different key and
        // every block already encrypted under this one would be unreadable.
        prefs.edit().putString(prefKey, wrap(raw, alias)).commit()
        return toHex(raw).also { java.util.Arrays.fill(raw, 0) }
    }

    /**
     * Replaces the stored master key for a scope with bytes recovered from an
     * encrypted vault (or a backup of it). Used when a fresh device restores a
     * vault whose master key differs from the randomly generated local one.
     *
     * Synchronous (commit) on purpose: the native side adopts the key in memory
     * immediately after this returns, so the Keystore copy must already be
     * durable if the process dies right afterwards.
     */
    @Synchronized
    fun importMasterKeyHex(scopeId: Long, hex: String): Boolean {
        val raw = parseHex(hex) ?: return false
        if (raw.size != KEY_BYTES) {
            java.util.Arrays.fill(raw, 0)
            return false
        }
        return try {
            val wrapped = wrap(raw, aliasFor(scopeId))
            prefs.edit().putString(prefKeyFor(scopeId), wrapped).commit()
        } catch (_: Exception) {
            false
        } finally {
            java.util.Arrays.fill(raw, 0)
        }
    }

    /** True when a key already exists on this device for the scope. */
    @Synchronized
    fun hasStoredKey(scopeId: Long = 0L): Boolean {
        return prefs.getString(prefKeyFor(scopeId), null) != null
    }

    /**
     * 256-bit key that encrypts the local TDLib session database.
     *
     * It is stored separately from the account master key so a vault restore
     * can adopt a different account master key without making the already
     * signed-in TDLib database unreadable. On upgrade from a build that
     * derived the database key from the primary master key, the stored value
     * is seeded with that primary key, so the existing TDLib session keeps
     * opening with the exact passphrase it was created with.
     */
    @Synchronized
    fun tdlibKeyHex(): String {
        val stored = prefs.getString(PREF_TDLIB_WRAPPED, null)
        if (stored != null) {
            val raw = unwrap(stored, TDLIB_KEY_ALIAS)
            if (raw != null && raw.size == KEY_BYTES) {
                return toHex(raw).also { java.util.Arrays.fill(raw, 0) }
            }
            if (raw != null) java.util.Arrays.fill(raw, 0)
            prefs.edit().remove(PREF_TDLIB_WRAPPED).commit()
            deleteKeystoreKey(TDLIB_KEY_ALIAS)
        }
        // Seed from the legacy primary master key (creating it if this is a
        // fresh install). Desktop does the same by copying the primary key.
        val seed = parseHex(masterKeyHex(0L))
        if (seed == null || seed.size != KEY_BYTES) {
            if (seed != null) java.util.Arrays.fill(seed, 0)
            val fresh = ByteArray(KEY_BYTES)
            java.security.SecureRandom().nextBytes(fresh)
            return storeTdlibKey(fresh)
        }
        return storeTdlibKey(seed)
    }

    private fun storeTdlibKey(raw: ByteArray): String {
        return try {
            val wrapped = wrap(raw, TDLIB_KEY_ALIAS)
            prefs.edit().putString(PREF_TDLIB_WRAPPED, wrapped).commit()
            toHex(raw)
        } finally {
            java.util.Arrays.fill(raw, 0)
        }
    }

    // ---- account scope markers --------------------------------------------

    /** Telegram user id bound to the legacy (primary) scope, or 0. */
    fun primaryAccountId(): Long = prefs.getLong(PREF_PRIMARY_ACCOUNT, 0L)

    /**
     * Binds the first account to sign in on this device to the legacy scope.
     * Returns the primary account id (existing or newly bound). The first
     * account is the one allowed to keep using the pre-existing legacy data.
     */
    @Synchronized
    fun bindPrimaryAccount(accountId: Long): Long {
        val existing = primaryAccountId()
        if (existing != 0L) return existing
        if (accountId > 0L) {
            prefs.edit().putLong(PREF_PRIMARY_ACCOUNT, accountId).commit()
        }
        return accountId
    }

    /** Last account that completed Telegram authorization on this device. */
    fun activeAccountId(): Long = prefs.getLong(PREF_ACTIVE_ACCOUNT, 0L)

    @Synchronized
    fun setActiveAccount(accountId: Long) {
        if (accountId > 0L) {
            prefs.edit().putLong(PREF_ACTIVE_ACCOUNT, accountId).commit()
        }
    }

    /** Forgets every key (primary, TDLib and account scopes). */
    @Synchronized
    fun reset() {
        // Collect scoped aliases before clearing prefs so their wrapping keys
        // are removed too instead of lingering without any wrapped blob.
        val scoped = prefs.all.keys
            .filter { it.startsWith("${PREF_WRAPPED}_") }
            .mapNotNull { it.removePrefix("${PREF_WRAPPED}_").toLongOrNull() }
        prefs.edit().clear().commit()
        deleteKeystoreKey(KEY_ALIAS)
        deleteKeystoreKey(TDLIB_KEY_ALIAS)
        for (scopeId in scoped) deleteKeystoreKey(aliasFor(scopeId))
    }

    // ---- Keystore plumbing -------------------------------------------------

    private fun keystore(): java.security.KeyStore =
        java.security.KeyStore.getInstance("AndroidKeyStore").apply { load(null) }

    private fun getOrCreateWrappingKey(alias: String): javax.crypto.SecretKey {
        val ks = keystore()
        (ks.getEntry(alias, null) as? java.security.KeyStore.SecretKeyEntry)
            ?.let { return it.secretKey }

        val builder = android.security.keystore.KeyGenParameterSpec.Builder(
            alias,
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

    private fun wrap(raw: ByteArray, alias: String): String {
        val cipher = javax.crypto.Cipher.getInstance("AES/GCM/NoPadding")
        cipher.init(javax.crypto.Cipher.ENCRYPT_MODE, getOrCreateWrappingKey(alias))
        val sealed = cipher.doFinal(raw)
        // Store nonce || ciphertext+tag as hex so the value is readable in a
        // prefs dump without being useful without the Keystore key.
        return toHex(cipher.iv) + ":" + toHex(sealed)
    }

    private fun unwrap(stored: String, alias: String): ByteArray? = try {
        val (ivHex, bodyHex) = stored.split(":", limit = 2).let { it[0] to it[1] }
        val cipher = javax.crypto.Cipher.getInstance("AES/GCM/NoPadding")
        cipher.init(
            javax.crypto.Cipher.DECRYPT_MODE,
            getOrCreateWrappingKey(alias),
            javax.crypto.spec.GCMParameterSpec(GCM_TAG, fromHex(ivHex))
        )
        cipher.doFinal(fromHex(bodyHex))
    } catch (e: Exception) {
        null
    }

    private fun deleteKeystoreKey(alias: String) {
        try {
            keystore().deleteEntry(alias)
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

    /** Strict hex parser: returns null on odd length or any non-hex digit. */
    private fun parseHex(hex: String): ByteArray? {
        val text = hex.trim()
        if (text.isEmpty() || text.length % 2 != 0) return null
        val out = ByteArray(text.length / 2)
        for (i in out.indices) {
            val hi = Character.digit(text[i * 2], 16)
            val lo = Character.digit(text[i * 2 + 1], 16)
            if (hi < 0 || lo < 0) {
                java.util.Arrays.fill(out, 0)
                return null
            }
            out[i] = ((hi shl 4) or lo).toByte()
        }
        return out
    }
}
