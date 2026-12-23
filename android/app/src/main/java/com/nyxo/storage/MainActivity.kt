package com.nyxo.storage

import android.os.Bundle
import android.os.Handler
import android.os.Looper
import android.view.View
import android.view.ViewGroup
import android.widget.FrameLayout
import androidx.activity.OnBackPressedCallback
import androidx.appcompat.app.AppCompatActivity

/**
 * The single activity.
 *
 * Screens are plain Views pushed on a stack, not fragments. The reason is
 * lifecycle safety: the core is a process-wide native object, so screens only
 * read it. Android can destroy and recreate an activity at any moment; a
 * fragment manager that also tried to rebuild native-facing state on recreate
 * would be the classic source of double-starts and leaks. A view stack contains
 * none of that: the activity reads the already-running session and swaps views.
 *
 * Navigation mirrors the desktop exactly: Home (status + connect + mount) ->
 * Volume (the mounted 1 PB "SD card") -> Browser (files inside it), plus Login
 * and Settings pushed on top.
 */
class MainActivity : AppCompatActivity() {

    private lateinit var session: NyxoSession
    private lateinit var root: FrameLayout

    /** Screens, bottom to top. Each entry remembers how to rebuild itself. */
    private val stack = ArrayDeque<Screen>()

    /** The screen currently on screen, so it can be detached on a swap. */
    private var visible: Screen? = null

    private val ticker = Handler(Looper.getMainLooper())
    private val tick = object : Runnable {
        override fun run() {
            if (!isFinishing && !isDestroyed) {
                session.refresh()
                stack.lastOrNull()?.refresh()
                ticker.postDelayed(this, 1000L)
            }
        }
    }

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        session = (application as NyxoApplication).session

        root = FrameLayout(this).apply { setBackgroundColor(NyxoTheme.BACKGROUND) }
        setContentView(root)

        onBackPressedDispatcher.addCallback(this, object : OnBackPressedCallback(true) {
            override fun handleOnBackPressed() {
                if (stack.size > 1) pop() else finish()
            }
        })

        push(HomeScreen(this, session), rebuild = true)
    }

    /** Routes the system document picker's result back to the browser screen. */
    @Deprecated("startActivityForResult is used deliberately: the picker result belongs to a screen, not the activity")
    override fun onActivityResult(requestCode: Int, resultCode: Int, data: android.content.Intent?) {
        super.onActivityResult(requestCode, resultCode, data)
        if (requestCode == BrowserScreen.REQUEST_EXPORT) {
            stack.lastOrNull()
                ?.let { it as? BrowserScreen }
                ?.onExportPicked(if (resultCode == RESULT_OK) data?.data else null)
        }
    }

    override fun onResume() {
        super.onResume()
        ticker.removeCallbacks(tick)
        ticker.post(tick)
    }

    override fun onPause() {
        ticker.removeCallbacks(tick)
        super.onPause()
    }

    // ---- navigation --------------------------------------------------------

    fun push(screen: Screen, rebuild: Boolean = false) {
        if (rebuild) stack.clear()
        stack.addLast(screen)
        show(screen)
    }

    fun pop() {
        if (stack.size <= 1) return
        stack.removeLast()
        show(stack.last())
    }

    fun replaceAll(screen: Screen) {
        stack.clear()
        stack.addLast(screen)
        show(screen)
    }

    private fun show(screen: Screen) {
        // Let the outgoing screen stop its own timers and polling. Screens that
        // keep a Handler loop (LoginScreen polls, BrowserScreen refreshes) would
        // otherwise keep running invisibly behind a newer screen and keep the
        // CPU awake for a view the user cannot see.
        if (visible !== screen) visible?.onDetached()
        root.removeAllViews()
        val view = screen.view
        (view.parent as? ViewGroup)?.removeView(view)
        root.addView(
            view,
            FrameLayout.LayoutParams(
                FrameLayout.LayoutParams.MATCH_PARENT,
                FrameLayout.LayoutParams.MATCH_PARENT
            )
        )
        view.alpha = 0f
        view.animate().alpha(1f).setDuration(140L).start()
        visible = screen
        screen.onAttached()
        screen.refresh()
    }

    /** Base for every screen: owns its root view and can refresh on the ticker. */
    abstract class Screen(val activity: MainActivity, val session: NyxoSession) : Refreshing {
        abstract val view: View

        override fun refresh() {}

        /** Called when the screen becomes visible; start timers here. */
        open fun onAttached() {}

        /** Called when it is covered or removed; stop timers here. */
        open fun onDetached() {}
    }

    override fun onDestroy() {
        ticker.removeCallbacks(tick)
        visible?.onDetached()
        visible = null
        // The session is owned by the Application, deliberately not stopped
        // here: rotating the phone must not drop the Telegram connection.
        super.onDestroy()
    }
}

/** Implemented by screens whose content changes as the core reports state. */
interface Refreshing {
    fun refresh()
}
