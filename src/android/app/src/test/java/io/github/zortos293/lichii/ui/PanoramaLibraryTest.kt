// SPDX-License-Identifier: GPL-3.0-or-later

package io.github.zortos293.lichii.ui

import io.github.zortos293.lichii.model.Game
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNull
import org.junit.Test

class PanoramaLibraryTest {
    private val first = Game("A", "a", (1L shl 56).toString())
    private val second = Game("B", "b", (4L shl 56).toString())
    private val homebrew = Game("C", "c", "0", isHomebrew = true)
    private val games = listOf(first, second, homebrew)
    private val shelf = PanoramaLibrary()

    @Test
    fun keepsSelectionByPathAcrossReorderingAndClearsMissingResults() {
        shelf.update(games, emptySet()) { if (it == second.keyLastPlayedTime) 10 else 0 }
        assertEquals(second, shelf.selected)
        shelf.select(1)
        assertEquals(first, shelf.selected)
        shelf.order = PanoramaLibrary.Order.ADDED
        shelf.update(games, emptySet()) { if (it == homebrew.keyAddedToLibraryTime) 20 else 0 }
        assertEquals(homebrew, shelf.games.first())
        assertEquals(first, shelf.selected)
        shelf.order = PanoramaLibrary.Order.FAVORITES
        shelf.update(games, setOf(second.path)) { 0 }
        assertEquals(second, shelf.selected)
        assertFalse(shelf.select(-1))
        assertFalse(shelf.select(1))
        shelf.update(games, emptySet()) { 0 }
        assertNull(shelf.selected)
    }

    @Test
    fun filtersDecimalTitleIdsWithoutAssigningUnknownGamesToAPlatform() {
        val all = games + Game("D", "d", "unknown")
        shelf.platform = Platform.SWITCH_TWO
        shelf.update(all, emptySet()) { 0 }
        assertEquals(listOf(second), shelf.games)
        shelf.platform = Platform.SWITCH_ONE
        shelf.update(all, emptySet()) { 0 }
        assertEquals(listOf(first), shelf.games)
        shelf.platform = null
        shelf.update(all, emptySet()) { 0 }
        assertEquals(all, shelf.games)
    }
}
