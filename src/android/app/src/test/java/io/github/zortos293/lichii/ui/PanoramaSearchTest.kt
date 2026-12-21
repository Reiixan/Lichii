// SPDX-License-Identifier: GPL-3.0-or-later

package io.github.zortos293.lichii.ui

import io.github.zortos293.lichii.model.Game
import org.junit.Assert.assertEquals
import org.junit.Test

class PanoramaSearchTest {
    private val light = Game("Signal Light", "one", "1")
    private val night = Game("Night Relay", "two", "2")
    private val signal = Game("Signal", "three", "3")
    private val games = listOf(light, night, signal)

    @Test
    fun directMatchesKeepLibraryOrderAndExcludeIncidentalLetterPairs() {
        assertEquals(listOf(light, signal), games.searchTitles(" SIGNAL "))
        assertEquals(games, games.searchTitles(" "))
    }

    @Test
    fun missesStillFindCloseTitlesWithinTheCurrentFilter() {
        assertEquals(night, games.searchTitles("Nigt Relay").first())
        assertEquals(emptyList<Game>(), listOf(signal).searchTitles("xyz"))
    }
}
