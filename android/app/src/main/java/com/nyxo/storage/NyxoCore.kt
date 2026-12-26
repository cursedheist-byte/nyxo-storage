package com.nyxo.storage

/**
 * Kotlin face of the native NYXO core.
 *
 * Every function here is implemented in `src/main/cpp/nyxo_jni.cpp`, which
 * drives the *same* C++ storage engine, metadata store and TDLib client that
 * the Windows application runs. Nothing is reimplemented in Kotlin, so sealing,
 * block layout, recovery, retry and flood handling behave identically on both
 * platforms.
 *
 * All native entry points are failure-safe: they return null / false / -1 and
 * record a message readable through [nativeLastError] instead of throwing
 * across the JNI boundary, so a bad state can never crash the process.
 */
object NyxoCore {

    /**
     * Non-null when `libnyxo.so` could not be loaded (wrong ABI, damaged
     * install). Captured instead of thrown so a device that cannot load the
     * bridge reports an error on screen instead of dying at launch.
     */
    @Volatile
    var loadError: String? = null
        private set

    init {
        // libnyxo.so is where every external fun below is implemented. Nothing
        // else in the app loads it, and without this call the first native
        // call throws UnsatisfiedLinkError on the "nyxo-start" worker thread,
        // which kills the whole process before the first screen appears.
        try {
            System.loadLibrary("nyxo")
        } catch (error: Throwable) {
            loadError = error.message ?: error.javaClass.name
        }
    }

    /**
     * Progress callback for transfers. Invoked from the engine's own worker
     * thread, so implementations must not touch views directly.
     */
    fun interface ProgressListener {
        fun onProgress(transferred: Long, total: Long, flags: Long)
    }

    // ---- lifecycle --------------------------------------------------------
    external fun nativeCreate(): Long
    external fun nativeDestroy(handle: Long)

    /**
     * Starts the core: opens the metadata database, loads TDLib and begins
     * authorizing. [masterKeyHex] is the 64-character hex master key; without
     * it start() refuses, because every block is encrypted with it.
     */
    external fun nativeStart(
        handle: Long,
        dataDir: String,
        apiId: String,
        apiHash: String,
        masterKeyHex: String,
        deviceModel: String,
        systemVersion: String,
        sessionPassword: String,
        cacheMegabytes: Int,
        uploadConcurrency: Int,
        listener: ProgressListener?
    ): Boolean

    external fun nativeStop(handle: Long)
    external fun nativeLastError(handle: Long): String

    /** One-line diagnostic: core, capacity, AES-GCM, SHA-256 and TDLib status. */
    external fun nativeSelfCheck(): String

    // ---- Telegram authorization ------------------------------------------
    external fun nativeAuthState(handle: Long): String
    external fun nativeConnectionState(handle: Long): String
    external fun nativeAccount(handle: Long): String

    external fun nativeSubmitPhoneNumber(handle: Long, phone: String): Boolean
    external fun nativeSubmitCode(handle: Long, code: String): Boolean
    external fun nativeSubmitPassword(handle: Long, password: String): Boolean
    external fun nativeRegisterUser(handle: Long, firstName: String, lastName: String): Boolean
    external fun nativeSubmitEmail(handle: Long, email: String): Boolean
    external fun nativeSubmitEmailCode(handle: Long, code: String): Boolean
    external fun nativeResendCode(handle: Long): Boolean
    external fun nativeRequestQrLogin(handle: Long)
    external fun nativeQrLink(handle: Long): String
    external fun nativeLogOut(handle: Long)

    // ---- volume -----------------------------------------------------------
    /** Virtual capacity in bytes: one petabyte, exposed as the provider volume. */
    external fun nativeVirtualCapacity(): Long

    /**
     * Whether "Mount device" can succeed, and why not when it cannot.
     * Returns "ready|capacity|synced|pending" or "reason|explanation", with
     * reason one of error/not_running/not_authorized/not_ready. The check runs
     * natively because the engine and backend are the only things that know.
     */
    external fun nativeMountReadiness(handle: Long): String

