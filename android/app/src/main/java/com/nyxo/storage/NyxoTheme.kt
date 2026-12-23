package com.nyxo.storage

import android.content.Context
import android.graphics.Typeface
import android.graphics.drawable.GradientDrawable
import android.util.TypedValue
import android.view.Gravity
import android.view.View
import android.view.ViewGroup
import android.widget.Button
import android.widget.EditText
import android.widget.LinearLayout
import android.widget.ProgressBar
import android.widget.ScrollView
import android.widget.Space
import android.widget.TextView

/**
 * The visual language, copied value-for-value from the desktop app's stylesheet
 * (desktop/src/gui/nyxo_gui.cpp) so the two applications look like one product:
 *
 *   background #000000, cards #1c1c1e, borders #2c2c2e, secondary text #98989d,
 *   primary text #f5f5f7, primary button #f5f5f7 on #0a0a0c, radius 16/11.
 *
 * Everything is built in code rather than XML: the desktop UI is built in code
 * too, and keeping both in one place is what makes "same design" checkable by
 * reading rather than by comparing screenshots.
 */
object NyxoTheme {
    const val BACKGROUND = 0xFF000000.toInt()
    const val CARD = 0xFF1C1C1E.toInt()
    const val CARD_ALT = 0xFF161618.toInt()
    const val BORDER = 0xFF2C2C2E.toInt()
    const val BORDER_STRONG = 0xFF3A3A3C.toInt()
    const val TEXT = 0xFFF5F5F7.toInt()
    const val TEXT_SECONDARY = 0xFF98989D.toInt()
    const val TEXT_MUTED = 0xFF636366.toInt()
    const val INVERTED_TEXT = 0xFF0A0A0C.toInt()
    const val DANGER = 0xFFFF6961.toInt()
    const val SUCCESS = 0xFF30D158.toInt()

    fun dp(context: Context, value: Int): Int =
        TypedValue.applyDimension(TypedValue.COMPLEX_UNIT_DIP, value.toFloat(),
            context.resources.displayMetrics).toInt()

    fun dp(context: Context, value: Float): Int = dp(context, value.toInt())

    /** Rounded card with the desktop's 16dp radius and 1dp border. */
    fun card(context: Context, fill: Int = CARD, radius: Int = 16, border: Int = BORDER): GradientDrawable =
        GradientDrawable().apply {
            shape = GradientDrawable.RECTANGLE
            cornerRadius = dp(context, radius).toFloat()
            setColor(fill)
            setStroke(dp(context, 1), border)
        }

    fun pill(context: Context, fill: Int): GradientDrawable =
        GradientDrawable().apply {
            shape = GradientDrawable.RECTANGLE
            cornerRadius = dp(context, 11).toFloat()
            setColor(fill)
        }

    fun rounded(context: Context, fill: Int, radius: Int = 11): GradientDrawable =
        GradientDrawable().apply {
            shape = GradientDrawable.RECTANGLE
            cornerRadius = dp(context, radius).toFloat()
            setColor(fill)
        }

    // ---- text helpers ------------------------------------------------------

    fun label(context: Context, text: String, sizeSp: Float = 13f,
              color: Int = 0xFFE5E5EA.toInt(), bold: Boolean = false): TextView =
        TextView(context).apply {
            this.text = text
            setTextSize(TypedValue.COMPLEX_UNIT_SP, sizeSp)
            setTextColor(color)
            typeface = Typeface.create("sans-serif", if (bold) Typeface.BOLD else Typeface.NORMAL)
            includeFontPadding = false
        }

    /** The small uppercase group caption the desktop draws above each card. */
    fun caption(context: Context, text: String): TextView =
        TextView(context).apply {
            this.text = text.uppercase()
            setTextSize(TypedValue.COMPLEX_UNIT_SP, 11f)
            setTextColor(TEXT_SECONDARY)
            typeface = Typeface.create("sans-serif", Typeface.BOLD)
            letterSpacing = 0.08f
            includeFontPadding = false
        }

    fun hero(context: Context, text: String): TextView =
        TextView(context).apply {
            this.text = text
            // 40sp, not a phone-conventional 32-34: the desktop hero is 40px
            // (desktop/src/gui/nyxo_gui.cpp, QLabel#hero). Matching it keeps the
            // two headings the same size relative to their layouts.
            setTextSize(TypedValue.COMPLEX_UNIT_SP, 40f)
            setTextColor(0xFFFFFFFF.toInt())
            typeface = Typeface.create("sans-serif", Typeface.BOLD)
            letterSpacing = -0.03f
            includeFontPadding = false
        }

    fun metric(context: Context, text: String): TextView =
        TextView(context).apply {
            this.text = text
            // 24sp matches QLabel#metric on the desktop.
            setTextSize(TypedValue.COMPLEX_UNIT_SP, 24f)
            setTextColor(0xFFFFFFFF.toInt())
            typeface = Typeface.create("sans-serif", Typeface.BOLD)
            includeFontPadding = false
        }

    // ---- controls ----------------------------------------------------------

