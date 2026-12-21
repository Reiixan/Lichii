// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

package io.github.zortos293.lichii.overlay

import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test

class TextUnitsTest {
    private val emoji = "\uD83D\uDE00"

    @Test
    fun plainText() = assertEquals(2, delsForUnitsBefore("abc", 3, 2))

    @Test
    fun onePair() = assertEquals(1, delsForUnitsBefore("a$emoji", 3, 2))

    @Test
    fun pairThenLetter() = assertEquals(2, delsForUnitsBefore("a${emoji}b", 4, 3))

    @Test
    fun halfPair() = assertEquals(1, delsForUnitsBefore("a$emoji", 3, 1))

    @Test
    fun cursorInside() = assertEquals(1, delsForUnitsBefore("a${emoji}b", 3, 2))

    @Test
    fun negative() = assertEquals(0, delsForUnitsBefore("abc", 3, -1))

    @Test
    fun emptyFieldKeepsOneDelPerUnit() = assertEquals(1, delsForUnitsBefore("", 0, 1))

    @Test
    fun cursorAtStartKeepsOneDelPerUnit() = assertEquals(2, delsForUnitsBefore("abc", 0, 2))

    @Test
    fun pastTheStart() = assertEquals(2 + 3, delsForUnitsBefore("a$emoji", 3, 6))

    @Test
    fun hugeCountDoesNotOverflow() =
        assertEquals(Int.MAX_VALUE - 1, delsForUnitsBefore("a$emoji", 3, Int.MAX_VALUE))

    @Test
    fun boundsWithoutSelectionAreTheEnd() = assertEquals(5 to 5, deleteBounds(-1, -1, -1, -1, 5))

    @Test
    fun boundsAreTheSelection() = assertEquals(2 to 4, deleteBounds(4, 2, -1, -1, 5))

    @Test
    fun boundsWidenToTheComposingText() = assertEquals(1 to 4, deleteBounds(4, 4, 1, 3, 5))

    @Test
    fun validCodePointDelete() = assertTrue(codePointDeleteValid("a$emoji", 3, 1, 3, 0))

    @Test
    fun codePointDeletePastTheStartIsValid() = assertTrue(codePointDeleteValid("a", 1, 5, 1, 0))

    @Test
    fun loneHighSurrogateBeforeIsInvalid() =
        assertFalse(codePointDeleteValid("a\uD83D", 2, 1, 2, 0))

    @Test
    fun loneLowSurrogateAtTheStartIsInvalid() =
        assertFalse(codePointDeleteValid("\uDE00", 1, 1, 1, 0))

    @Test
    fun loneLowSurrogateAfterIsInvalid() =
        assertFalse(codePointDeleteValid("a\uDE00", 1, 0, 1, 1))

    @Test
    fun runningOutBeforeStillChecksAfter() =
        assertFalse(codePointDeleteValid("a\uDE00", 1, 2, 1, 1))

    @Test
    fun runningOutBeforeWithAValidAfterIsValid() =
        assertTrue(codePointDeleteValid("ab", 1, 2, 1, 1))

    @Test
    fun zwjSequence() {
        // Man, zero-width joiner, woman: three code points, five units.
        val family = "\uD83D\uDC68\u200D\uD83D\uDC69"
        assertEquals(3, delsForUnitsBefore(family, family.length, family.length))
    }
}
