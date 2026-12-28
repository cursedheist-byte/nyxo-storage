package com.nyxo.storage

import android.content.ActivityNotFoundException
import android.content.Intent
import android.provider.DocumentsContract
import android.view.View
import android.view.ViewGroup
import android.widget.Button
import android.widget.LinearLayout
import android.widget.TextView

/**
 * Home: connection state, account, and the "Mount device" action.
 *
 * This is the Android counterpart of the desktop dashboard. The one deliberate
 * difference is what "mounted" means: on Windows the engine exposes a drive
 * letter through WinFsp, while here the engine exposes the same one-petabyte
 * volume through the app's Storage Access Framework document provider, so the
 * system file picker and file managers can browse it. Both paths use the
 * identical storage engine underneath.
 */
class HomeScreen(activity: MainActivity, session: NyxoSession) :
    MainActivity.Screen(activity, session) {

    override lateinit var view: View

    private val statusBadge: TextView
    private val accountLine: TextView
    private val errorLine: TextView
    private val mountError: TextView
    private val statsLine: TextView
    private val connectButton: Button
    private val mountButton: Button
    private val volumeButton: Button
    private var volumeMounted = false

    /**
     * A failure this screen raised itself (mount, staging, restart).
     *
     * Kept separately from session.lastError because the ticker runs every
     * second: without this, the "clear a stale error once things work" logic
     * would erase a mount failure before the user could finish reading it.
     */
    private var localError: String? = null

    /** Which action the connect button currently performs, to avoid re-binding. */
    private var connectAction: (() -> Unit)? = { activity.push(LoginScreen(activity, session)) }

    /** True when the connect button is bound to sign-out rather than sign-in. */
    private var connectIsSignOut = false

    init {
        val ctx = activity
        val column = NyxoTheme.column(ctx)

        column.addView(NyxoTheme.label(ctx, "NYXO STORAGE", 13f, NyxoTheme.TEXT_SECONDARY, true))

        // Title and status badge stacked, not side by side. The desktop puts
        // them in one row because it opens at 900px wide; a 40sp "Dashboard"
        // plus a "Not signed in" pill does not fit a 360dp phone, and the badge
        // is the part that would be clipped.
        column.addView(NyxoTheme.hero(ctx, "Dashboard"), NyxoTheme.marginParams(
            top = NyxoTheme.dp(ctx, 6)))

        statusBadge = NyxoTheme.label(ctx, "Starting", 12f, NyxoTheme.TEXT_SECONDARY, true).apply {
            setPadding(NyxoTheme.dp(ctx, 14), NyxoTheme.dp(ctx, 6),
                NyxoTheme.dp(ctx, 14), NyxoTheme.dp(ctx, 6))
            background = NyxoTheme.pill(ctx, NyxoTheme.CARD)
        }
        column.addView(statusBadge, NyxoTheme.marginParams(top = NyxoTheme.dp(ctx, 10)))

        // ---- Telegram card -------------------------------------------------
        val telegramCard = NyxoTheme.column(ctx).apply {
            background = NyxoTheme.card(ctx)
            setPadding(NyxoTheme.dp(ctx, 20), NyxoTheme.dp(ctx, 20),
                NyxoTheme.dp(ctx, 20), NyxoTheme.dp(ctx, 20))
            layoutParams = NyxoTheme.marginParams(top = NyxoTheme.dp(ctx, 22))
        }
        telegramCard.addView(NyxoTheme.caption(ctx, "Telegram account"))
        accountLine = NyxoTheme.label(ctx, "Not signed in", 17f, NyxoTheme.TEXT, true).apply {
            layoutParams = NyxoTheme.marginParams(top = NyxoTheme.dp(ctx, 8))
        }
        telegramCard.addView(accountLine)
        errorLine = NyxoTheme.label(ctx, "", 13f, NyxoTheme.DANGER).apply {
            visibility = View.GONE
            layoutParams = NyxoTheme.marginParams(top = NyxoTheme.dp(ctx, 8))
        }
        telegramCard.addView(errorLine)
        connectButton = NyxoTheme.primaryButton(ctx, "Connect Telegram").apply {
            layoutParams = NyxoTheme.marginParams(top = NyxoTheme.dp(ctx, 16))
            // One listener for the screen's lifetime; refresh() swaps the action
            // rather than re-binding the button on every tick.
            setOnClickListener { connectAction?.invoke() }
        }
        telegramCard.addView(connectButton)
        column.addView(telegramCard)

        // ---- Mount card: the 1 PB virtual volume ----------------------------
        val mountCard = NyxoTheme.column(ctx).apply {
            background = NyxoTheme.card(ctx)
            setPadding(NyxoTheme.dp(ctx, 20), NyxoTheme.dp(ctx, 20),
                NyxoTheme.dp(ctx, 20), NyxoTheme.dp(ctx, 20))
            layoutParams = NyxoTheme.marginParams(top = NyxoTheme.dp(ctx, 14))
        }
        mountCard.addView(NyxoTheme.caption(ctx, "Device storage"))
        // "1 PB", exactly as the desktop dashboard reads, with the exact byte
        // count on the line below so the figure is unambiguous either way.
        mountCard.addView(NyxoTheme.metric(ctx, "1 PB").apply {
            layoutParams = NyxoTheme.marginParams(top = NyxoTheme.dp(ctx, 8))
        })
        mountCard.addView(
            NyxoTheme.label(
                ctx,
                Format.capacityExact(session.virtualCapacity()) + " virtual capacity, "
                    + "exposed to Android as a document provider for the system file "
                    + "picker and file managers. Files by Google lists third-party "
                    + "providers under Other storage, not as Internal storage or an "
                    + "SD card. Files upload as you write them and fetch again when "
                    + "read; the capacity is a limit, not reserved space on Telegram.",
                13f, NyxoTheme.TEXT_SECONDARY
            ).apply { layoutParams = NyxoTheme.marginParams(top = NyxoTheme.dp(ctx, 6)) }
        )
        statsLine = NyxoTheme.label(ctx, "", 13f, NyxoTheme.TEXT_SECONDARY).apply {
            layoutParams = NyxoTheme.marginParams(top = NyxoTheme.dp(ctx, 12))
        }
        mountCard.addView(statsLine)

        // Mount failures belong beside the mount button, not under the Telegram
        // account: "the staging directory is not writable" under "Telegram
        // account" reads as a Telegram problem, which it is not.
        mountError = NyxoTheme.label(ctx, "", 13f, NyxoTheme.DANGER).apply {
            visibility = View.GONE
            layoutParams = NyxoTheme.marginParams(top = NyxoTheme.dp(ctx, 10))
        }
        mountCard.addView(mountError)

        mountButton = NyxoTheme.primaryButton(ctx, "Mount device").apply {
            layoutParams = NyxoTheme.marginParams(top = NyxoTheme.dp(ctx, 16))
            setOnClickListener { mount() }
        }
        mountCard.addView(mountButton)

        volumeButton = NyxoTheme.secondaryButton(ctx, "Open in Files").apply {
            visibility = View.GONE
            layoutParams = NyxoTheme.marginParams(top = NyxoTheme.dp(ctx, 10))
            setOnClickListener { openInFiles() }
        }
        mountCard.addView(volumeButton)
        column.addView(mountCard)

        // ---- Settings ------------------------------------------------------
        val settingsButton = NyxoTheme.secondaryButton(ctx, "Settings").apply {
            layoutParams = NyxoTheme.marginParams(top = NyxoTheme.dp(ctx, 14))
            setOnClickListener { activity.push(SettingsScreen(activity, session)) }
        }
        column.addView(settingsButton)

        view = NyxoTheme.wrap(ctx, column)
        refresh()
    }

    /** Root directory id, matching nyxo::metadata::kRootId. */
    private fun rootId(): Long = 1L

    /**
     * Opens the mounted volume in the phone's own document browser instead of
     * the in-app browser. The provider root URI with the root MIME type is the
     * entry point file managers register for ACTION_VIEW. Only a device with no
     * system document browser falls back to the in-app browser, rather than
     * leaving the button dead.
     */
    private fun openInFiles() {
        val intent = Intent(Intent.ACTION_VIEW).apply {
            setDataAndType(
                DocumentsContract.buildRootUri(
                    NyxoDocumentsProvider.AUTHORITY, NyxoDocumentsProvider.ROOT_ID
                ),
                DocumentsContract.Root.MIME_TYPE_ITEM
            )
            addFlags(
                Intent.FLAG_GRANT_READ_URI_PERMISSION or
                    Intent.FLAG_GRANT_WRITE_URI_PERMISSION
            )
        }
        try {
            activity.startActivity(intent)
        } catch (_: ActivityNotFoundException) {
            activity.push(BrowserScreen(activity, session, rootId(), "Device storage"))
        }
    }

    private fun mount() {
        val readiness = session.mountReadiness()
        val parts = readiness.split('|', limit = 2)
        val state = parts.getOrElse(0) { "error" }
        val detail = parts.getOrElse(1) { "" }

        if (state != "ready") {
            showLocalError(detail.ifEmpty { "The device could not be mounted yet." })
            // Every not-ready state offers the action that actually unblocks it,
            // rather than a message with no way forward.
            when (state) {
                // Sign in first. The login screen pops itself once Telegram
                // reports Ready, which brings the user back here to press Mount
                // again - nothing was mounted, so there is nothing to restore.
                "not_authorized" -> activity.push(LoginScreen(activity, session))
                // The backend is missing or still starting: start it, then mount
                // for the user rather than making them press the button twice.
                "not_running" -> retryStart(thenMount = true)
                // The local scope for this account could not be opened: show
                // the real reason rather than the staging-folder hint.
                "error" -> showLocalError(detail.ifEmpty {
                    "The local storage for this account could not be opened."
                })
                // Staging is missing or unwritable. That is a real local
                // failure, so say what to do instead of retrying silently.
                else -> showLocalError(
                    "$detail Open Settings to reset the local staging folder."
                )
            }
            return
        }

        clearLocalError()
        volumeMounted = true
        volumeButton.visibility = View.VISIBLE
        // Make the provider visible to the rest of the system immediately, so
        // file pickers and document browsers see the new root without a reboot.
        // The button's own label and enabled state are owned by refresh().
        NyxoDocumentsProvider.notifyRootsChanged(activity)
        refresh()
    }

    /**
     * Starts the core off the UI thread.
     *
     * [thenMount] continues the Mount the user asked for once the core is up,
     * so a cold start does not need a second press.
     */
    private fun retryStart(thenMount: Boolean = false) {
        Thread({
            val ok = session.start()
            if (!ok) {
                activity.runOnUiThread {
                    showLocalError(
                        session.lastError.ifEmpty { "The core could not be started." }
                    )
                }
                return@Thread
            }
            if (thenMount) {
                // start() is synchronous, but the backend still needs a moment
                // to reach Ready before mount readiness can be satisfied; the
                // mount attempt reports not_running until then, so wait here
                // rather than bouncing the user back to a disabled button.
                for (i in 0 until 60) {
                    if (session.authorized()) break
                    Thread.sleep(500L)
                }
                activity.runOnUiThread { mount() }
            }
        }, "nyxo-retry-start").start()
    }

    // Last values applied to the widgets. refresh() runs once a second from
    // MainActivity; re-assigning unchanged text or rebuilding the badge pill
    // drawable every tick invalidates layout and wakes the UI thread for
    // nothing. Everything is written only when its source value changed.
    private var shownBadgeText: String? = null
    private var shownBadgeConnected: Boolean? = null
    private var shownAccountText: String? = null
    private var shownConnectLabel: String? = null
    private var shownMountEnabled: Boolean? = null
    private var shownMountLabel: String? = null
    private var shownStats: String? = null
    private var shownError: String? = null
    private var refreshCount = 0

    override fun refresh() {
        refreshCount++
        val running = session.isRunning
        val auth = if (running) session.authState() else "uninitialized"
        val authorized = auth == "ready"
        // Connection state only matters (and is only queried) once signed in.
        val connection = if (authorized) session.connectionState().substringBefore('|') else ""
        val connected = running && authorized && connection == "ready"

        val badge = when {
            !running -> "Offline"
            connected -> "Connected"
            authorized -> "Connecting"
            else -> "Not signed in"
        }
        if (shownBadgeText != badge) {
            shownBadgeText = badge
            statusBadge.text = badge
        }
        if (shownBadgeConnected != connected) {
            shownBadgeConnected = connected
            statusBadge.background = NyxoTheme.pill(
                activity, if (connected) NyxoTheme.TEXT else NyxoTheme.CARD
            )
            statusBadge.setTextColor(
                if (connected) NyxoTheme.INVERTED_TEXT else NyxoTheme.TEXT_SECONDARY
            )
        }

        // Re-point the button only when it flips between sign-in and sign-out.
        // Re-binding the listener every tick would replace it 60 times a minute
        // for no reason, and can swallow a press that lands mid-rebind.
        val accountText: String
        val connectLabel: String
        if (authorized) {
            val account = session.account().split('|')
            accountText = account.getOrNull(0).orEmpty().ifEmpty { "Signed in" }
            connectLabel = "Sign out"
        } else {
            accountText = "Not signed in"
            connectLabel = "Connect Telegram"
        }
        if (shownAccountText != accountText) {
            shownAccountText = accountText
            accountLine.text = accountText
        }
        if (shownConnectLabel != connectLabel) {
            shownConnectLabel = connectLabel
            connectButton.text = connectLabel
        }
        if (connectIsSignOut != authorized) {
            connectIsSignOut = authorized
            connectAction = if (authorized) {
                { confirmSignOut() }
            } else {
                { activity.push(LoginScreen(activity, session)) }
            }
        }

        // Mount state is derived from the core every tick rather than trusted
        // to stay true from the one moment Mount was pressed. Being signed out
        // or having the core stop makes the volume unreachable, so the button
        // has to go back to "Mount device" or the user is left with a disabled
        // button and no way to mount again.
        val volumeLive = volumeMounted && running && authorized
        if (volumeMounted && !volumeLive) {
            volumeMounted = false
            volumeButton.visibility = View.GONE
        }
        val mountEnabled = !volumeLive
        if (shownMountEnabled != mountEnabled) {
            shownMountEnabled = mountEnabled
            mountButton.isEnabled = mountEnabled
        }
        val mountLabel = if (volumeLive) "Device mounted" else "Mount device"
        if (shownMountLabel != mountLabel) {
            shownMountLabel = mountLabel
            mountButton.text = mountLabel
        }

        // Byte counters move at upload speed; refreshing them every third tick
        // is plenty and avoids a JNI call plus string work every second.
        if (!running) {
            val text = "The storage engine is not running."
            if (shownStats != text) {
                shownStats = text
                statsLine.text = text
            }
        } else if (refreshCount == 1 || refreshCount % 3 == 0) {
            val stats = NyxoCore.stats(session.nativeHandle)
            val text = "${Format.bytes(stats.syncedBytes)} stored  ·  " +
                "${Format.bytes(stats.pendingBytes)} waiting to upload"
            if (shownStats != text) {
                shownStats = text
                statsLine.text = text
            }
        }

        // Never leave a stale failure on screen once things work. A failure this
        // screen raised is only cleared by an explicit success, so it stays
        // readable until the user acts on it.
        val sessionError = session.lastError
        if (shownError != sessionError) {
            shownError = sessionError
            if (sessionError.isNotEmpty()) {
                errorLine.text = sessionError
                errorLine.visibility = View.VISIBLE
            } else {
                errorLine.visibility = View.GONE
            }
        }
    }

    private fun showLocalError(message: String) {
        localError = message
        mountError.text = message
        mountError.visibility = View.VISIBLE
    }

    private fun clearLocalError() {
        localError = null
        mountError.visibility = View.GONE
    }

    private fun confirmSignOut() {
        val dialog = androidx.appcompat.app.AlertDialog.Builder(activity)
            .setTitle("Sign out of Telegram?")
            .setMessage(
                "Stored files stay in Telegram, but this device will need to sign in again "
                    + "to reach them."
            )
            .setNegativeButton("Cancel", null)
            .setPositiveButton("Sign out") { _, _ ->
                // Order matters: TDLib can only revoke the session while the
                // backend is still alive, so log out first and stop afterwards.
                // Stopping first would leave the account authorized in TDLib's
                // database and the next start would silently sign back in.
                volumeMounted = false
                shownMountEnabled = false
                shownMountLabel = "Signing out…"
                mountButton.isEnabled = false
                mountButton.text = "Signing out…"
                volumeButton.visibility = View.GONE
                Thread({
                    val handle = session.nativeHandle
                    if (handle != 0L) NyxoCore.nativeLogOut(handle)
                    session.stop()
                    session.start()
                    activity.runOnUiThread {
                        mountButton.isEnabled = true
                        mountButton.text = "Mount device"
                        refresh()
                    }
                }, "nyxo-signout").start()
            }
            .create()
        dialog.show()
    }
}
