package com.nyxo.storage

import java.io.File

/**
 * Owns the native handle for the whole process lifetime.
 *
 * A single handle means one TDLib session, one SQLite connection and one set of
 * worker threads, exactly like the desktop's single-process design. Screens read
 * from it rather than each starting their own engine, which would corrupt the
 * SQLite file and open a second Telegram session.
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

    /** Last error text for the UI. Set by start() and by native failures. */
    @Volatile
    var lastError: String = ""
        private set

    /** True once the core accepted start(); does not mean authorized. */
    val isRunning: Boolean get() = started && handle != 0L

    val nativeHandle: Long get() = handle

    /** Telegram application credentials were supplied at build time. */
    val hasCredentials: Boolean get() = apiId.isNotEmpty() && apiHash.isNotEmpty()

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

        if (handle == 0L) {
            handle = NyxoCore.nativeCreate()
            if (handle == 0L) {
                lastError = "The native core could not be created (out of memory)."
                return false
            }
        }

        val ok = try {
            NyxoCore.nativeStart(
                handle,
                dataDir.absolutePath,
                apiId,
                apiHash,
                keyStore.masterKeyHex(),
                android.os.Build.MODEL ?: "Android",
                "Android ${android.os.Build.VERSION.RELEASE}",
                "",
                settings.cacheMegabytes,
                settings.uploadConcurrency,
                null
            )
        } catch (e: Throwable) {
            lastError = e.message ?: "The core could not be started."
            false
        }

        if (!ok) {
            lastError = NyxoCore.nativeLastError(handle).ifEmpty { "The core failed to start." }
            return false
        }
        started = true
        lastError = ""
        return true
    }

    @Synchronized
    fun stop() {
        if (handle != 0L) {
            NyxoCore.nativeStop(handle)
        }
        started = false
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

    fun refresh() {
        if (!started) return
        val error = NyxoCore.nativeLastError(handle)
        if (error.isNotEmpty()) lastError = error
    }

    fun authState(): String =
        if (!started) "uninitialized" else NyxoCore.nativeAuthState(handle)

    fun connectionState(): String =
        if (!started) "disconnected" else NyxoCore.nativeConnectionState(handle)

    fun account(): String = if (!started) "" else NyxoCore.nativeAccount(handle)

    fun authorized(): Boolean = authState() == "ready"
}