    external fun nativeCreateFile(handle: Long, parentId: Long, name: String): Long
    external fun nativeCreateDirectory(handle: Long, parentId: Long, name: String): Long

    /** Returns bytes accepted, or -1 on failure. */
    external fun nativeWrite(handle: Long, nodeId: Long, offset: Long, data: ByteArray, length: Int): Int

    /** Returns bytes read (0 at end of file), or -1 on failure. */
    external fun nativeRead(handle: Long, nodeId: Long, offset: Long, out: ByteArray, length: Int): Int

    external fun nativeSeal(handle: Long, nodeId: Long): Boolean
    external fun nativeSetEndOfFile(handle: Long, nodeId: Long, size: Long): Boolean
    external fun nativeTruncateForOverwrite(handle: Long, nodeId: Long, size: Long): Boolean
    external fun nativeWaitForSync(handle: Long, nodeId: Long, timeoutMs: Long): Boolean
    external fun nativeRemove(handle: Long, nodeId: Long, recursive: Boolean): Boolean
    external fun nativeRecover(handle: Long): Int
    external fun nativeRetryFailed(handle: Long): Int

    /** "pending|synced|queued|active|cache|hits|misses|error" */
    external fun nativeStats(handle: Long): String

    /** One entry per line: `id\tparentId\tisDir\tstate\tsize\tname`. */
    external fun nativeListDirectory(handle: Long, parentId: Long): String

    /** "id|parentId|isDir|state|size|name" or "" when absent. */
    external fun nativeStat(handle: Long, nodeId: Long): String

    // ---- convenience ------------------------------------------------------

    /** Parsed form of [nativeListDirectory]. */
    data class Entry(
        val id: Long,
        val parentId: Long,
        val isDirectory: Boolean,
        val state: String,
        val size: Long,
        val name: String
    )

    fun listDirectory(handle: Long, parentId: Long): List<Entry> {
        val raw = nativeListDirectory(handle, parentId)
        if (raw.isEmpty()) return emptyList()
        return raw.lineSequence().filter { it.isNotEmpty() }.mapNotNull { line ->
            val parts = line.split('\t')
            if (parts.size < 6) return@mapNotNull null
            Entry(
                id = parts[0].toLongOrNull() ?: return@mapNotNull null,
                parentId = parts[1].toLongOrNull() ?: 0L,
                isDirectory = parts[2] == "1",
                state = parts[3],
                size = parts[4].toLongOrNull() ?: 0L,
                name = parts.drop(5).joinToString("\t")
            )
        }.toList()
    }

    /** Parsed form of [nativeStats]. */
    data class Stats(
        val pendingBytes: Long,
        val syncedBytes: Long,
        val queuedSegments: Long,
        val activeUploads: Long,
        val cacheBytes: Long,
        val cacheHits: Long,
        val cacheMisses: Long,
        val uploadError: String
    )

    fun stats(handle: Long): Stats {
        val parts = nativeStats(handle).split('|', limit = 8)
        fun at(index: Int): Long = parts.getOrNull(index)?.toLongOrNull() ?: 0L
        return Stats(
            pendingBytes = at(0),
            syncedBytes = at(1),
            queuedSegments = at(2),
            activeUploads = at(3),
            cacheBytes = at(4),
            cacheHits = at(5),
            cacheMisses = at(6),
            uploadError = parts.getOrNull(7).orEmpty()
        )
    }

    /** Parsed form of [nativeStat]. */
    fun stat(handle: Long, nodeId: Long): Entry? {
        val parts = nativeStat(handle, nodeId).split('|', limit = 6)
        if (parts.size < 6) return null
        return Entry(
            id = parts[0].toLongOrNull() ?: return null,
            parentId = parts[1].toLongOrNull() ?: 0L,
            isDirectory = parts[2] == "1",
            state = parts[3],
            size = parts[4].toLongOrNull() ?: 0L,
            name = parts[5]
        )
    }
}
