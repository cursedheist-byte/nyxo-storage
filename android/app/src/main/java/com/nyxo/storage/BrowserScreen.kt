package com.nyxo.storage

import android.view.View
import android.view.ViewGroup
import android.widget.Button
import android.widget.LinearLayout
import android.widget.TextView

/**
 * The mounted volume, navigable like a folder.
 *
 * Every row is a real node in the shared metadata store, so the states shown
 * here (LocalPending, Uploading, Synced, Failed, …) are the engine's own states,
 * not a UI guess. Tapping a directory descends into it; tapping a file exports
 * it, which streams through read() block by block so a large file never has to
 * fit in memory.
 */
class BrowserScreen(
    activity: MainActivity,
    session: NyxoSession,
    private val directoryId: Long,
    private val title: String
) : MainActivity.Screen(activity, session) {

    override lateinit var view: View

    private val list = LinearLayout(activity).apply {
        orientation = LinearLayout.VERTICAL
    }
    private val emptyLine = NyxoTheme.label(
        activity, "This folder is empty.", 14f, NyxoTheme.TEXT_SECONDARY
    )
    private val pathLine = NyxoTheme.label(activity, title, 26f, NyxoTheme.TEXT, true).apply {
        setTextSize(android.util.TypedValue.COMPLEX_UNIT_SP, 26f)
    }

    init {
        val ctx = activity
        val column = NyxoTheme.column(ctx)

        val header = NyxoTheme.row(ctx)
        val back = NyxoTheme.secondaryButton(ctx, "Back").apply {
            setOnClickListener { activity.pop() }
            layoutParams = NyxoTheme.marginParams(right = NyxoTheme.dp(ctx, 12))
        }
        header.addView(back)
        header.addView(pathLine, LinearLayout.LayoutParams(
            0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f
        ))
        column.addView(header)

        column.addView(
            NyxoTheme.label(
                ctx,
                "Files stored in this device. Writes upload to Telegram; reads fetch "
                    + "the blocks on demand. A dot marks files still uploading.",
                13f, NyxoTheme.TEXT_SECONDARY
            ),
            NyxoTheme.marginParams(top = NyxoTheme.dp(ctx, 10))
        )

        val actions = NyxoTheme.row(ctx).apply {
            layoutParams = NyxoTheme.marginParams(top = NyxoTheme.dp(ctx, 16))
        }
        val newFolder = NyxoTheme.secondaryButton(ctx, "New folder").apply {
            layoutParams = NyxoTheme.marginParams(right = NyxoTheme.dp(ctx, 10), width = 0)
            setOnClickListener { createDirectory() }
        }
        actions.addView(newFolder, LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f))
        val refreshButton = NyxoTheme.secondaryButton(ctx, "Refresh").apply {
            setOnClickListener { refresh() }
        }
        actions.addView(refreshButton, LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f))
        column.addView(actions)

        emptyLine.visibility = View.GONE
        column.addView(emptyLine, NyxoTheme.marginParams(top = NyxoTheme.dp(ctx, 18)))

        list.layoutParams = NyxoTheme.marginParams(top = NyxoTheme.dp(ctx, 12))
        column.addView(list)

        view = NyxoTheme.wrap(ctx, column)
        refresh()
    }

    /**
     * Row signatures last rendered.
     *
     * refresh() runs on the activity's one-second ticker. Rebuilding the list
     * unconditionally would recreate every row card each second, which resets
     * the scroll position, drops any pressed state and flickers the whole
     * folder while a file uploads in the background. So the list is repainted
     * only when a row's visible content actually changed.
     */
    private var renderedRows: List<NyxoCore.Entry>? = null

    override fun refresh() {
        if (!session.isRunning) {
            if (renderedRows != null ||
                emptyLine.text != "The storage engine is not running." ||
                emptyLine.visibility != View.VISIBLE
            ) {
                renderedRows = null
                list.removeAllViews()
                emptyLine.text = "The storage engine is not running."
                emptyLine.visibility = View.VISIBLE
            }
            return
        }

        // NyxoCore.Entry is a data class, so comparing the sorted list compares
        // every visible field without building per-row signature strings each
        // tick the way the old List<String> comparison did.
        val entries = NyxoCore.listDirectory(session.nativeHandle, directoryId)
            .sortedWith(compareBy({ !it.isDirectory }, { it.name.lowercase() }))
        if (entries == renderedRows) return
        renderedRows = entries

        list.removeAllViews()
        if (entries.isEmpty()) {
            emptyLine.text = "This folder is empty."
            emptyLine.visibility = View.VISIBLE
        } else {
            emptyLine.visibility = View.GONE
        }

        for (entry in entries) {
            list.addView(row(entry))
        }
    }

    private fun row(entry: NyxoCore.Entry): View {
        val ctx = activity
        val card = NyxoTheme.column(ctx).apply {
            background = NyxoTheme.card(ctx, NyxoTheme.CARD_ALT, radius = 12)
            setPadding(NyxoTheme.dp(ctx, 16), NyxoTheme.dp(ctx, 14),
                NyxoTheme.dp(ctx, 16), NyxoTheme.dp(ctx, 14))
            layoutParams = NyxoTheme.marginParams(bottom = NyxoTheme.dp(ctx, 8))
        }

        val top = NyxoTheme.row(ctx)
        val icon = if (entry.isDirectory) "📁" else "📄"
        top.addView(NyxoTheme.label(ctx, "$icon  ${entry.name}", 15f, NyxoTheme.TEXT, true),
            LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f))
        top.addView(NyxoTheme.label(ctx, if (entry.isDirectory) "" else Format.bytes(entry.size),
            13f, NyxoTheme.TEXT_SECONDARY))
        card.addView(top)

        card.addView(
            NyxoTheme.label(ctx, stateLabel(entry.state), 12f, stateColor(entry.state))
        )

        card.setOnClickListener {
            if (entry.isDirectory) {
                activity.push(BrowserScreen(activity, session, entry.id, entry.name))
            } else {
                export(entry)
            }
        }
        card.setOnLongClickListener {
            confirmRemove(entry)
            true
        }
        return card
    }

    /** Human wording for the engine's states, matching the desktop's labels. */
    private fun stateLabel(state: String): String = when (state) {
        "local_pending", "LocalPending" -> "Waiting to upload"
        "uploading", "Uploading" -> "Uploading…"
        "synced", "Synced" -> "Saved to Telegram"
        "downloading", "Downloading" -> "Fetching…"
        "cached", "Cached" -> "Cached on this device"
        "failed", "Failed" -> "Upload failed — retry from Settings"
        "recovery_required", "RecoveryRequired" -> "Interrupted — recover from Settings"
        else -> state
    }

    private fun stateColor(state: String): Int = when (state) {
        "synced", "Synced" -> NyxoTheme.SUCCESS
        "failed", "Failed", "recovery_required", "RecoveryRequired" -> NyxoTheme.DANGER
        else -> NyxoTheme.TEXT_SECONDARY
    }

    private fun createDirectory() {
        val input = NyxoTheme.field(activity, "Folder name")
        val dialog = androidx.appcompat.app.AlertDialog.Builder(activity)
            .setTitle("New folder")
            .setView(input)
            .setNegativeButton("Cancel", null)
            .setPositiveButton("Create") { _, _ ->
                val name = input.text.toString().trim()
                if (name.isEmpty()) return@setPositiveButton
                Thread({
                    val id = NyxoCore.nativeCreateDirectory(
                        session.nativeHandle, directoryId, name
                    )
                    activity.runOnUiThread {
                        if (id < 0) {
                            showError(NyxoCore.nativeLastError(session.nativeHandle))
                        } else {
                            // Tell the system provider too, so a folder made
                            // here shows up in Files without reopening it.
                            NyxoDocumentsProvider.notifyChildrenChanged(activity, directoryId)
                            refresh()
                        }
                    }
                }, "nyxo-mkdir").start()
            }
            .create()
        dialog.show()
    }

    private fun confirmRemove(entry: NyxoCore.Entry) {
        androidx.appcompat.app.AlertDialog.Builder(activity)
            .setTitle("Delete \"${entry.name}\"?")
            .setMessage(
                "The file is removed from this device and its Telegram messages are "
                    + "deleted. This cannot be undone."
            )
            .setNegativeButton("Cancel", null)
            .setPositiveButton("Delete") { _, _ ->
                Thread({
                    val ok = NyxoCore.nativeRemove(session.nativeHandle, entry.id, entry.isDirectory)
                    activity.runOnUiThread {
                        if (!ok) {
                            showError(NyxoCore.nativeLastError(session.nativeHandle))
                        } else {
                            NyxoDocumentsProvider.notifyChildrenChanged(activity, directoryId)
                            refresh()
                        }
                    }
                }, "nyxo-rm").start()
            }
            .create()
            .show()
    }

    /**
     * Streams a file out through the system picker.
     *
     * The block-by-block loop is what keeps a 2 GB file a 4 MB memory cost: the
     * engine fetches and decrypts each block as the copy reaches it.
     */
    private fun export(entry: NyxoCore.Entry) {
        val intent = android.content.Intent(android.content.Intent.ACTION_CREATE_DOCUMENT).apply {
            addCategory(android.content.Intent.CATEGORY_OPENABLE)
            type = "application/octet-stream"
            putExtra(android.content.Intent.EXTRA_TITLE, entry.name)
        }
        pendingExport = entry
        activity.startActivityForResult(intent, REQUEST_EXPORT)
    }

    /** Called by MainActivity when the system picker returns a destination. */
    fun onExportPicked(uri: android.net.Uri?) {
        val entry = pendingExport ?: return
        pendingExport = null
        if (uri == null) return
        Thread({ copyTo(entry, uri) }, "nyxo-export").start()
    }

    private fun copyTo(entry: NyxoCore.Entry, uri: android.net.Uri) {
        val resolver = activity.contentResolver
        val handle = session.nativeHandle
        val buffer = ByteArray(4 * 1024 * 1024)
        var offset = 0L
        var failure: String? = null

        try {
            resolver.openOutputStream(uri, "wt")?.use { out ->
                while (true) {
                    val count = NyxoCore.nativeRead(handle, entry.id, offset, buffer, buffer.size)
                    if (count < 0) {
                        failure = NyxoCore.nativeLastError(handle)
                            .ifEmpty { "The file could not be read." }
                        break
                    }
                    if (count == 0) break
                    out.write(buffer, 0, count)
                    offset += count
                }
            } ?: run { failure = "Android refused to open the destination." }
        } catch (e: Exception) {
            failure = e.message ?: "The copy stopped unexpectedly."
        }

        activity.runOnUiThread {
            if (failure != null) {
                showError(failure ?: "")
            } else {
                android.widget.Toast.makeText(
                    activity, "Saved ${entry.name}", android.widget.Toast.LENGTH_SHORT
                ).show()
            }
        }
    }

    private fun showError(message: String) {
        android.widget.Toast.makeText(activity, message, android.widget.Toast.LENGTH_LONG).show()
    }

    companion object {
        const val REQUEST_EXPORT = 0x4e59

        /** The entry awaiting a picker result. Exactly one export at a time. */
        private var pendingExport: NyxoCore.Entry? = null
    }
}
