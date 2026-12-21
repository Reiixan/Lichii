// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

package io.github.zortos293.lichii.overlay

import android.text.Selection
import android.text.Spannable
import android.view.inputmethod.BaseInputConnection

/**
 * Where BaseInputConnection deletes before and after in [text]: the selection, widened to the
 * composing text when there is some. Without a selection, the end of the text.
 */
internal fun deleteBounds(text: CharSequence): Pair<Int, Int> {
    val spannable = text as? Spannable
    val composing = spannable?.let {
        BaseInputConnection.getComposingSpanStart(it) to BaseInputConnection.getComposingSpanEnd(it)
    }
    return deleteBounds(
        Selection.getSelectionStart(text),
        Selection.getSelectionEnd(text),
        composing?.first ?: -1,
        composing?.second ?: -1,
        text.length
    )
}

/** [deleteBounds] from the selection's and the composing span's ends (-1 when absent). */
internal fun deleteBounds(
    selStart: Int,
    selEnd: Int,
    composingStart: Int,
    composingEnd: Int,
    length: Int
): Pair<Int, Int> {
    if (selStart < 0 || selEnd < 0) {
        return length to length
    }
    var start = minOf(selStart, selEnd)
    var end = maxOf(selStart, selEnd)
    if (composingStart >= 0 && composingEnd >= 0) {
        start = minOf(start, minOf(composingStart, composingEnd))
        end = maxOf(end, maxOf(composingStart, composingEnd))
    }
    return start to end
}

/**
 * How many KEYCODE_DEL deleting the last [units] UTF-16 units before the cursor of [text] takes,
 * native removing one character (code point) per DEL. The cursor is where BaseInputConnection
 * deletes from ([deleteBounds]).
 */
internal fun delsForUnitsBeforeCursor(text: CharSequence, units: Int): Int =
    delsForUnitsBefore(text, deleteBounds(text).first, units)

/**
 * Whether BaseInputConnection.deleteSurroundingTextInCodePoints deletes anything: it deletes
 * nothing when the [before] code points before [start], or the [after] code points after [end],
 * hold an invalid surrogate pair (a high surrogate without its low half, or the reverse).
 * Running out of text first is not invalid.
 */
internal fun codePointDeleteValid(
    text: CharSequence,
    start: Int,
    before: Int,
    end: Int,
    after: Int
): Boolean {
    if (start < 0 || end > text.length || before < 0 || after < 0) {
        return false
    }
    var index = start
    var remaining = before
    var waitingHigh = false
    while (remaining > 0) {
        if (--index < 0) {
            // The start of the text: valid unless a low surrogate there lacks its high half. The
            // range after is checked too.
            if (waitingHigh) return false
            break
        }
        val c = text[index]
        when {
            waitingHigh -> {
                if (!Character.isHighSurrogate(c)) return false
                waitingHigh = false
                --remaining
            }
            !Character.isSurrogate(c) -> --remaining
            Character.isHighSurrogate(c) -> return false
            else -> waitingHigh = true
        }
    }
    index = end
    remaining = after
    var waitingLow = false
    while (remaining > 0) {
        if (index >= text.length) {
            return !waitingLow
        }
        val c = text[index++]
        when {
            waitingLow -> {
                if (!Character.isLowSurrogate(c)) return false
                waitingLow = false
                --remaining
            }
            !Character.isSurrogate(c) -> --remaining
            Character.isLowSurrogate(c) -> return false
            else -> waitingLow = true
        }
    }
    return true
}

/**
 * [delsForUnitsBeforeCursor] for an explicit [cursor]: one DEL per code point in the units the
 * text holds before the cursor, and one per unit past its start. The field can hold less than
 * native's text (it starts empty each time the keyboard connects, and key events, from a hardware
 * keyboard or a soft keyboard's key events, reach only native), and a keyboard that sees nothing
 * before the cursor still asks to delete one unit, so those units each stay one DEL, as before. A
 * range that starts inside a surrogate pair counts its low half as one. The count never exceeds
 * [units], so it doesn't overflow.
 */
internal fun delsForUnitsBefore(text: CharSequence, cursor: Int, units: Int): Int {
    val end = cursor.coerceIn(0, text.length)
    val wanted = units.coerceAtLeast(0)
    val held = minOf(wanted, end)
    return Character.codePointCount(text, end - held, end) + (wanted - held)
}
