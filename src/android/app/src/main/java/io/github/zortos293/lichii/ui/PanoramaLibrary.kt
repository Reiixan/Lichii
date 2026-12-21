// SPDX-License-Identifier: GPL-3.0-or-later

package io.github.zortos293.lichii.ui

import io.github.zortos293.lichii.model.Game
import info.debatty.java.stringsimilarity.Jaccard
import info.debatty.java.stringsimilarity.JaroWinkler

internal fun List<Game>.searchTitles(query: String): List<Game> {
    val term = query.trim().lowercase()
    if (term.isEmpty()) return this
    val matches = filter { it.title.contains(term, ignoreCase = true) }
    if (matches.isNotEmpty()) return matches
    val algorithm = if (term.length > 1) Jaccard(2) else JaroWinkler()
    return mapNotNull { game ->
        val score = algorithm.similarity(term, game.title.lowercase())
        if (score > 0.03) game to score else null
    }.sortedByDescending { it.second }.map { it.first }
}

internal enum class Platform { SWITCH_ONE, SWITCH_TWO }

internal val Game.platform: Platform?
    get() = if (isHomebrew) null else when (programId.toLongOrNull()?.ushr(56)) {
        1L -> Platform.SWITCH_ONE
        4L -> Platform.SWITCH_TWO
        else -> null
    }

internal class PanoramaLibrary {
    enum class Order { RECENT, TITLE, ADDED, FAVORITES }

    var platform: Platform? = null
    var order = Order.RECENT
    var selectedPath: String? = null
    var games: List<Game> = emptyList()
        private set
    var index = -1
        private set
    val selected: Game? get() = games.getOrNull(index)

    fun update(
        library: List<Game>,
        favorites: Set<String>,
        timestamp: (String) -> Long
    ) {
        val filtered = if (platform == null) library else library.filter { it.platform == platform }
        games = when (order) {
            Order.TITLE -> filtered
            Order.RECENT -> filtered.sortedByDescending { timestamp(it.keyLastPlayedTime) }
            Order.ADDED -> filtered.sortedByDescending { timestamp(it.keyAddedToLibraryTime) }
            Order.FAVORITES -> filtered.filter { it.path in favorites }
        }
        if (games.isEmpty()) {
            index = -1
        } else {
            select(games.indexOfFirst { it.path == selectedPath }.coerceAtLeast(0))
        }
    }

    fun select(position: Int): Boolean {
        val game = games.getOrNull(position) ?: return false
        index = position
        selectedPath = game.path
        return true
    }
}
