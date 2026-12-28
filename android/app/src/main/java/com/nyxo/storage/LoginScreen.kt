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

    /** Prompt currently rendered, so a tick never wipes what the user typed. */
    private var shownPrompt: String? = null

    // Last values written to the widgets. MainActivity's one-second ticker calls
    // refresh() for the visible screen; assigning the same text or visibility
    // again would invalidate layout and wake the view hierarchy every tick.
    private var shownTitle: String? = null
    private var shownHint: String? = null
    private var renderCount = 0
    private var popped = false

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

    override fun refresh() = render()

    private fun setTitle(text: String) {
        if (shownTitle != text) {
            shownTitle = text
            title.text = text
        }
    }

    private fun setHint(text: String) {
        if (shownHint != text) {
            shownHint = text
            hint.text = text
        }
    }

    /**
     * Renders the current auth state. There is deliberately no separate poll
     * loop here: MainActivity's one-second ticker already calls refresh() on the
     * visible screen, and a second Handler loop only doubled JNI calls and
     * re-assigned every view twice a second.
     */
    private fun render() {
        renderCount++
        if (!session.isRunning) {
            setTitle("Connecting to Telegram…")
            setHint(session.lastError.ifEmpty { "Starting the storage engine." })
            hideForm()
            return
        }

        val state = session.authState()
        if (state == "ready") {
            // Signed in: this screen has nothing left to show, so hand control
            // back to Home. Guarded so two rapid ticks cannot pop Home as well.
            if (popped) return
            popped = true
            activity.pop()
            return
        }
        if (state == "error" || state == "closed") {
            setTitle("Telegram is unavailable")
            setHint(session.lastError.ifEmpty {
                "The connection could not be established. Try again in a moment."
            })
            hideForm()
            // Keep rendering: TDLib may still reconnect and offer a new prompt,
            // and a frozen "unavailable" screen would be a dead end.
            return
        }

        val prompt = promptFor(state)
        setTitle(when (prompt) {
            "phone" -> "Sign in"
            "code" -> "Login code"
            "password" -> "Two-step password"
            "registration" -> "Create account"
            "email" -> "Recovery email"
            "email_code" -> "Email code"
            "qr" -> "Confirm on another device"
            else -> "Connect Telegram"
        })
        setHint(when (prompt) {
            "phone" -> "Enter your phone number in international format, for example +15551234567."
            "code" -> "Enter the code Telegram sent you."
            "password" -> "Enter your two-step verification password."
            "registration" -> "This number has no Telegram account yet. Enter your first name, then your last name, to create one."
            "email" -> "Enter the recovery email for this account."
            "email_code" -> "Enter the code Telegram emailed you."
            "qr" -> "Confirm this sign-in from your Telegram app on another device, then wait."
            else -> "Waiting for Telegram."
        })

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

        val needsInput = prompt == "phone" || prompt == "code" || prompt == "password" ||
            prompt == "email" || prompt == "email_code" || prompt == "registration"
        setVisible(field, needsInput)
        setVisible(primary, needsInput)
        setVisible(secondaryField, prompt == "registration")

        val primaryLabel = if (prompt == "registration") "Create account" else "Continue"
        if (primary.text.toString() != primaryLabel) primary.text = primaryLabel
        setVisible(secondary, prompt == "code")

        setVisible(qrLink, prompt == "qr")
        if (prompt == "qr") {
            // The link appears a moment after the prompt and can rotate; fetch
            // it on the first render and then every third tick instead of on
            // every tick.
            if (renderCount == 1 || renderCount % 3 == 0) {
                val link = NyxoCore.nativeQrLink(session.nativeHandle)
                    .ifEmpty { "Waiting for a login link…" }
                if (qrLink.text.toString() != link) qrLink.text = link
            }
        } else if (qrLink.text.isNotEmpty()) {
            qrLink.text = ""
        }
    }

    private fun setVisible(view: View, visible: Boolean) {
        val want = if (visible) View.VISIBLE else View.GONE
        if (view.visibility != want) view.visibility = want
    }

    /** Hides every control that only makes sense for a specific prompt. */
    private fun hideForm() {
        setVisible(field, false)
        setVisible(primary, false)
        setVisible(secondary, false)
        setVisible(secondaryField, false)
        setVisible(qrLink, false)
        setVisible(error, false)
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
