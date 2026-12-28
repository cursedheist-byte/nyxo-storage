package com.nyxo.storage

import android.content.Context

/**
 * The two engine settings the desktop also exposes, persisted so they survive a
 * restart.
 *
 * The engine's configuration is fixed when it starts, so these are read at
 * start time rather than applied live. They are stored in SharedPreferences
 * rather than in the data directory because they are UI preferences, not part
 * of the encrypted volume, and they must be readable before the master key is
 * unwrapped.
 */
class EngineSettings(context: Context) {

    private val prefs = context.getSharedPreferences("nyxo-engine", Context.MODE_PRIVATE)

    /** RAM read cache in MiB. Powers of two from 32 to 4096. */
    var cacheMegabytes: Int
        get() = prefs.getInt(KEY_CACHE, DEFAULT_CACHE_MB)
        set(value) {
            prefs.edit().putInt(KEY_CACHE, value.coerceIn(MIN_CACHE_MB, MAX_CACHE_MB)).apply()
        }

    /**
     * Whether the encrypted index vault is uploaded automatically (after the
     * metadata has been quiet) while a vault passphrase is set for the session.
     * The passphrase itself is never persisted.
     */
    var vaultAutoBackup: Boolean
        get() = prefs.getBoolean(KEY_VAULT_AUTO_BACKUP, false)
        set(value) {
            prefs.edit().putBoolean(KEY_VAULT_AUTO_BACKUP, value).apply()
        }

    /** Parallel block uploads. Above 2 can trip Telegram's flood limits. */
    var uploadConcurrency: Int
        get() = prefs.getInt(KEY_CONCURRENCY, DEFAULT_CONCURRENCY)
        set(value) {
            prefs.edit()
                .putInt(KEY_CONCURRENCY, value.coerceIn(MIN_CONCURRENCY, MAX_CONCURRENCY))
                .apply()
        }

    companion object {
        private const val KEY_CACHE = "cacheMegabytes"
        private const val KEY_CONCURRENCY = "uploadConcurrency"
        private const val KEY_VAULT_AUTO_BACKUP = "vaultAutoBackup"

        const val MIN_CACHE_MB = 32
        const val MAX_CACHE_MB = 4096
        const val DEFAULT_CACHE_MB = 64

        const val MIN_CONCURRENCY = 1
        const val MAX_CONCURRENCY = 4
        const val DEFAULT_CONCURRENCY = 2

        /** SeekBar progress (0..7) to MiB, doubling from [MIN_CACHE_MB]. */
        fun cacheMbForStep(step: Int): Int =
            (MIN_CACHE_MB shl step.coerceIn(0, 7)).coerceAtMost(MAX_CACHE_MB)

        /** MiB to the nearest well-defined SeekBar step, so a stored value shows. */
        fun stepForCacheMb(megabytes: Int): Int {
            var step = 0
            while (step < 7 && cacheMbForStep(step + 1) <= megabytes) step++
            return step
        }
    }
}
