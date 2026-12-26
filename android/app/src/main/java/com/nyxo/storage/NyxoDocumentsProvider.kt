package com.nyxo.storage

import android.content.Context
import android.database.Cursor
import android.database.MatrixCursor
import android.os.CancellationSignal
import android.os.ParcelFileDescriptor
import android.provider.DocumentsContract
import android.provider.DocumentsProvider
import java.io.FileNotFoundException
import java.io.IOException

/**
 * Exposes the NYXO volume to the rest of Android as a documents root.
 *
 * This is the Android equivalent of the desktop's mounted drive letter. WinFsp
 * gives Windows a filesystem at N:; Android has no writable kernel mount for an
 * app, so the supported mechanism is a DocumentsProvider, which exposes the
 * volume to the system picker and file managers that browse document
 * providers. The 1 PB capacity is reported as the root's total size and free
 * space.
 *
 * Every operation goes to the same native engine the desktop uses, so a file
 * saved here is sealed, chunked, uploaded and recoverable identically.
 *
 * Reads and writes are streamed through a pipe pair rather than buffered: a
 * viewer reading a 2 GB video causes the engine to fetch and decrypt only the
 * blocks actually consumed.
 */
class NyxoDocumentsProvider : DocumentsProvider() {

    companion object {
        const val AUTHORITY = "com.nyxo.storage.documents"
        const val ROOT_ID = "nyxo-root"

        /** The metadata store's root directory id (nyxo::metadata::kRootId). */
        const val ROOT_DOCUMENT_NODE = 1L

        /**
         * `DocumentsContract.Root.FLAG_REMOVABLE_SD` (1 << 18).
         *
         * Hidden from the public SDK. AOSP DocumentsUI's RootInfo.isSd() reads
         * the bit from the roots cursor, maps it to TYPE_SD and shows the root
         * among storage devices with the system SD-card icon. Files by Google
         * does not use it: its All storage cards come only from StorageManager
         * volumes, and every third-party provider is listed under Other
         * storage. Kept so AOSP-based file managers can place the volume
         * alongside Internal storage and real SD cards.
         */
        private const val ROOT_FLAG_REMOVABLE_SD = 1 shl 18

        /** ID encoding for a metadata node: "nyxo:<decimal id>". */
        private const val ID_PREFIX = "nyxo:"

        fun documentIdFor(nodeId: Long): String = "$ID_PREFIX$nodeId"

        fun nodeIdFor(documentId: String): Long? =
            documentId.removePrefix(ID_PREFIX).toLongOrNull()

        /** Tells the system the root list changed. */
        fun notifyRootsChanged(context: Context) {
            context.contentResolver.notifyChange(
                DocumentsContract.buildRootsUri(AUTHORITY), null
            )
        }

        /** Tells the system one folder's contents changed. */
        fun notifyChildrenChanged(context: Context, parentNodeId: Long) {
            context.contentResolver.notifyChange(
                DocumentsContract.buildChildDocumentsUri(AUTHORITY, documentIdFor(parentNodeId)),
                null
            )
        }
    }

    private val session: NyxoSession?
        get() = (context?.applicationContext as? NyxoApplication)?.session

    /**
     * Canonical column order, used for every cursor this provider returns.
     *
     * Rows are filled positionally against these lists rather than against the
     * caller's projection. Files, the system picker and third-party apps each
     * request a different subset of columns; filling a MatrixCursor that was
     * constructed from the projection by column *name* throws
     * IllegalArgumentException as soon as one requested column is absent, which
     * would crash inside another app's file chooser. Returning the canonical
     * columns and letting the consumer select what it asked for is what the
     * DocumentsProvider contract allows.
     */
    private val rootColumns = arrayOf(
        DocumentsContract.Root.COLUMN_ROOT_ID,
        DocumentsContract.Root.COLUMN_DOCUMENT_ID,
        DocumentsContract.Root.COLUMN_TITLE,
        DocumentsContract.Root.COLUMN_SUMMARY,
        DocumentsContract.Root.COLUMN_ICON,
        DocumentsContract.Root.COLUMN_FLAGS,
        DocumentsContract.Root.COLUMN_AVAILABLE_BYTES,
        DocumentsContract.Root.COLUMN_CAPACITY_BYTES,
        DocumentsContract.Root.COLUMN_MIME_TYPES
    )

    private val documentColumns = arrayOf(
        DocumentsContract.Document.COLUMN_DOCUMENT_ID,
        DocumentsContract.Document.COLUMN_DISPLAY_NAME,
        DocumentsContract.Document.COLUMN_MIME_TYPE,
        DocumentsContract.Document.COLUMN_SIZE,
        DocumentsContract.Document.COLUMN_LAST_MODIFIED,
        DocumentsContract.Document.COLUMN_FLAGS
    )