    fun primaryButton(context: Context, text: String): Button =
        Button(context).apply {
            this.text = text
            isAllCaps = false
            setTextSize(TypedValue.COMPLEX_UNIT_SP, 14f)
            setTextColor(INVERTED_TEXT)
            typeface = Typeface.create("sans-serif", Typeface.BOLD)
            background = rounded(context, TEXT)
            minHeight = dp(context, 48)
            stateListAnimator = null
        }

    fun secondaryButton(context: Context, text: String): Button =
        Button(context).apply {
            this.text = text
            isAllCaps = false
            setTextSize(TypedValue.COMPLEX_UNIT_SP, 14f)
            setTextColor(TEXT)
            typeface = Typeface.create("sans-serif", Typeface.BOLD)
            background = GradientDrawable().apply {
                shape = GradientDrawable.RECTANGLE
                cornerRadius = dp(context, 11).toFloat()
                setColor(CARD)
                setStroke(dp(context, 1), BORDER_STRONG)
            }
            minHeight = dp(context, 48)
            stateListAnimator = null
        }

    fun field(context: Context, hint: String): EditText =
        EditText(context).apply {
            this.hint = hint
            setTextSize(TypedValue.COMPLEX_UNIT_SP, 15f)
            setTextColor(TEXT)
            setHintTextColor(TEXT_SECONDARY)
            background = GradientDrawable().apply {
                shape = GradientDrawable.RECTANGLE
                cornerRadius = dp(context, 10).toFloat()
                setColor(BORDER)
                setStroke(dp(context, 1), BORDER_STRONG)
            }
            setPadding(dp(context, 14), dp(context, 12), dp(context, 14), dp(context, 12))
            minHeight = dp(context, 48)
        }

    fun progress(context: Context): ProgressBar =
        ProgressBar(context, null, android.R.attr.progressBarStyleHorizontal).apply {
            max = 1000
            progress = 0
            progressTintList = android.content.res.ColorStateList.valueOf(TEXT)
            progressBackgroundTintList =
                android.content.res.ColorStateList.valueOf(BORDER)
        }

    // ---- layout helpers ----------------------------------------------------

    fun row(context: Context): LinearLayout = LinearLayout(context).apply {
        orientation = LinearLayout.HORIZONTAL
        gravity = Gravity.CENTER_VERTICAL
    }

    fun column(context: Context): LinearLayout = LinearLayout(context).apply {
        orientation = LinearLayout.VERTICAL
    }

    fun spacer(context: Context, heightDp: Int): View =
        Space(context).apply {
            layoutParams = ViewGroup.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, dp(context, heightDp))
        }

    fun marginParams(top: Int = 0, bottom: Int = 0, left: Int = 0, right: Int = 0,
                     width: Int = ViewGroup.LayoutParams.MATCH_PARENT,
                     height: Int = ViewGroup.LayoutParams.WRAP_CONTENT): LinearLayout.LayoutParams =
        LinearLayout.LayoutParams(width, height).apply {
            topMargin = top
            bottomMargin = bottom
            leftMargin = left
            rightMargin = right
        }

    fun wrap(context: Context, content: View, paddingH: Int = 20, paddingV: Int = 20): ScrollView =
        ScrollView(context).apply {
            isFillViewport = true
            setBackgroundColor(BACKGROUND)
            clipToPadding = false
            setPadding(dp(context, paddingH), dp(context, paddingV), dp(context, paddingH), dp(context, paddingV))
            addView(content)
        }
}

/**
 * Byte formatting shared by every screen.
 *
 * Deliberately identical to the desktop's bytes() helper
 * (desktop/src/gui/nyxo_gui.cpp): binary powers of 1024, the same KiB/MiB/PiB
 * unit names and the same two decimals. The two apps show the same file the
 * same way, so a size read on the phone matches the one on the PC instead of
 * differing by 4.9% and a different unit spelling.
 */
object Format {
    private val units = arrayOf("B", "KiB", "MiB", "GiB", "TiB", "PiB")

    fun bytes(value: Long): String {
        if (value <= 0) return java.lang.String.format(java.util.Locale.ROOT, "%.2f B", 0.0)
        var v = value.toDouble()
        var unit = 0
        while (v >= 1024.0 && unit < units.size - 1) {
            v /= 1024.0
            unit++
        }
        // Locale.ROOT so a comma-decimal device does not render "1,50 MiB"
        // where the desktop renders "1.50 MiB".
        return java.lang.String.format(java.util.Locale.ROOT, "%.2f %s", v, units[unit])
    }

    /** "1 PB" style capacity label with the exact decimal value underneath. */
    fun capacityExact(bytes: Long): String {
        val grouped = java.lang.String.format(java.util.Locale.ROOT, "%,d", bytes).replace(',', ' ')
        return "$grouped bytes"
    }

    /**
     * The advertised volume capacity, spelled the way the desktop dashboard
     * spells it ("1 PB").
     *
     * Deliberately not [bytes]: that function is for file sizes and uses binary
     * powers to match the desktop, so feeding it the decimal 1 PB capacity
     * would print "909.49 TiB" - a different unit and a different number from
     * the "1 PB" the same app shows on its own dashboard. Capacity is decimal
     * on both platforms, so it gets its own formatter.
     */
    fun capacity(total: Long): String {
        if (total >= 1_000_000_000_000_000L) return "1 PB"
        return bytes(total)
    }
}

