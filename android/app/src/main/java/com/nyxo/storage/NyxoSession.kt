package com.nyxo.storage

import java.io.File

/**
 * Owns the native handle for the whole process lifetime.
 *
 * A single handle means one TDLib session, one SQLite connection and one set of
 * worker threads, exactly like the desktop's single-process design. Screens read
 * from it rather than each starting their own engine, which would corrupt the
 * SQLite file and open a second Telegram session.
 *
 * Account scopes: the first Telegram account that signs in on this device owns
 * the legacy data directory (backward compatible with earlier installs); any
 * other account gets accounts/<userId>/ with its own Keystore-wrapped master
 * key, metadata database and staging directory. The offline startup scope is
 * the last active account; once Telegram reports the signed-in account, the
 * scope is verified or switched in the background while the TDLib session
 * stays up (nativeSetScope).
 *
 * Vault: the backup passphrase is kept in memory for this session only. The
 * encrypted index snapshot and wrapped master key live in Telegram Saved
 * Messages, so files can be restored after a fresh install on another phone of
 * the same platform type. The passphrase is never written to disk.
 */
class NyxoSession(
    private val dataDir: File,
    private val keyStore: MasterKeyStore,
    private val settings: EngineSettings,
    private val apiId: String,
    private val apiHash: String
) {
    @Volatile
    private var handle: Long = 0L

    @Volatile
    private var started = false

    /** Scope currently open in the native engine: 0 = legacy primary. */
    @Volatile
    private var openScopeKey: Long = 0L

    /** Signed-in Telegram user id whose data is open, or 0 until synced. */
    @Volatile
    private var scopeUserId: Long = 0L

    @Volatile
    private var scopeSyncing = false

    @Volatile
    private var scopeError: String? = null

    @Volatile
    private var scopeFailedFor: Long = 0L

    @Volatile
    private var scopeFailedAt: Long = 0L

    @Volatile
    private var scopeGeneration: Long = 0L

    /** Last error text for the UI. Set by start() and by native failures. */
    @Volatile
    var lastError: String = ""
        private set

    // ---- vault state (memory only) ----------------------------------------
    @Volatile
    private var vaultPassphrase: String? = null

    @Volatile
    private var vaultRunning = false

    @Volatile
    private var vaultLastOk = true

    @Volatile
    private var vaultMessage = "No vault action this session."

    @Volatile
    private var vaultBackedUpVersion = 0L

    private var vaultLastSeenVersion = 0L
    private var vaultStableSamples = 0
    private var vaultAutoAttemptVersion = 0L
    private var vaultTicks = 0

    private val vaultLock = Any()

    // Serializes every JNI call that can run on a worker thread with stop().
    // stop() increments scopeGeneration, then waits here for an in-flight
    // scope switch or vault call before tearing the core down; workers check
    // the generation again inside the lock, so a stale worker can never call
    // into a stopped or destroyed handle.
    private val scopeIoLock = Any()

    /** True once the core accepted start(); does not mean authorized. */
    val isRunning: Boolean get() = started && handle != 0L

    val nativeHandle: Long get() = handle

    /** Telegram application credentials were supplied at build time. */
    val hasCredentials: Boolean get() = apiId.isNotEmpty() && apiHash.isNotEmpty()

    private fun scopeRoot(scopeKey: Long): File =
        if (scopeKey <= 0L) dataDir else File(dataDir, "accounts/$scopeKey")

    /**
     * Starts the core, or reports that an already-running one is usable.
     *
     * Synchronized rather than guarded by a flag: two threads do call this
     * concurrently at launch (Application.onCreate's warm-up and Home's Retry),
     * and a plain check-then-act would let both reach nativeStart. The native
     * side is idempotent too, so either layer alone is safe.
     */
    @Synchronized
    fun start(): Boolean {
        if (started && handle != 0L) return true

        if (!hasCredentials) {
            lastError =
                "Telegram application credentials are not configured in this build. " +
                    "Add nyxo.telegram.apiId and nyxo.telegram.apiHash to android/local.properties " +
                    "and rebuild."
            return false
        }

        // This runs on a plain Thread started from Application.onCreate. An
        // exception escaping it reaches the default uncaught-exception handler,
        // which kills the process: the crash-on-open users saw when the native
        // library was not loaded. Every failure here (missing library, Keystore
        // refusal, JNI error, out of memory) must end in lastError so Home can
        // show it with a Retry action instead of taking the app down.
        try {
            NyxoCore.loadError?.let { reason ->
                lastError = "The native core could not be loaded: $reason"
                return false
            }

            if (handle == 0L) {
                handle = NyxoCore.nativeCreate()
                if (handle == 0L) {
                    lastError = "The native core could not be created (out of memory)."
                    return false
                }
            }

            // Open the scope of the last active account so an already
            // authorized session (including a secondary account) finds its own
            // files immediately. With no marker yet, legacy locations are used
            // and the first account to sign in becomes the primary owner.
            val active = keyStore.activeAccountId()
            val primary = keyStore.primaryAccountId()
            val initialScope: Long = when {
                active <= 0L -> 0L
                primary <= 0L -> {
                    keyStore.bindPrimaryAccount(active)
                    0L
                }
                active == primary -> 0L
                else -> active
            }
            val accountRoot = scopeRoot(initialScope)
            val masterKeyHex = keyStore.masterKeyHex(initialScope)
            val tdlibKeyHex = keyStore.tdlibKeyHex()

            val ok = NyxoCore.nativeStart(
                handle,
                dataDir.absolutePath,
                apiId,
                apiHash,
                accountRoot.absolutePath,
                masterKeyHex,
                tdlibKeyHex,
                android.os.Build.MODEL ?: "Android",
                "Android ${android.os.Build.VERSION.RELEASE}",
                "",
                settings.cacheMegabytes,
                settings.uploadConcurrency,
                null
            )

            if (!ok) {
                lastError = NyxoCore.nativeLastError(handle).ifEmpty { "The core failed to start." }
                return false
            }
            started = true
            lastError = ""
            openScopeKey = initialScope
            scopeUserId = 0L
            scopeSyncing = false
            scopeError = null
            scopeFailedFor = 0L
            scopeFailedAt = 0L
            scopeGeneration++
            vaultBackedUpVersion = 0L
            vaultLastSeenVersion = 0L
            vaultAutoAttemptVersion = 0L
            vaultStableSamples = 0
            vaultMessage = "No vault action this session."
            vaultLastOk = true
            return true
        } catch (error: Throwable) {
            lastError = error.message?.takeIf { it.isNotBlank() }
                ?: "The native core could not be started (${error.javaClass.simpleName})."
            return false
        }
    }

    /**
     * The volume capacity shown on Home. Falls back to the 1 PB constant the
     * native side advertises when the library is unavailable, so drawing the
     * first screen can never be the thing that crashes.
     */
    fun virtualCapacity(): Long = try {
        NyxoCore.nativeVirtualCapacity()
    } catch (_: Throwable) {
        FALLBACK_VIRTUAL_CAPACITY
    }

    /**
     * What "Mount device" would need, as "ready|..." or "reason|explanation".
     * A handle that was never created is reported as not running so the tap
     * starts the core instead of failing with a generic error.
     */
    fun mountReadiness(): String {
        val current = handle
        if (current == 0L) return "not_running|The storage engine is not running yet."
        return try {
            val state = authState()
            when (state) {
                "ready" -> NyxoCore.nativeMountReadiness(current)
                "syncing" -> "not_running|Preparing this account's local storage..."
                "error" -> "error|" + (scopeError ?: lastError.ifEmpty {
                    "The local storage for this account could not be opened."
                })
                else -> NyxoCore.nativeMountReadiness(current)
            }
        } catch (_: Throwable) {
            "error|The native core could not be loaded."
        }
    }

    @Synchronized
    fun stop() {
        scopeGeneration++
        started = false
        val current = handle
        synchronized(scopeIoLock) {
            if (current != 0L) NyxoCore.nativeStop(current)
        }
        openScopeKey = 0L
        scopeUserId = 0L
        scopeSyncing = false
        scopeError = null
        scopeFailedFor = 0L
        scopeFailedAt = 0L
        vaultPassphrase = null
        vaultBackedUpVersion = 0L
        vaultLastSeenVersion = 0L
        vaultAutoAttemptVersion = 0L
        vaultStableSamples = 0
        vaultMessage = "No vault action this session."
        vaultLastOk = true
    }

    /** Releases the handle. Called from Application.onTerminate only. */
    @Synchronized
    fun destroy() {
        stop()
        if (handle != 0L) {
            NyxoCore.nativeDestroy(handle)
            handle = 0L
        }
    }

    /**
     * Called once a second from MainActivity's ticker. Keeps the open scope
     * aligned with the signed-in Telegram account and drives the optional
     * automatic vault backup when the metadata has been quiet for ~20 s.
     */
    fun refresh() {
        if (!started) return
        val current = handle
        if (current == 0L) return
        val error = NyxoCore.nativeLastError(current)
        if (error.isNotEmpty()) lastError = error
        maybeSyncScope()
        maybeAutoBackup()
    }

    /**
     * Verifies that the account scope open in the engine belongs to the
     * signed-in Telegram account. Runs the (potentially slow) scope switch on
     * a worker thread; authState() reports "syncing" until it finishes so the
     * UI and document provider never expose the previous account's metadata.
     */
    @Synchronized
    private fun maybeSyncScope() {
        val current = handle
        if (!started || current == 0L || scopeSyncing) return
        if (NyxoCore.nativeAuthState(current) != "ready") {
            if (scopeUserId != 0L) scopeUserId = 0L
            if (scopeFailedFor != 0L) {
                scopeFailedFor = 0L
                scopeFailedAt = 0L
                scopeError = null
            }
            return
        }
        val userId = NyxoCore.nativeAccountId(current)
        if (userId <= 0L) return
        if (scopeUserId == userId) return
        if (scopeUserId != 0L) scopeUserId = 0L
        if (scopeFailedFor != 0L && scopeFailedFor != userId) {
            scopeFailedFor = 0L
            scopeFailedAt = 0L
            scopeError = null
        }
        if (scopeFailedFor == userId) {
            // Retry a failed switch after a short cooldown so a transient
            // problem (storage briefly unavailable) can recover on its own
            // without hammering the open on every one-second tick.
            val waited = android.os.SystemClock.elapsedRealtime() - scopeFailedAt
            if (waited in 0 until 15_000L) return
            scopeFailedFor = 0L
            scopeFailedAt = 0L
            scopeError = null
        }

        val primary = keyStore.bindPrimaryAccount(userId)
        val targetScope = if (userId == primary) 0L else userId
        if (targetScope == openScopeKey) {
            keyStore.setActiveAccount(userId)
            scopeUserId = userId
            scopeError = null
            scopeFailedFor = 0L
            scopeFailedAt = 0L
            return
        }

        scopeSyncing = true
        scopeError = null
        val generation = scopeGeneration
        Thread({
            var newError: String? = null
            var stale = false
            var clearedNativeError: String? = null
            synchronized(scopeIoLock) {
                if (generation != scopeGeneration || !started || handle != current) {
                    // The session was stopped or restarted after this worker
                    // was queued; never touch the core on its behalf.
                    stale = true
                } else {
                    try {
                        val root = scopeRoot(targetScope)
                        val keyHex = keyStore.masterKeyHex(targetScope)
                        val switched = NyxoCore.nativeSetScope(current, root.absolutePath, keyHex)
                        if (!switched) {
                            newError = NyxoCore.nativeLastError(current)
                                .ifEmpty { "The local storage for this account could not be opened." }
                        } else {
                            // Publish the new scope before releasing the I/O
                            // lock so no vault call can capture the old scope
                            // id right after the native switch succeeded.
                            keyStore.setActiveAccount(userId)
                            openScopeKey = targetScope
                            scopeUserId = userId
                            clearedNativeError = NyxoCore.nativeLastError(current)
                        }
                    } catch (t: Throwable) {
                        newError = t.message?.takeIf { it.isNotBlank() }
                            ?: "The local storage for this account could not be opened."
                    }
                }
            }
            if (!stale) {
                synchronized(this@NyxoSession) {
                    if (generation == scopeGeneration && started && handle == current) {
                        if (newError == null) {
                            // The active marker and scope fields were already
                            // published inside scopeIoLock; only surface state
                            // under the session monitor here.
                            scopeError = null
                            scopeFailedFor = 0L
                            scopeFailedAt = 0L
                            vaultBackedUpVersion = 0L
                            vaultLastSeenVersion = 0L
                            vaultAutoAttemptVersion = 0L
                            vaultStableSamples = 0
                            vaultMessage = "No vault action this session."
                            vaultLastOk = true
                            if (lastError == clearedNativeError) lastError = ""
                        } else {
                            scopeError = newError
                            scopeFailedFor = userId
                            scopeFailedAt = android.os.SystemClock.elapsedRealtime()
                            lastError = newError
                        }
                        scopeSyncing = false
                    }
                }
            }
        }, "nyxo-scope").start()
    }

    fun authState(): String {
        if (!started) return "uninitialized"
        val current = handle
        if (current == 0L) return "uninitialized"
        val native = NyxoCore.nativeAuthState(current)
        if (native != "ready") return native
        maybeSyncScope()
        if (scopeUserId != 0L) return "ready"
        if (scopeSyncing) return "syncing"
        if (scopeError != null) return "error"
        return "syncing"
    }

    fun connectionState(): String =
        if (!started) "disconnected" else NyxoCore.nativeConnectionState(handle)

    fun account(): String = if (!started) "" else NyxoCore.nativeAccount(handle)

    fun accountId(): Long = if (!started) 0L else NyxoCore.nativeAccountId(handle)

    fun authorized(): Boolean = authState() == "ready"

    // ---- encrypted vault ---------------------------------------------------

    /** Stores the passphrase in memory for this session; returns an error or null. */
    fun setVaultPassphrase(value: String): String? {
        if (value.length < 8) {
            return "Use a vault passphrase with at least 8 characters."
        }
        vaultPassphrase = value
        vaultLastOk = true
        vaultMessage =
            "Passphrase set for this session. Back up now, or enable automatic backup."
        return null
    }

    fun clearVaultPassphrase() {
        vaultPassphrase = null
        vaultLastOk = true
        vaultMessage = "Vault passphrase forgotten."
    }

    fun vaultPassphraseSet(): Boolean = vaultPassphrase != null

    fun vaultRunning(): Boolean = vaultRunning

    fun vaultMessage(): String = vaultMessage

    fun vaultLastOk(): Boolean = vaultLastOk

    fun vaultAutoBackupEnabled(): Boolean = settings.vaultAutoBackup

    /** True when vault actions can run against the signed-in, scoped account. */
    fun vaultReady(): Boolean {
        val current = handle
        return started && current != 0L && scopeUserId != 0L &&
            NyxoCore.nativeAuthState(current) == "ready"
    }

    private fun claimVault(): Boolean = synchronized(vaultLock) {
        if (vaultRunning) {
            false
        } else {
            vaultRunning = true
            true
        }
    }

    private fun releaseVault() {
        synchronized(vaultLock) { vaultRunning = false }
    }

    private fun finishVault(ok: Boolean, message: String): VaultOutcome {
        vaultLastOk = ok
        vaultMessage = message
        return VaultOutcome(ok, message)
    }

    private fun parseOutcome(raw: String, fallbackError: String): Pair<Boolean, String> {
        val parts = raw.split('|', limit = 3)
        val ok = parts.isNotEmpty() && parts[0] == "OK"
        val message = parts.getOrNull(2)?.takeIf { it.isNotEmpty() }
            ?: if (ok) "Done." else fallbackError
        return ok to message
    }

    /**
     * Encrypts and uploads the current index snapshot. Safe to call from a
     * worker thread; returns null when another vault operation is running.
     * [fieldPassphrase], when non-empty, replaces the session passphrase.
     */
    fun performVaultBackup(fieldPassphrase: String? = null, automatic: Boolean = false):
        VaultOutcome? {
        if (!claimVault()) return null
        try {
            val typed = fieldPassphrase?.takeIf { it.isNotEmpty() }
            if (typed != null) {
                setVaultPassphrase(typed)?.let { return finishVault(false, it) }
            }
            val pass = vaultPassphrase
                ?: return finishVault(
                    false,
                    "Enter a vault passphrase first. It protects the backup key and is never stored."
                )
            if (pass.length < 8) {
                return finishVault(false, "Use a vault passphrase with at least 8 characters.")
            }
            val current = handle
            if (!started || current == 0L) {
                return finishVault(false, "The storage engine is not running.")
            }
            val generation = scopeGeneration
            vaultLastOk = true
            vaultMessage = if (automatic) {
                "Automatically backing up the encrypted index to Telegram..."
            } else {
                "Backing up the encrypted index to Telegram..."
            }
            var before = 0L
            val raw = try {
                synchronized(scopeIoLock) {
                    if (generation != scopeGeneration || !started || handle != current) {
                        return finishVault(
                            false,
                            "The signed-in account changed before the backup started. Try again."
                        )
                    }
                    if (scopeUserId == 0L) {
                        return finishVault(
                            false,
                            "This account is not ready for a backup yet. Try again."
                        )
                    }
                    before = NyxoCore.nativeVaultStatus(current).split('|', limit = 3)
                        .getOrNull(2)?.toLongOrNull() ?: 0L
                    NyxoCore.nativeVaultBackup(current, pass)
                }
            } catch (t: Throwable) {
                return finishVault(
                    false,
                    t.message?.takeIf { it.isNotBlank() } ?: "The vault backup failed."
                )
            }
            val (ok, message) = parseOutcome(raw, "The vault backup failed.")
            if (ok) {
                vaultBackedUpVersion = before
                vaultAutoAttemptVersion = before
            }
            return finishVault(ok, message)
        } finally {
            releaseVault()
        }
    }

    /**
     * Downloads and restores the newest vault snapshot. Safe to call from a
     * worker thread; returns null when another vault operation is running.
     * When the vault carries a different master key and the local store is
     * empty, the key is persisted in Android Keystore (through [MasterKeySink])
     * and adopted in place before the snapshot is applied.
     */
    fun performVaultRestore(fieldPassphrase: String? = null): VaultOutcome? {
        if (!claimVault()) return null
        try {
            val typed = fieldPassphrase?.takeIf { it.isNotEmpty() }
            if (typed != null) {
                setVaultPassphrase(typed)?.let { return finishVault(false, it) }
            }
            val pass = vaultPassphrase
                ?: return finishVault(
                    false,
                    "Enter the vault passphrase you used when backing up, then try again."
                )
            val current = handle
            if (!started || current == 0L) {
                return finishVault(false, "The storage engine is not running.")
            }
            val generation = scopeGeneration
            vaultLastOk = true
            vaultMessage = "Downloading and opening the encrypted vault..."
            var sinkScopeKey = 0L
            val sink = NyxoCore.MasterKeySink { hex ->
                keyStore.importMasterKeyHex(sinkScopeKey, hex)
            }
            var raw = ""
            var version = 0L
            try {
                synchronized(scopeIoLock) {
                    if (generation != scopeGeneration || !started || handle != current ||
                        scopeUserId == 0L) {
                        return finishVault(
                            false,
                            "This account is not ready for a restore yet. Try again."
                        )
                    }
                    sinkScopeKey = openScopeKey
                    raw = NyxoCore.nativeVaultRestore(current, pass, sink)
                    version = NyxoCore.nativeVaultStatus(current).split('|', limit = 3)
                        .getOrNull(2)?.toLongOrNull() ?: 0L
                }
            } catch (t: Throwable) {
                return finishVault(
                    false,
                    t.message?.takeIf { it.isNotBlank() } ?: "The vault restore failed."
                )
            }
            val (ok, message) = parseOutcome(raw, "The vault restore failed.")
            if (ok) {
                vaultLastSeenVersion = 0L
                vaultStableSamples = 0
                vaultAutoAttemptVersion = 0L
                vaultBackedUpVersion = if (message.contains("warning")) 0L else version
            }
            return finishVault(ok, message)
        } finally {
            releaseVault()
        }
    }

    /**
     * Automatic backup trigger: only when enabled in Settings, a passphrase is
     * set and the signed-in account is synced. Polls the cheap status (one JNI
     * call every ~3 s) and uploads once the metadata version has been stable
     * for ~20 s, so a burst of writes produces one snapshot instead of many.
     */
    private fun maybeAutoBackup() {
        if (!settings.vaultAutoBackup) {
            vaultStableSamples = 0
            return
        }
        if (vaultPassphrase == null || vaultRunning || scopeUserId == 0L) return
        val current = handle
        if (!started || current == 0L) return
        vaultTicks++
        if (vaultTicks % 3 != 0) return
        val parts = NyxoCore.nativeVaultStatus(current).split('|', limit = 3)
        if (parts.size < 3) return
        val userId = parts[0].toLongOrNull() ?: 0L
        val ready = parts[1] == "1"
        val version = parts[2].toLongOrNull() ?: 0L
        if (!ready || userId != scopeUserId) return
        if (version != vaultLastSeenVersion) {
            vaultLastSeenVersion = version
            vaultStableSamples = 0
            return
        }
        if (vaultStableSamples < 1000) vaultStableSamples++
        if (version <= vaultBackedUpVersion || version == vaultAutoAttemptVersion) return
        if (vaultStableSamples < 7) return

        val pass = vaultPassphrase ?: return
        if (!claimVault()) return
        vaultAutoAttemptVersion = version
        vaultLastOk = true
        vaultMessage = "Automatically backing up the encrypted index to Telegram..."
        val generation = scopeGeneration
        val accountAtStart = userId
        Thread({
            var ok = false
            var message: String
            try {
                val raw = synchronized(scopeIoLock) {
                    if (generation != scopeGeneration || !started || handle != current) {
                        ""
                    } else {
                        NyxoCore.nativeVaultBackup(current, pass)
                    }
                }
                if (raw.isEmpty()) {
                    ok = false
                    message = "The signed-in account changed before the automatic backup started."
                } else {
                    val parsed = parseOutcome(raw, "The automatic vault backup failed.")
                    ok = parsed.first
                    message = parsed.second
                }
            } catch (t: Throwable) {
                message = t.message?.takeIf { it.isNotBlank() }
                    ?: "The automatic vault backup failed."
            }
            if (generation == scopeGeneration && scopeUserId == accountAtStart) {
                vaultLastOk = ok
                vaultMessage = message
                if (ok) vaultBackedUpVersion = version
            }
            releaseVault()
        }, "nyxo-vault-auto").start()
    }

    data class VaultOutcome(val ok: Boolean, val message: String)

    private companion object {
        /** Matches nyxo::kMaxVirtualCapacity (nyxo/version.h) and kVirtualCapacity in nyxo_jni.cpp. */
        const val FALLBACK_VIRTUAL_CAPACITY = 1_000_000_000_000_000L
    }
}
