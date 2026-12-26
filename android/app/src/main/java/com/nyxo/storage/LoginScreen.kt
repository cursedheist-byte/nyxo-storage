package com.nyxo.storage

import android.os.Handler
import android.os.Looper
import android.text.InputType
import android.view.View
import android.view.ViewGroup
import android.widget.Button
import android.widget.EditText
import android.widget.LinearLayout
import android.widget.TextView

/**
 * Telegram sign-in, mirroring the desktop auth window prompt for prompt.
 *
 * The prompts come from the backend's AuthState, never from a step counter kept
 * in the UI: Telegram can ask for an email code, a two-step password, a
 * registration name or a QR confirmation in orders the UI cannot predict. By
 * rendering exactly what `authState()` reports, this screen stays correct
 * whenever Telegram changes the flow, on both platforms.
 */
class LoginScreen(activity: MainActivity, session: NyxoSession) :
    MainActivity.Screen(activity, session) {

    override lateinit var view: View

    private val main = Handler(Looper.getMainLooper())
    private val title = NyxoTheme.hero(activity, "Connect Telegram")
    private val hint = NyxoTheme.label(activity, "", 14f, NyxoTheme.TEXT_SECONDARY)
    private val error = NyxoTheme.label(activity, "", 13f, NyxoTheme.DANGER)
    private val field: EditText = NyxoTheme.field(activity, "")
    private val secondaryField: EditText = NyxoTheme.field(activity, "Last name (optional)")
    private val primary: Button = NyxoTheme.primaryButton(activity, "Continue")
    private val secondary: Button = NyxoTheme.secondaryButton(activity, "Resend code")
    private val qrLink = NyxoTheme.label(activity, "", 12f, NyxoTheme.TEXT_SECONDARY)

    private companion object {
        /** Fast enough that a Telegram prompt feels immediate. */
        const val POLL_MS = 700L
    }

    /** Prompt currently rendered, so a tick never wipes what the user typed. */
    private var shownPrompt: String? = null

    /**
     * One polling loop, owned in exactly one place.
     *
     * The runnable only renders; render() decides whether the loop continues.
     * Re-posting from both the runnable and from render() would add two
     * callbacks per tick and double the poll rate on every pass, which would
     * turn into a wakeup storm within seconds.
     */
    private val tick = object : Runnable {
        override fun run() {
            render()
        }
    }

    private var polling = false

    private fun startPolling() {
        // A detached screen must never own the loop: render() is also called by
        // MainActivity's ticker, so without this guard a screen that had already
        // been popped could restart polling and keep rendering itself.
        if (polling || !attached) return
        polling = true
        main.postDelayed(tick, POLL_MS)
    }

    /** True while this screen is the attached one; see onAttached/onDetached. */
    private var attached = false

    private fun stopPolling() {
        polling = false
        main.removeCallbacks(tick)
    }

    init {
        val ctx = activity
        val column = NyxoTheme.column(ctx)
        column.addView(title)
        column.addView(hint, NyxoTheme.marginParams(top = NyxoTheme.dp(ctx, 10)))

        field.layoutParams = NyxoTheme.marginParams(top = NyxoTheme.dp(ctx, 22))
        column.addView(field)

        secondaryField.visibility = View.GONE
        secondaryField.layoutParams = NyxoTheme.marginParams(top = NyxoTheme.dp(ctx, 10))
        column.addView(secondaryField)

        error.visibility = View.GONE
        column.addView(error, NyxoTheme.marginParams(top = NyxoTheme.dp(ctx, 10)))

        primary.layoutParams = NyxoTheme.marginParams(top = NyxoTheme.dp(ctx, 18))
        primary.setOnClickListener { submit() }
        column.addView(primary)

        secondary.layoutParams = NyxoTheme.marginParams(top = NyxoTheme.dp(ctx, 10))
        secondary.visibility = View.GONE
        secondary.setOnClickListener {
            Thread({
                val ok = NyxoCore.nativeResendCode(session.nativeHandle)
                main.post {
                    if (!ok) showError("Telegram could not resend the code yet. Wait a moment.")
                }
            }, "nyxo-resend").start()
        }
        column.addView(secondary)

        qrLink.layoutParams = NyxoTheme.marginParams(top = NyxoTheme.dp(ctx, 14))
        qrLink.setTextIsSelectable(true)
        column.addView(qrLink)

        val back = NyxoTheme.secondaryButton(ctx, "Back").apply {
            layoutParams = NyxoTheme.marginParams(top = NyxoTheme.dp(ctx, 22))
            setOnClickListener { activity.pop() }
        }
        column.addView(back)

        // Enter submits, like the desktop dialog.
        field.setOnEditorActionListener { _, _, _ -> submit(); true }

        view = NyxoTheme.wrap(ctx, column)
        render()
    }

    override fun onAttached() {
        attached = true
        startPolling()
    }

    override fun onDetached() {
        attached = false
        stopPolling()
    }

    override fun refresh() = render()

    private fun render() {
        if (!session.isRunning) {
            title.text = "Connecting to Telegram…"
            hint.text = session.lastError.ifEmpty { "Starting the storage engine." }
            hideForm()
            startPolling()
            return
        }

        val state = session.authState()
        if (state == "ready") {
            // Signed in: this screen has nothing left to show, so hand control
            // back to Home and stop polling.
            stopPolling()
            activity.pop()
            return
        }
        if (state == "error" || state == "closed") {
            title.text = "Telegram is unavailable"
            hint.text = session.lastError.ifEmpty {
                "The connection could not be established. Try again in a moment."
            }
            hideForm()
            // Keep polling: TDLib may still reconnect and offer a new prompt,
            // and a frozen "unavailable" screen would be a dead end.
            startPolling()
            return
        }

        val prompt = promptFor(state)
        title.text = when (prompt) {
            "phone" -> "Sign in"
            "code" -> "Login code"
            "password" -> "Two-step password"
            "registration" -> "Create account"
            "email" -> "Recovery email"
            "email_code" -> "Email code"
            "qr" -> "Confirm on another device"
            else -> "Connect Telegram"
        }
        hint.text = when (prompt) {
            "phone" -> "Enter your phone number in international format, for example +15551234567."
            "code" -> "Enter the code Telegram sent you."
            "password" -> "Enter your two-step verification password."
            "registration" -> "This number has no Telegram account yet. Enter your first name, then your last name, to create one."
            "email" -> "Enter the recovery email for this account."
            "email_code" -> "Enter the code Telegram emailed you."
            "qr" -> "Confirm this sign-in from your Telegram app on another device, then wait."
            else -> "Waiting for Telegram."
        }

        // Re-label the form only when the prompt actually changes, so polling
        // never clears a half-typed phone number or code. The input type is set
        // here for the same reason: TextView.setInputType() calls
        // InputMethodManager.restartInput() even when the type is unchanged, so
        // assigning it from every poll tick restarted the keyboard twice a
        // second (LoginScreen's own 700 ms poll plus the activity's 1 s ticker)
        // and swallowed every typed key. Only paste, which edits the Editable
        // directly, still got through.
        if (shownPrompt != prompt) {
            shownPrompt = prompt
            field.setText("")
            secondaryField.setText("")
            error.visibility = View.GONE

            field.inputType = when (prompt) {
                "phone" -> InputType.TYPE_CLASS_PHONE
                "code", "email_code" -> InputType.TYPE_CLASS_NUMBER
                "password" -> InputType.TYPE_CLASS_TEXT or InputType.TYPE_TEXT_VARIATION_PASSWORD
                "email" -> InputType.TYPE_CLASS_TEXT or InputType.TYPE_TEXT_VARIATION_EMAIL_ADDRESS
                else -> InputType.TYPE_CLASS_TEXT
            }
            field.hint = when (prompt) {
                "phone" -> "+15551234567"
                "code", "email_code" -> "12345"
                "password" -> "Password"
                "email" -> "you@example.com"
                "registration" -> "First name"
                else -> ""
            }
        }

        val needsInput = prompt in setOf("phone", "code", "password", "email", "email_code", "registration")
        field.visibility = if (needsInput) View.VISIBLE else View.GONE
        primary.visibility = if (needsInput) View.VISIBLE else View.GONE
        secondaryField.visibility =
            if (prompt == "registration") View.VISIBLE else View.GONE

        primary.text = when (prompt) {
            "registration" -> "Create account"
            else -> "Continue"
        }
        secondary.visibility =
            if (prompt == "code") View.VISIBLE else View.GONE

        qrLink.visibility = if (prompt == "qr") View.VISIBLE else View.GONE
        if (prompt == "qr") {
            qrLink.text = session.let { NyxoCore.nativeQrLink(it.nativeHandle) }
                .ifEmpty { "Waiting for a login link…" }
        } else {
            qrLink.text = ""
        }

        // Re-arm only while this screen still owns the loop. MainActivity's
        // one-second ticker also calls refresh() -> render() on whichever screen
        // is on top, so posting unconditionally here would re-arm a loop that
        // stopPolling() had just cancelled - once per ticker tick, forever, even
        // after the user signed in and this screen was detached.
        if (polling) main.postDelayed(tick, POLL_MS)
    }

    /** Hides every control that only makes sense for a specific prompt. */
    private fun hideForm() {
        field.visibility = View.GONE
        primary.visibility = View.GONE
        secondary.visibility = View.GONE
        secondaryField.visibility = View.GONE
        qrLink.visibility = View.GONE
        error.visibility = View.GONE
    }

    /** Maps the backend's AuthState string to a form; see nyxo/telegram/auth.h. */
    private fun promptFor(state: String): String = when (state) {
        "wait_phone_number" -> "phone"
        "wait_code" -> "code"
        "wait_password" -> "password"
        "wait_registration" -> "registration"
        "wait_email_address" -> "email"
        "wait_email_code" -> "email_code"
        "wait_other_device_confirmation" -> "qr"
        else -> "none"
    }

    private fun submit() {
        val text = field.text.toString().trim()
        val prompt = shownPrompt ?: return
        if (prompt == "qr") return
        if (text.isEmpty() && prompt != "registration") {
            showError("Enter a value to continue.")
            return
        }
        if (prompt == "phone" && !text.startsWith("+")) {
            showError("Include the country code, for example +15551234567.")
            return
        }

        primary.isEnabled = false
        field.isEnabled = false
        Thread({
            val handle = session.nativeHandle
            val ok = when (prompt) {
                "phone" -> NyxoCore.nativeSubmitPhoneNumber(handle, text)
                "code" -> NyxoCore.nativeSubmitCode(handle, text)
                "password" -> NyxoCore.nativeSubmitPassword(handle, text)
                "email" -> NyxoCore.nativeSubmitEmail(handle, text)
                "email_code" -> NyxoCore.nativeSubmitEmailCode(handle, text)
                "registration" -> NyxoCore.nativeRegisterUser(
                    handle, text, secondaryField.text.toString().trim()
                )
                else -> false
            }
            val message = if (ok) "" else NyxoCore.nativeLastError(handle)
            main.post {
                primary.isEnabled = true
                field.isEnabled = true
                if (ok) {
                    error.visibility = View.GONE
                } else {
                    showError(message.ifEmpty { "Telegram rejected that value." })
                }
                render()
            }
        }, "nyxo-submit").start()
    }

    private fun showError(message: String) {
        error.text = message
        error.visibility = View.VISIBLE
    }
}