    override fun onCreate(): Boolean = true

    // ---- roots -------------------------------------------------------------

    override fun queryRoots(projection: Array<out String>?): Cursor {
        val result = MatrixCursor(rootColumns)
        val active = session
        val capacity = NyxoCore.nativeVirtualCapacity()

        // Free space is the advertised capacity minus what is already stored.
        // Reporting the full petabyte while the account is not connected would
        // be a figure the file manager shows the user as real.
        var available: Long? = null
        if (active != null && active.isRunning && active.authorized()) {
            val stats = NyxoCore.stats(active.nativeHandle)
            val used = stats.syncedBytes + stats.pendingBytes
            available = (capacity - used).coerceAtLeast(0L)
        }

        result.newRow().apply {
            add(ROOT_ID)                                          // ROOT_ID
            add(documentIdFor(ROOT_DOCUMENT_NODE))                // DOCUMENT_ID
            add("NYXO STORAGE")                                   // TITLE
            add(                                                  // SUMMARY
                // Format.capacity, not Format.bytes: bytes() is binary so it
                // would render this decimal petabyte as "909.49 TiB" and
                // contradict the "1 PB" the app's own dashboard shows.
                if (active?.authorized() == true) "${Format.capacity(capacity)} on Telegram"
                else "Connect Telegram in the NYXO STORAGE app"
            )
            add(android.R.drawable.ic_menu_upload)                // ICON
            add(                                                  // FLAGS
                DocumentsContract.Root.FLAG_SUPPORTS_CREATE or
                    DocumentsContract.Root.FLAG_SUPPORTS_IS_CHILD or
                    ROOT_FLAG_REMOVABLE_SD
            )
            add(available)                                        // AVAILABLE_BYTES
            add(capacity)                                         // CAPACITY_BYTES
            add("*/*")                                            // MIME_TYPES
        }
        return result
    }

    // ---- documents ---------------------------------------------------------

    override fun queryDocument(documentId: String, projection: Array<out String>?): Cursor {
        val result = MatrixCursor(documentColumns)
        val id = nodeIdFor(documentId)
            ?: throw FileNotFoundException("unknown document $documentId")
        if (id == ROOT_DOCUMENT_NODE) {
            addRootRow(result)
            return result
        }
        val active = session ?: throw FileNotFoundException("the core is not running")
        if (!active.isRunning) throw FileNotFoundException("the core is not running")

        val node = NyxoCore.stat(active.nativeHandle, id)
            ?: throw FileNotFoundException("no such document")
        addNodeRow(result, documentId, node)
        return result
    }

    override fun queryChildDocuments(
        parentDocumentId: String,
        projection: Array<out String>?,
        sortOrder: String?
    ): Cursor {
        val result = MatrixCursor(documentColumns)
        val parentId = nodeIdFor(parentDocumentId)
            ?: throw FileNotFoundException("unknown parent $parentDocumentId")
        val active = session ?: throw FileNotFoundException("the core is not running")
        if (!active.isRunning) throw FileNotFoundException("the core is not running")

        // Folders first, then files, each alphabetical: the order the desktop
        // browser shows, so both platforms read the same.
        val entries = NyxoCore.listDirectory(active.nativeHandle, parentId)
            .sortedWith(
                compareByDescending<NyxoCore.Entry> { it.isDirectory }
                    .thenBy { it.name.lowercase() }
            )
        for (entry in entries) {
            addNodeRow(result, documentIdFor(entry.id), entry)
        }
        return result
    }

    override fun isChildDocument(parentDocumentId: String, documentId: String): Boolean {
        val parentId = nodeIdFor(parentDocumentId) ?: return false
        val childId = nodeIdFor(documentId) ?: return false
        if (parentId == childId) return false
        val active = session ?: return false
        if (!active.isRunning) return false

        // Walk up from the document being tested, checking each ancestor. Every
        // step must resolve: a missing node means the chain is broken, and
        // guessing "true" would let another app file documents under a root
        // they do not belong to.
        var current = childId
        var guard = 0
        while (current != ROOT_DOCUMENT_NODE && guard++ < 4096) {
            val node = NyxoCore.stat(active.nativeHandle, current) ?: return false
            if (node.parentId == parentId) return true
            if (node.parentId == current) return false // corrupt parent link
            current = node.parentId
        }
        // Reached the root without matching: only the root contains it.
        return parentId == ROOT_DOCUMENT_NODE
    }

