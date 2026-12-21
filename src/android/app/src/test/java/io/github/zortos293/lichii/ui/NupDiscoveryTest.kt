// SPDX-License-Identifier: GPL-3.0-or-later

package io.github.zortos293.lichii.ui

import io.github.zortos293.lichii.model.Game
import io.github.zortos293.lichii.utils.FileUtil
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test

class NupDiscoveryTest {
    @Test
    fun nupReachesTheSameMetadataCheckAsOtherGameCandidates() {
        for (name in listOf("demo.nup", "Game 1.2.NUP", "Écho #1.NuP")) {
            val extension = FileUtil.getExtension(name)
            assertTrue(extension in Game.extensions)
            assertTrue(extension in Game.containerExtensions)
        }
        for (name in listOf("demo.nup.bak", "nup", "demo.nx")) {
            assertFalse(FileUtil.getExtension(name) in Game.extensions)
        }
    }

    @Test
    fun switchTwoNupIsFoundByMetadataTitleAndKeepsItsDocumentUri() {
        val uri = "content://games/tree/library/document/42"
        val game = Game("Aurora Vale", uri, 0x0400000000002000L.toString())
        val library = PanoramaLibrary().apply { platform = Platform.SWITCH_TWO }
        library.update(listOf(game), emptySet()) { 0 }
        assertEquals(uri, library.selected?.path)
        assertEquals(listOf(game), library.games.searchTitles("aurora"))
    }
}
