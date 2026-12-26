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

            val ok = NyxoCore.nativeStart(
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

            if (!ok) {
                lastError = NyxoCore.nativeLastError(handle).ifEmpty { "The core failed to start." }
                return false
            }
            started = true
            lastError = ""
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
            NyxoCore.nativeMountReadiness(current)
        } catch (_: Throwable) {
            "error|The native core could not be loaded."
        }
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

    private companion object {
        /** Matches nyxo::kMaxVirtualCapacity (nyxo/version.h) and kVirtualCapacity in nyxo_jni.cpp. */
        const val FALLBACK_VIRTUAL_CAPACITY = 1_000_000_000_000_000L
    }
}