    override fun createDocument(
        parentDocumentId: String,
        mimeType: String,
        displayName: String
    ): String {
        val parentId = nodeIdFor(parentDocumentId)
            ?: throw FileNotFoundException("unknown parent $parentDocumentId")
        val active = session ?: throw FileNotFoundException("the core is not running")
        if (!active.isRunning) throw IOException("the storage engine is not running")

        val id = if (mimeType == DocumentsContract.Document.MIME_TYPE_DIR) {
            NyxoCore.nativeCreateDirectory(active.nativeHandle, parentId, displayName)
        } else {
            NyxoCore.nativeCreateFile(active.nativeHandle, parentId, displayName)
        }
        if (id < 0) throw IOException(NyxoCore.nativeLastError(active.nativeHandle))
        requireNotNull(context).let { notifyChildrenChanged(it, parentId) }
        return documentIdFor(id)
    }

    override fun deleteDocument(documentId: String) {
        val id = nodeIdFor(documentId) ?: throw FileNotFoundException("unknown document")
        if (id == ROOT_DOCUMENT_NODE) throw IOException("the volume root cannot be deleted")
        val active = session ?: throw FileNotFoundException("the core is not running")
        if (!active.isRunning) throw IOException("the storage engine is not running")

        val parent = NyxoCore.stat(active.nativeHandle, id)?.parentId
        if (!NyxoCore.nativeRemove(active.nativeHandle, id, true)) {
            throw IOException(NyxoCore.nativeLastError(active.nativeHandle))
        }
        if (parent != null) {
            requireNotNull(context).let { notifyChildrenChanged(it, parent) }
        }
    }

    // ---- streaming I/O -----------------------------------------------------

    override fun openDocument(
        documentId: String,
        mode: String,
        signal: CancellationSignal?
    ): ParcelFileDescriptor {
        val id = nodeIdFor(documentId) ?: throw FileNotFoundException("unknown document")
        val active = session ?: throw FileNotFoundException("the core is not running")
        if (!active.isRunning) throw FileNotFoundException("the core is not running")

        val node = NyxoCore.stat(active.nativeHandle, id)
            ?: throw FileNotFoundException("no such document")
        if (node.isDirectory) throw FileNotFoundException("that is a folder, not a file")

        return when (mode) {
            "r" -> openForRead(active, id)
            // "w" and "wt" are create-or-truncate, so the previous content must
            // be discarded before the first byte arrives. Without this, saving a
            // shorter file over a longer one leaves the old tail behind.
            "w", "wt" -> openForWrite(active, id, node, truncate = true)
            // "wa" appends: keep what is there and continue at the end.
            "wa" -> openForWrite(active, id, node, truncate = false)
            else -> throw FileNotFoundException("unsupported mode $mode")
        }
    }

    /**
     * Read mode: a pipe fed by a worker that pulls blocks from the engine, so
     * the consumer sees a normal file descriptor and memory stays flat.
     */
    private fun openForRead(active: NyxoSession, nodeId: Long): ParcelFileDescriptor {
        val pipe = ParcelFileDescriptor.createReliablePipe()
        val readEnd = pipe[0]
        val writeEnd = pipe[1]
        val handle = active.nativeHandle

        Thread({
            // One buffer sized to the block granularity: a 2 GB video then costs
            // 4 MB rather than 2 GB, and a small file does not allocate 4 MB for
            // a few hundred bytes.
            val buffer = ByteArray(4 * 1024 * 1024)
            var offset = 0L
            var failed: String? = null
            try {
                java.io.FileOutputStream(writeEnd.fileDescriptor).use { out ->
                    while (true) {
                        val count =
                            NyxoCore.nativeRead(handle, nodeId, offset, buffer, buffer.size)
                        // A negative count is a real read failure (a block that
                        // failed its integrity check, or a transport error), not
                        // the end of the file. Breaking here would hand the
                        // consumer a silently truncated file; close the pipe
                        // with the error instead, so the reader sees an I/O
                        // failure and does not treat half a file as the whole.
                        if (count < 0) {
                            failed = NyxoCore.nativeLastError(handle)
                                .ifEmpty { "the file could not be read" }
                            break
                        }
                        if (count == 0) break
                        out.write(buffer, 0, count)
                        offset += count
                    }
                }
            } catch (_: Exception) {
                // The consumer closed early (video seek, preview cancel) or the
                // pipe broke. Not worth reporting: nobody is reading any more.
            } finally {
                try {
                    if (failed != null) {
                        writeEnd.closeWithError(failed)
                    } else {
                        writeEnd.close()
                    }
                } catch (_: IOException) {
                }
            }
        }, "nyxo-provider-read-$nodeId").start()

        return readEnd
    }

