package com.nyxo.storage

import android.text.InputType
import android.view.View
import android.view.ViewGroup
import android.widget.CheckBox
import android.widget.EditText
import android.widget.LinearLayout
import android.widget.SeekBar
import android.widget.TextView

/**
 * Settings and diagnostics, one-for-one with the desktop panels:
 * RAM cache size, parallel uploads, recovery, retrying failed uploads, and a
 * self-check that proves the crypto and TDLib paths work.
 *
 * The engine's configuration is fixed at start(), so a change here applies on
 * the next start. The values are persisted in EngineSettings and passed into
 * nativeStart, so "next start" genuinely picks them up; the screen says so
 * rather than pretending the value took effect immediately.
 */
class SettingsScreen(activity: MainActivity, session: NyxoSession) :
    MainActivity.Screen(activity, session) {

    override lateinit var view: View

    private val cacheValue = NyxoTheme.label(activity, "", 14f, NyxoTheme.TEXT, true)
    private val concurrencyValue = NyxoTheme.label(activity, "", 14f, NyxoTheme.TEXT, true)
    private val selfCheckLine = NyxoTheme.label(activity, "", 12f, NyxoTheme.TEXT_SECONDARY)
    private val errorLine = NyxoTheme.label(activity, "", 13f, NyxoTheme.DANGER)

    // ---- vault controls ----------------------------------------------------
    private val vaultState =
        NyxoTheme.label(activity, "Passphrase: not set", 13f, NyxoTheme.TEXT, true)
    private val vaultField: EditText =
        NyxoTheme.field(activity, "Vault passphrase (8+ characters)").apply {
            inputType = InputType.TYPE_CLASS_TEXT or InputType.TYPE_TEXT_VARIATION_PASSWORD
            setSingleLine(true)
        }
    private val vaultSetButton = NyxoTheme.secondaryButton(activity, "Set passphrase")
    private val vaultForgetButton = NyxoTheme.secondaryButton(activity, "Forget passphrase")
    private val vaultBackupButton = NyxoTheme.primaryButton(activity, "Back up now")
    private val vaultRestoreButton = NyxoTheme.secondaryButton(activity, "Restore from Telegram")
    private val vaultAuto = CheckBox(activity)
    private val vaultStatus = NyxoTheme.label(
        activity, "No vault action this session.", 12f, NyxoTheme.TEXT_SECONDARY
    )
    private val vaultError = NyxoTheme.label(activity, "", 13f, NyxoTheme.DANGER)

    init {
        val ctx = activity
        val column = NyxoTheme.column(ctx)
        column.addView(NyxoTheme.hero(ctx, "Settings"))

        // ---- transfer settings --------------------------------------------
        val performance = NyxoTheme.column(ctx).apply {
            background = NyxoTheme.card(ctx)
            setPadding(NyxoTheme.dp(ctx, 20), NyxoTheme.dp(ctx, 20),
                NyxoTheme.dp(ctx, 20), NyxoTheme.dp(ctx, 20))
            layoutParams = NyxoTheme.marginParams(top = NyxoTheme.dp(ctx, 20))
        }
        performance.addView(NyxoTheme.caption(ctx, "Storage engine"))

        val cacheRow = NyxoTheme.row(ctx).apply {
            layoutParams = NyxoTheme.marginParams(top = NyxoTheme.dp(ctx, 12))
        }
        cacheRow.addView(NyxoTheme.label(ctx, "RAM read cache", 14f), LinearLayout.LayoutParams(
            0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f
        ))
        cacheRow.addView(cacheValue)
        performance.addView(cacheRow)

        val cacheBar = SeekBar(ctx).apply {
            max = 7 // 32 MiB doubling to 4096 MiB
            progress = EngineSettings.stepForCacheMb(EngineSettings.DEFAULT_CACHE_MB)
            setOnSeekBarChangeListener(object : SeekBar.OnSeekBarChangeListener {
                override fun onProgressChanged(bar: SeekBar, value: Int, fromUser: Boolean) {
                    if (!settingsLoaded) return
                    cacheMegabytes = EngineSettings.cacheMbForStep(value)
                    engineSettings.cacheMegabytes = cacheMegabytes
                    updateCacheLabel()
                }
                override fun onStartTrackingTouch(bar: SeekBar) = Unit
                override fun onStopTrackingTouch(bar: SeekBar) = Unit
            })
        }
        performance.addView(cacheBar, NyxoTheme.marginParams(top = NyxoTheme.dp(ctx, 4)))

        val concurrencyRow = NyxoTheme.row(ctx).apply {
            layoutParams = NyxoTheme.marginParams(top = NyxoTheme.dp(ctx, 12))
        }
        concurrencyRow.addView(NyxoTheme.label(ctx, "Parallel uploads", 14f), LinearLayout.LayoutParams(
            0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f
        ))
        concurrencyRow.addView(concurrencyValue)
        performance.addView(concurrencyRow)

        val concurrencyBar = SeekBar(ctx).apply {
            max = EngineSettings.MAX_CONCURRENCY - EngineSettings.MIN_CONCURRENCY
            progress = EngineSettings.DEFAULT_CONCURRENCY - EngineSettings.MIN_CONCURRENCY
            setOnSeekBarChangeListener(object : SeekBar.OnSeekBarChangeListener {
                override fun onProgressChanged(bar: SeekBar, value: Int, fromUser: Boolean) {
                    if (!settingsLoaded) return
                    uploadConcurrency = value + EngineSettings.MIN_CONCURRENCY
                    engineSettings.uploadConcurrency = uploadConcurrency
                    updateConcurrencyLabel()
                }
                override fun onStartTrackingTouch(bar: SeekBar) = Unit
                override fun onStopTrackingTouch(bar: SeekBar) = Unit
            })
        }
        performance.addView(concurrencyBar, NyxoTheme.marginParams(top = NyxoTheme.dp(ctx, 4)))

        performance.addView(
            NyxoTheme.label(
                ctx,
                "Changes take effect the next time the engine starts. Upload concurrency "
                    + "above 2 can trip Telegram's flood limits on large saves.",
                12f, NyxoTheme.TEXT_SECONDARY
            ),
            NyxoTheme.marginParams(top = NyxoTheme.dp(ctx, 6))
        )
        column.addView(performance)

        // ---- recovery -----------------------------------------------------
        val recovery = NyxoTheme.column(ctx).apply {
            background = NyxoTheme.card(ctx)
            setPadding(NyxoTheme.dp(ctx, 20), NyxoTheme.dp(ctx, 20),
                NyxoTheme.dp(ctx, 20), NyxoTheme.dp(ctx, 20))
            layoutParams = NyxoTheme.marginParams(top = NyxoTheme.dp(ctx, 14))
        }
        recovery.addView(NyxoTheme.caption(ctx, "Recovery"))

        val recoverButton = NyxoTheme.secondaryButton(ctx, "Recover interrupted uploads").apply {
            layoutParams = NyxoTheme.marginParams(top = NyxoTheme.dp(ctx, 12))
            setOnClickListener {
                run("nyxo-recover", "Recovered") { NyxoCore.nativeRecover(it) }
            }
        }
        recovery.addView(recoverButton)

        val retryButton = NyxoTheme.secondaryButton(ctx, "Retry failed uploads").apply {
            layoutParams = NyxoTheme.marginParams(top = NyxoTheme.dp(ctx, 10))
            setOnClickListener {
                run("nyxo-retry", "Re-queued") { NyxoCore.nativeRetryFailed(it) }
            }
        }
        recovery.addView(retryButton)

        errorLine.visibility = View.GONE
        recovery.addView(errorLine, NyxoTheme.marginParams(top = NyxoTheme.dp(ctx, 10)))
        column.addView(recovery)

        // ---- encrypted vault ------------------------------------------------
        // Makes this account's file index restorable after a fresh install or
        // on another Android phone. The snapshot is sealed with the account
        // master key, which itself is wrapped with a key derived from the
        // passphrase (PBKDF2-HMAC-SHA256, 300 000 rounds) before upload to
        // Telegram Saved Messages. The passphrase stays in memory for this
        // session only and is never written to disk.
        val vault = NyxoTheme.column(ctx).apply {
            background = NyxoTheme.card(ctx)
            setPadding(NyxoTheme.dp(ctx, 20), NyxoTheme.dp(ctx, 20),
                NyxoTheme.dp(ctx, 20), NyxoTheme.dp(ctx, 20))
            layoutParams = NyxoTheme.marginParams(top = NyxoTheme.dp(ctx, 14))
        }
        vault.addView(NyxoTheme.caption(ctx, "Encrypted vault"))
        val vaultHint = NyxoTheme.label(
            ctx,
            "Back up this account's encrypted file index to Telegram Saved Messages so it "
                + "can be restored after signing in again or on another Android device. "
                + "The passphrase is kept in memory for this session only and is never "
                + "stored or sent anywhere except inside the encrypted archive.",
            12f, NyxoTheme.TEXT_SECONDARY
        )
        vault.addView(vaultHint, NyxoTheme.marginParams(top = NyxoTheme.dp(ctx, 10)))
        vault.addView(vaultState, NyxoTheme.marginParams(top = NyxoTheme.dp(ctx, 12)))
        vault.addView(vaultField, NyxoTheme.marginParams(top = NyxoTheme.dp(ctx, 10)))
        vault.addView(vaultSetButton, NyxoTheme.marginParams(top = NyxoTheme.dp(ctx, 10)))
        vault.addView(vaultForgetButton, NyxoTheme.marginParams(top = NyxoTheme.dp(ctx, 8)))
        vault.addView(vaultBackupButton, NyxoTheme.marginParams(top = NyxoTheme.dp(ctx, 12)))
        vault.addView(vaultRestoreButton, NyxoTheme.marginParams(top = NyxoTheme.dp(ctx, 8)))
        vaultAuto.text = "Automatically back up changes while the passphrase is set"
        vaultAuto.setTextColor(NyxoTheme.TEXT)
        vaultAuto.setTextSize(13f)
        vaultAuto.isChecked = session.vaultAutoBackupEnabled()
        vaultAuto.setOnCheckedChangeListener { _, checked ->
            engineSettings.vaultAutoBackup = checked
        }
        vault.addView(vaultAuto, NyxoTheme.marginParams(top = NyxoTheme.dp(ctx, 12)))
        vault.addView(vaultStatus, NyxoTheme.marginParams(top = NyxoTheme.dp(ctx, 10)))
        vaultError.visibility = View.GONE
        vault.addView(vaultError, NyxoTheme.marginParams(top = NyxoTheme.dp(ctx, 8)))
        column.addView(vault)

        vaultSetButton.setOnClickListener {
            val value = vaultField.text.toString()
            val error = session.setVaultPassphrase(value)
            if (error != null) {
                showVaultError(error)
            } else {
                vaultField.setText("")
                clearVaultError()
                refresh()
            }
        }
        vaultForgetButton.setOnClickListener {
            session.clearVaultPassphrase()
            vaultField.setText("")
            clearVaultError()
            refresh()
        }
        vaultBackupButton.setOnClickListener { startVaultBackup() }
        vaultRestoreButton.setOnClickListener { confirmVaultRestore() }

        // ---- diagnostics ---------------------------------------------------
        val diagnostics = NyxoTheme.column(ctx).apply {
            background = NyxoTheme.card(ctx)
            setPadding(NyxoTheme.dp(ctx, 20), NyxoTheme.dp(ctx, 20),
                NyxoTheme.dp(ctx, 20), NyxoTheme.dp(ctx, 20))
            layoutParams = NyxoTheme.marginParams(top = NyxoTheme.dp(ctx, 14))
        }
        diagnostics.addView(NyxoTheme.caption(ctx, "Self-check"))
        selfCheckLine.setTextIsSelectable(true)
        diagnostics.addView(selfCheckLine, NyxoTheme.marginParams(top = NyxoTheme.dp(ctx, 10)))
        val checkButton = NyxoTheme.secondaryButton(ctx, "Run self-check").apply {
            layoutParams = NyxoTheme.marginParams(top = NyxoTheme.dp(ctx, 10))
            setOnClickListener {
                Thread({
                    val report = NyxoCore.nativeSelfCheck()
                    activity.runOnUiThread { selfCheckLine.text = report.replace(";", "\n") }
                }, "nyxo-selfcheck").start()
            }
        }
        diagnostics.addView(checkButton)
        column.addView(diagnostics)

        column.addView(
            NyxoTheme.secondaryButton(ctx, "Back").apply {
                layoutParams = NyxoTheme.marginParams(top = NyxoTheme.dp(ctx, 18))
                setOnClickListener { activity.pop() }
            }
        )

        view = NyxoTheme.wrap(ctx, column)
        loadSettings(cacheBar, concurrencyBar)
        refresh()
    }

    private var refreshCount = 0
    private var lastEngineError: String? = null
    private var shownVaultState: String? = null
    private var shownVaultMessage: String? = null
    private var shownVaultControls: String? = null

    override fun refresh() {
        refreshCount++
        updateVaultUi()
        if (!session.isRunning) {
            val text = "The storage engine is not running."
            if (selfCheckLine.text != text) selfCheckLine.text = text
            return
        }
        // The upload error only changes on a failed/cleared upload; polling the
        // engine every third tick is enough and keeps stats() off the UI thread
        // for two ticks out of three.
        if (refreshCount % 3 != 1) return
        val stats = NyxoCore.stats(session.nativeHandle)
        if (stats.uploadError == lastEngineError) return
        lastEngineError = stats.uploadError
        // Show the engine's upload error while there is one, and clear it when
        // there is not. Leaving it up forever meant a recovered failure still
        // read as a current one, which is the kind of stale state that makes a
        // working app look broken.
        if (stats.uploadError.isNotEmpty()) {
            errorLine.text = stats.uploadError
            errorLine.visibility = View.VISIBLE
        } else if (transientError == null) {
            errorLine.visibility = View.GONE
        }
    }

    private val engineSettings: EngineSettings
        get() = (activity.application as NyxoApplication).engineSettings

    private var cacheMegabytes: Int = EngineSettings.DEFAULT_CACHE_MB
    private var uploadConcurrency: Int = EngineSettings.DEFAULT_CONCURRENCY
    private var settingsLoaded = false

    /**
     * A failure raised by this screen's own actions (recover, retry, a bad
     * handle) rather than by the engine. Kept separately so refresh() can clear
     * the engine's error without wiping a message the user has not acted on yet.
     */
    private var transientError: String? = null

    private fun updateCacheLabel() {
        cacheValue.text = "${cacheMegabytes} MB"
    }

    private fun updateConcurrencyLabel() {
        concurrencyValue.text = uploadConcurrency.toString()
    }

    /**
     * Shows the persisted values, not hard-coded defaults.
     *
     * Called from init before refresh(). It also flags [settingsLoaded] so the
     * seekbar listeners, which fire while the handles are being positioned,
     * cannot write a half-initialised value back over the stored one.
     */
    private fun loadSettings(cacheBar: SeekBar, concurrencyBar: SeekBar) {
        cacheMegabytes = engineSettings.cacheMegabytes
        uploadConcurrency = engineSettings.uploadConcurrency
        cacheBar.progress = EngineSettings.stepForCacheMb(cacheMegabytes)
        concurrencyBar.progress =
            (uploadConcurrency - EngineSettings.MIN_CONCURRENCY)
                .coerceIn(0, EngineSettings.MAX_CONCURRENCY - EngineSettings.MIN_CONCURRENCY)
        settingsLoaded = true
        updateCacheLabel()
        updateConcurrencyLabel()
    }

    private fun showError(message: String) {
        transientError = message
        errorLine.text = message
        errorLine.visibility = View.VISIBLE
    }

    private fun clearError() {
        transientError = null
        errorLine.visibility = View.GONE
    }

    // ---- vault UI ----------------------------------------------------------

    private fun showVaultError(message: String) {
        vaultError.text = message
        vaultError.visibility = View.VISIBLE
    }

    private fun clearVaultError() {
        vaultError.visibility = View.GONE
    }

    private fun updateVaultUi() {
        val passSet = session.vaultPassphraseSet()
        val busy = session.vaultRunning()
        val ready = session.isRunning && session.vaultReady()
        val stateText = if (passSet) {
            "Passphrase: set for this session (kept in memory only, not stored)"
        } else {
            "Passphrase: not set"
        }
        if (shownVaultState != stateText) {
            shownVaultState = stateText
            vaultState.text = stateText
        }
        val message = session.vaultMessage().ifEmpty {
            if (busy) "Working..." else "No vault action this session."
        }
        if (shownVaultMessage != message) {
            shownVaultMessage = message
            vaultStatus.text = message
        }
        val canOperate = passSet && ready && !busy
        val controlsKey = "$passSet|$ready|$busy"
        if (shownVaultControls != controlsKey) {
            shownVaultControls = controlsKey
            vaultSetButton.isEnabled = !busy
            vaultForgetButton.isEnabled = passSet && !busy
            vaultBackupButton.isEnabled = canOperate
            vaultRestoreButton.isEnabled = canOperate
            vaultAuto.isEnabled = passSet && !busy
            vaultField.isEnabled = !busy
        }
        val auto = session.vaultAutoBackupEnabled()
        if (vaultAuto.isChecked != auto) {
            vaultAuto.setOnCheckedChangeListener(null)
            vaultAuto.isChecked = auto
            vaultAuto.setOnCheckedChangeListener { _, checked ->
                engineSettings.vaultAutoBackup = checked
            }
        }
    }

    private fun startVaultBackup() {
        if (session.vaultRunning()) return
        val typed = vaultField.text.toString().ifEmpty { null }
        if (typed != null && typed.length < 8) {
            showVaultError("Use a vault passphrase with at least 8 characters.")
            return
        }
        if (typed != null) vaultField.setText("")
        clearVaultError()
        Thread({
            val outcome = session.performVaultBackup(typed, automatic = false)
            activity.runOnUiThread {
                if (outcome == null) {
                    showVaultError("Another vault operation is already running.")
                } else if (!outcome.ok) {
                    showVaultError(outcome.message)
                } else {
                    clearVaultError()
                }
                refresh()
            }
        }, "nyxo-vault-backup").start()
        refresh()
    }

    private fun confirmVaultRestore() {
        if (session.vaultRunning()) return
        val typed = vaultField.text.toString().ifEmpty { null }
        if (typed != null && typed.length < 8) {
            showVaultError("Use a vault passphrase with at least 8 characters.")
            return
        }
        androidx.appcompat.app.AlertDialog.Builder(activity)
            .setTitle("Restore from Telegram")
            .setMessage(
                "Restore this account's encrypted file index from the latest Telegram vault "
                    + "backup?\n\nExisting local files are kept; a file whose local content "
                    + "differs from the backup is never overwritten."
            )
            .setNegativeButton("Cancel", null)
            .setPositiveButton("Restore") { _, _ ->
                if (typed != null) vaultField.setText("")
                clearVaultError()
                Thread({
                    val outcome = session.performVaultRestore(typed)
                    activity.runOnUiThread {
                        if (outcome != null) {
                            androidx.appcompat.app.AlertDialog.Builder(activity)
                                .setTitle("Restore from Telegram")
                                .setMessage(outcome.message)
                                .setPositiveButton("OK", null)
                                .show()
                        }
                        refresh()
                    }
                }, "nyxo-vault-restore").start()
                refresh()
            }
            .show()
    }

    /** Runs a maintenance action off the UI thread and reports the count. */
    private fun run(tag: String, verb: String, action: (Long) -> Int) {
        val handle = session.nativeHandle
        if (handle == 0L) {
            showError("The storage engine is not running.")
            return
        }
        Thread({
            val count = action(handle)
            val message = if (count < 0) {
                NyxoCore.nativeLastError(handle).ifEmpty { "The action failed." }
            } else {
                null
            }
            activity.runOnUiThread {
                if (message != null) {
                    showError(message)
                } else {
                    clearError()
                    android.widget.Toast.makeText(
                        activity, "$verb $count item(s).", android.widget.Toast.LENGTH_SHORT
                    ).show()
                }
            }
        }, tag).start()
    }
}
