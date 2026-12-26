package com.nyxo.storage

import android.os.Bundle
import android.os.Handler
import android.os.Looper
import android.view.View
import android.view.ViewGroup
import android.widget.FrameLayout
import androidx.activity.OnBackPressedCallback
import androidx.appcompat.app.AppCompatActivity
import androidx.core.view.ViewCompat
import androidx.core.view.WindowCompat
import androidx.core.view.WindowInsetsCompat
import androidx.core.view.updatePadding
import kotlin.math.max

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
 * Volume (the mounted 1 PB virtual volume) -> Browser (files inside it), plus Login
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

        // Edge-to-edge, done explicitly rather than left to the platform.
        // targetSdk 35 forces it on Android 15+, so without this the window is
        // edge-to-edge there and normally inset on older versions - the same
        // screen would be laid out two different ways. Opting in everywhere and
        // applying the insets by hand makes the layout identical on both, and
        // lets the black background run under the bars instead of leaving a
        // differently coloured strip.
        WindowCompat.setDecorFitsSystemWindows(window, false)

        root = FrameLayout(this).apply { setBackgroundColor(NyxoTheme.BACKGROUND) }
        setContentView(root)

        // Pad the content by the system bars and the display cutout, and by the
        // keyboard when it is open. Without this the 40sp "Dashboard" title is
        // drawn underneath the status bar and the login field is covered by the
        // keyboard. max(), not a sum, because the keyboard inset already
        // includes the navigation bar.
        ViewCompat.setOnApplyWindowInsetsListener(root) { view, insets ->
            val bars = insets.getInsets(
                WindowInsetsCompat.Type.systemBars() or WindowInsetsCompat.Type.displayCutout()
            )
            val ime = insets.getInsets(WindowInsetsCompat.Type.ime())
            view.updatePadding(
                left = bars.left,
                top = bars.top,
                right = bars.right,
                bottom = max(bars.bottom, ime.bottom)
            )
            insets
        }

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
