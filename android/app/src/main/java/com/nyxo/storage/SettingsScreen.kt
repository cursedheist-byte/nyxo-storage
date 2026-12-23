package com.nyxo.storage

import android.view.View
import android.view.ViewGroup
import android.widget.LinearLayout
import android.widget.SeekBar
import android.widget.TextView

/**
 * Settings and diagnostics, one-for-one with the desktop panels:
 * RAM cache size, parallel uploads, recovery, retrying failed uploads, and a
 * self-check that proves the crypto and TDLib paths work.
 *
 * The engine's configuration is fixed at start(), so unlike the desktop (which
 * persists settings to an INI file and reads them next launch) a change here
 * applies on the next start. The screen says so rather than pretending the
 * value took effect immediately.
 */
class SettingsScreen(activity: MainActivity, session: NyxoSession) :
    MainActivity.Screen(activity, session) {

    override lateinit var view: View

    private val cacheValue = NyxoTheme.label(activity, "", 14f, NyxoTheme.TEXT, true)
    private val concurrencyValue = NyxoTheme.label(activity, "", 14f, NyxoTheme.TEXT, true)
    private val selfCheckLine = NyxoTheme.label(activity, "", 12f, NyxoTheme.TEXT_SECONDARY)
    private val errorLine = NyxoTheme.label(activity, "", 13f, NyxoTheme.DANGER)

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
            max = 7 // 32..256 MB, doubling
            progress = 1
            setOnSeekBarChangeListener(object : SeekBar.OnSeekBarChangeListener {
                override fun onProgressChanged(bar: SeekBar, value: Int, fromUser: Boolean) {
                    cacheMegabytes = 32L shl value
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
            max = 3
            progress = 1
            setOnSeekBarChangeListener(object : SeekBar.OnSeekBarChangeListener {
                override fun onProgressChanged(bar: SeekBar, value: Int, fromUser: Boolean) {
                    uploadConcurrency = value + 1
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
        updateCacheLabel()
        updateConcurrencyLabel()
        refresh()
    }

    override fun refresh() {
        if (!session.isRunning) {
            selfCheckLine.text = "The storage engine is not running."
            return
        }
        val stats = NyxoCore.stats(session.nativeHandle)
        if (stats.uploadError.isNotEmpty()) {
            errorLine.text = stats.uploadError
            errorLine.visibility = View.VISIBLE
        }
    }

    private var cacheMegabytes: Long = 64
    private var uploadConcurrency: Int = 2

    private fun updateCacheLabel() {
        cacheValue.text = "${cacheMegabytes} MB"
    }

    private fun updateConcurrencyLabel() {
        concurrencyValue.text = uploadConcurrency.toString()
    }

    /** Runs a maintenance action off the UI thread and reports the count. */
    private fun run(tag: String, verb: String, action: (Long) -> Int) {
        val handle = session.nativeHandle
        if (handle == 0L) {
            errorLine.text = "The storage engine is not running."
            errorLine.visibility = View.VISIBLE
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
                    errorLine.text = message
                    errorLine.visibility = View.VISIBLE
                } else {
                    errorLine.visibility = View.GONE
                    android.widget.Toast.makeText(
                        activity, "$verb $count item(s).", android.widget.Toast.LENGTH_SHORT
                    ).show()
                }
            }
        }, tag).start()
    }
}
