package com.nyxo.storage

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
 * volume through the app's Storage Access Framework document provider, so other
 * apps still see it as removable storage. Both paths use the identical storage
 * engine underneath.
 */
class HomeScreen(activity: MainActivity, session: NyxoSession) :
    MainActivity.Screen(activity, session) {

    override lateinit var view: View

    private val statusBadge: TextView
    private val accountLine: TextView
    private val errorLine: TextView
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

        val titleRow = NyxoTheme.row(ctx).apply {
            layoutParams = NyxoTheme.marginParams(top = NyxoTheme.dp(ctx, 6))
        }
        titleRow.addView(NyxoTheme.hero(ctx, "Dashboard"), NyxoTheme.marginParams(
            width = 0, height = ViewGroup.LayoutParams.WRAP_CONTENT).also { it.weight = 1f })

        statusBadge = NyxoTheme.label(ctx, "Starting", 12f, NyxoTheme.TEXT_SECONDARY, true).apply {
            setPadding(NyxoTheme.dp(ctx, 14), NyxoTheme.dp(ctx, 6),
                NyxoTheme.dp(ctx, 14), NyxoTheme.dp(ctx, 6))
            background = NyxoTheme.pill(ctx, NyxoTheme.CARD)
        }
        titleRow.addView(statusBadge)
        column.addView(titleRow)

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

        // ---- Mount card: the 1 PB SD-card volume ---------------------------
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
                Format.capacityExact(NyxoCore.nativeVirtualCapacity()) + " virtual capacity, "
                    + "presented to Android as removable SD-card storage. Files are "
                    + "uploaded as you write them and fetched again when read, so the "
                    + "capacity is a limit, not reserved space on Telegram.",
                13f, NyxoTheme.TEXT_SECONDARY
            ).apply { layoutParams = NyxoTheme.marginParams(top = NyxoTheme.dp(ctx, 6)) }
        )
        statsLine = NyxoTheme.label(ctx, "", 13f, NyxoTheme.TEXT_SECONDARY).apply {
            layoutParams = NyxoTheme.marginParams(top = NyxoTheme.dp(ctx, 12))
        }
        mountCard.addView(statsLine)

        mountButton = NyxoTheme.primaryButton(ctx, "Mount device").apply {
            layoutParams = NyxoTheme.marginParams(top = NyxoTheme.dp(ctx, 16))
            setOnClickListener { mount() }
        }
        mountCard.addView(mountButton)

        volumeButton = NyxoTheme.secondaryButton(ctx, "Open device storage").apply {
            visibility = View.GONE
            layoutParams = NyxoTheme.marginParams(top = NyxoTheme.dp(ctx, 10))
            setOnClickListener { activity.push(BrowserScreen(activity, session, rootId(), "Device storage")) }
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

    private fun mount() {
        val readiness = NyxoCore.nativeMountReadiness(session.nativeHandle)
        val parts = readiness.split('|', limit = 2)
        val state = parts.getOrElse(0) { "error" }
        val detail = parts.getOrElse(1) { "" }

        if (state != "ready") {
            showLocalError(detail.ifEmpty { "The device could not be mounted yet." })
            // Every not-ready state offers the action that actually unblocks it,
            // rather than a message with no way forward.
            when (state) {
                // Sign in, then come back to this screen already mounted: the
                // login screen replaces the stack so there is exactly one Home
                // to return to.
                "not_authorized" -> activity.push(LoginScreen(activity, session))
                // The backend is missing or still starting: retry, and let the
                // ticker pick up the mounted state once it succeeds.
                "not_running" -> retryStart()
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
        mountButton.text = "Device mounted"
        mountButton.isEnabled = false
        volumeButton.visibility = View.VISIBLE
        // Make the provider visible to the rest of the system immediately, so
        // the volume appears in Files/Photos without needing a reboot.
        NyxoDocumentsProvider.notifyRootsChanged(activity)
    }

    private fun retryStart() {
        Thread({
            val ok = session.start()
            activity.runOnUiThread {
                if (!ok) {
                    showLocalError(
                        session.lastError.ifEmpty { "The core could not be started." }
                    )
                }
            }
        }, "nyxo-retry-start").start()
    }

    override fun refresh() {
        val auth = session.authState()
        val connection = session.connectionState().substringBefore('|')
        val authorized = auth == "ready"

        statusBadge.text = when {
            !session.isRunning -> "Offline"
            authorized && connection == "ready" -> "Connected"
            authorized -> "Connecting"
            else -> "Not signed in"
        }
        val connected = session.isRunning && authorized && connection == "ready"
        statusBadge.background = NyxoTheme.pill(
            activity, if (connected) NyxoTheme.TEXT else NyxoTheme.CARD
        )
        statusBadge.setTextColor(if (connected) NyxoTheme.INVERTED_TEXT else NyxoTheme.TEXT_SECONDARY)

        // Re-point the button only when it flips between sign-in and sign-out.
        // Re-binding the listener every tick would replace it 60 times a minute
        // for no reason, and can swallow a press that lands mid-rebind.
        if (authorized) {
            val account = session.account().split('|')
            accountLine.text = account.getOrNull(0).orEmpty().ifEmpty { "Signed in" }
            connectButton.text = "Sign out"
        } else {
            accountLine.text = "Not signed in"
            connectButton.text = "Connect Telegram"
        }
        if (connectIsSignOut != authorized) {
            connectIsSignOut = authorized
            connectAction = if (authorized) {
                { confirmSignOut() }
            } else {
                { activity.push(LoginScreen(activity, session)) }
            }
        }

        if (session.isRunning) {
            val stats = NyxoCore.stats(session.nativeHandle)
            statsLine.text = "${Format.bytes(stats.syncedBytes)} stored  ·  " +
                "${Format.bytes(stats.pendingBytes)} waiting to upload"
            if (volumeMounted && stats.pendingBytes == 0L) {
                mountButton.text = "Device mounted"
            }
        } else {
            statsLine.text = "The storage engine is not running."
        }

        // Never leave a stale failure on screen once things work. A failure this
        // screen raised is only cleared by an explicit success, so it stays
        // readable until the user acts on it.
        if (localError == null && session.isRunning && session.lastError.isEmpty()
            && !volumeMounted
        ) {
            errorLine.visibility = View.GONE
        }
    }

    private fun showLocalError(message: String) {
        localError = message
        errorLine.text = message
        errorLine.visibility = View.VISIBLE
    }

    private fun clearLocalError() {
        localError = null
        errorLine.visibility = View.GONE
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