    /**
     * Write mode: bytes from the pipe are appended to the node, then the file
     * is sealed so the engine starts uploading. Sealing here rather than on a
     * timer is what makes a save in another app durable immediately.
     */
    private fun openForWrite(
        active: NyxoSession,
        nodeId: Long,
        node: NyxoCore.Entry,
        truncate: Boolean
    ): ParcelFileDescriptor {
        val pipe = ParcelFileDescriptor.createReliablePipe()
        val readEnd = pipe[0]
        val writeEnd = pipe[1]
        val handle = active.nativeHandle

        Thread({
            val buffer = ByteArray(4 * 1024 * 1024)
            var offset = 0L
            var failure: String? = null
            try {
                if (truncate) {
                    // Discards the old segments so a shorter rewrite cannot
                    // leave a stale tail, and accepts an already-Synced node.
                    if (!NyxoCore.nativeTruncateForOverwrite(handle, nodeId, 0L)) {
                        throw IOException(NyxoCore.nativeLastError(handle))
                    }
                } else {
                    offset = node.size
                }
                java.io.FileInputStream(readEnd.fileDescriptor).use { input ->
                    while (true) {
                        val count = input.read(buffer)
                        if (count <= 0) break
                        if (NyxoCore.nativeWrite(handle, nodeId, offset, buffer, count) < 0) {
                            // Stop at the first failed write. Sealing after a
                            // short write would mark a truncated file as
                            // complete, which is worse than failing: the caller
                            // would believe it saved the whole thing.
                            failure = NyxoCore.nativeLastError(handle)
                                .ifEmpty { "the file could not be written" }
                            break
                        }
                        offset += count
                    }
                }
                if (failure == null) {
                    if (!NyxoCore.nativeSeal(handle, nodeId)) {
                        failure = NyxoCore.nativeLastError(handle)
                            .ifEmpty { "the file could not be sealed" }
                    }
                }
            } catch (e: Exception) {
                failure = e.message ?: "the file could not be written"
            } catch (e: OutOfMemoryError) {
                failure = "the file is too large to buffer"
            } finally {
                try {
                    if (failure != null) readEnd.closeWithError(failure) else readEnd.close()
                } catch (_: IOException) {
                }
                val ctx = context
                if (ctx != null) {
                    // The parent's listing shows the new size/state either way.
                    notifyChildrenChanged(ctx, node.parentId)
                    // A write failure is only visible to the app that was
                    // writing if the pipe is closed with the error; a caller
                    // that ignored it would otherwise see a successful save.
                    if (failure != null) {
                        android.util.Log.e("NyxoProvider", "write failed: $failure")
                    }
                }
            }
        }, "nyxo-provider-write-$nodeId").start()

        return writeEnd
    }

    // ---- helpers -----------------------------------------------------------

    /** One row in [documentColumns] order. */
    private fun addNodeRow(cursor: MatrixCursor, documentId: String, node: NyxoCore.Entry) {
        cursor.newRow().apply {
            add(documentId)                                       // DOCUMENT_ID
            add(node.name)                                        // DISPLAY_NAME
            add(                                                  // MIME_TYPE
                if (node.isDirectory) DocumentsContract.Document.MIME_TYPE_DIR
                else mimeTypeFor(node.name)
            )
            add(if (node.isDirectory) 0L else node.size)          // SIZE
            add(System.currentTimeMillis())                       // LAST_MODIFIED
            add(                                                  // FLAGS
                if (node.isDirectory) {
                    DocumentsContract.Document.FLAG_DIR_SUPPORTS_CREATE or
                        DocumentsContract.Document.FLAG_SUPPORTS_DELETE
                } else {
                    DocumentsContract.Document.FLAG_SUPPORTS_WRITE or
                        DocumentsContract.Document.FLAG_SUPPORTS_DELETE
                }
            )
        }
    }

    /** The volume's own root folder: a directory the user can create into. */
    private fun addRootRow(cursor: MatrixCursor) {
        cursor.newRow().apply {
            add(documentIdFor(ROOT_DOCUMENT_NODE))
            add("NYXO STORAGE")
            add(DocumentsContract.Document.MIME_TYPE_DIR)
            add(0L)
            add(System.currentTimeMillis())
            add(
                DocumentsContract.Document.FLAG_DIR_SUPPORTS_CREATE or
                    DocumentsContract.Document.FLAG_SUPPORTS_DELETE
            )
        }
    }

    /**
     * A best-effort MIME type from the extension. Android uses this to pick a
     * viewer; an unknown extension is a plain binary stream rather than a
     * wrong guess.
     */
    private fun mimeTypeFor(name: String): String {
        val extension = name.substringAfterLast('.', "").lowercase()
        if (extension.isEmpty()) return "application/octet-stream"
        return android.webkit.MimeTypeMap.getSingleton()
            .getMimeTypeFromExtension(extension) ?: "application/octet-stream"
    }
}
