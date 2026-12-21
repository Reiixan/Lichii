// SPDX-License-Identifier: GPL-3.0-or-later

package io.github.zortos293.lichii.ui

import android.animation.ValueAnimator
import android.graphics.Color
import android.graphics.drawable.GradientDrawable
import android.graphics.drawable.LayerDrawable
import android.os.Bundle
import android.view.View
import android.view.ViewGroup
import android.widget.LinearLayout
import android.widget.PopupMenu
import androidx.activity.result.contract.ActivityResultContracts
import androidx.core.content.edit
import androidx.core.os.bundleOf
import androidx.core.view.ViewCompat
import androidx.core.view.WindowInsetsCompat
import androidx.core.view.isVisible
import androidx.core.view.updateLayoutParams
import androidx.core.view.updatePadding
import androidx.fragment.app.Fragment
import androidx.fragment.app.activityViewModels
import androidx.lifecycle.Lifecycle
import androidx.navigation.fragment.findNavController
import androidx.preference.PreferenceManager
import io.github.zortos293.lichii.HomeNavigationDirections
import io.github.zortos293.lichii.NativeLibrary
import io.github.zortos293.lichii.R
import io.github.zortos293.lichii.adapters.GameAdapter
import io.github.zortos293.lichii.databinding.FragmentPanoramaBinding
import io.github.zortos293.lichii.features.settings.model.BooleanSetting
import io.github.zortos293.lichii.model.Game
import io.github.zortos293.lichii.model.GamesViewModel
import io.github.zortos293.lichii.model.HomeViewModel
import io.github.zortos293.lichii.ui.PanoramaLibrary.Order
import io.github.zortos293.lichii.ui.main.MainActivity
import io.github.zortos293.lichii.utils.GameIconUtils
import io.github.zortos293.lichii.utils.collect
import kotlin.math.roundToInt

class PanoramaFragment : Fragment(R.layout.fragment_panorama) {
    companion object {
        const val SEARCH = "openSearch"
        internal const val FAVORITES = "panoramaFavorites"
        private const val ORDER = "panoramaOrder"
        private const val SELECTED = "panoramaSelected"
        private const val PLATFORM = "panoramaPlatform"
    }

    private val games: GamesViewModel by activityViewModels()
    private val home: HomeViewModel by activityViewModels()
    private val library = PanoramaLibrary()
    private val preferences by lazy { PreferenceManager.getDefaultSharedPreferences(requireContext()) }
    private val folder = registerForActivityResult(ActivityResultContracts.OpenDocumentTree()) {
        if (it != null) (requireActivity() as MainActivity).processGamesDir(it, true)
    }

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        library.selectedPath = savedInstanceState?.getString(SELECTED)
        library.platform = Platform.entries.find { it.name == savedInstanceState?.getString(PLATFORM) }
        library.order = Order.entries.find { it.name == preferences.getString(ORDER, null) } ?: Order.RECENT
    }

    override fun onSaveInstanceState(outState: Bundle) {
        super.onSaveInstanceState(outState)
        outState.putString(SELECTED, library.selectedPath)
        outState.putString(PLATFORM, library.platform?.name)
    }

    override fun onViewCreated(view: View, savedInstanceState: Bundle?) {
        home.setStatusBarShadeVisibility(false)
        val binding = FragmentPanoramaBinding.bind(view)
        val screen = PanoramaScreen(binding, library, NativeLibrary::playTimeManagerGetPlayTime)
        val allowFolder = BooleanSetting.ENABLE_FOLDER_BUTTON.getBoolean()
        binding.add.isVisible = allowFolder
        binding.add.setOnClickListener { folder.launch(null) }
        binding.search.setOnClickListener {
            findNavController().navigate(R.id.gamesFragment, bundleOf(SEARCH to true))
        }
        binding.library.setOnClickListener { findNavController().navigate(R.id.gamesFragment) }
        binding.allGames.setOnClickListener { binding.library.performClick() }
        binding.settings.setOnClickListener { findNavController().navigate(R.id.homeSettingsFragment) }
        binding.settingsTab.setOnClickListener { binding.settings.performClick() }
        binding.play.setOnClickListener {
            library.selected?.let { GameAdapter.launch(requireActivity() as MainActivity, view, it) }
        }
        binding.options.setOnClickListener {
            library.selected?.let {
                findNavController().navigate(HomeNavigationDirections.actionGlobalPerGamePropertiesFragment(it))
            }
        }

        fun refresh() {
            val favorites = preferences.getStringSet(FAVORITES, emptySet()).orEmpty()
            library.update(games.games.value, favorites) { preferences.getLong(it, 0L) }
            screen.render(favorites, games.games.value.isEmpty(), games.isReloading.value, games.scanFailed)
        }

        binding.favorite.setOnClickListener {
            val path = library.selected?.path ?: return@setOnClickListener
            val favorites = preferences.getStringSet(FAVORITES, emptySet()).orEmpty().toMutableSet()
            if (!favorites.add(path)) favorites.remove(path)
            preferences.edit { putStringSet(FAVORITES, favorites) }
            refresh()
        }
        binding.sort.setOnClickListener { anchor ->
            val popup = PopupMenu(requireContext(), anchor)
            Order.entries.forEach { order ->
                popup.menu.add(order.label()).setOnMenuItemClickListener {
                    library.order = order
                    preferences.edit { putString(ORDER, order.name) }
                    refresh()
                    true
                }
            }
            popup.show()
        }
        fun View.filter(platform: Platform?) = setOnClickListener {
            library.platform = platform
            refresh()
        }
        binding.all.filter(null)
        binding.switchOne.filter(Platform.SWITCH_ONE)
        binding.switchTwo.filter(Platform.SWITCH_TWO)
        binding.home.setOnClickListener { screen.rewind() }
        binding.emptyAction.setOnClickListener {
            if (games.scanFailed && games.games.value.isEmpty()) {
                games.reloadGames(false)
            } else if (games.games.value.isEmpty()) {
                if (allowFolder) folder.launch(null) else binding.settings.performClick()
            } else {
                library.platform = null
                library.order = Order.RECENT
                preferences.edit { putString(ORDER, library.order.name) }
                refresh()
            }
        }
        games.games.collect(viewLifecycleOwner, Lifecycle.State.RESUMED) { refresh() }
        games.isReloading.collect(viewLifecycleOwner) { refresh() }
    }
}

private fun Order.label() = when (this) {
    Order.RECENT -> R.string.search_recently_played
    Order.TITLE -> R.string.alphabetical
    Order.ADDED -> R.string.search_recently_added
    Order.FAVORITES -> R.string.panorama_favorites
}

internal class PanoramaScreen(
    private val binding: FragmentPanoramaBinding,
    private val selection: PanoramaLibrary,
    private val playTime: (String) -> Long
) {
    private val resources = binding.root.resources
    private val wide = resources.configuration.screenWidthDp >= 720
    private val compact = resources.configuration.screenHeightDp < 560
    private val tile = when {
        compact -> dp(92)
        wide -> resources.getDimensionPixelSize(R.dimen.panorama_tile)
        else -> minOf(dp(152), dp(resources.configuration.screenWidthDp) / 3)
    }
    private var favorites = emptySet<String>()
    private var featuredPath: String? = null
    private val shelfAdapter = PanoramaRail(
        binding.rail, selection, tile, ::showGame, { it.path in favorites },
        { binding.play.performClick() },
        { binding.favorite.performClick() },
        { binding.options.performClick() }
    )

    private fun dp(size: Int) = (size * resources.displayMetrics.density).roundToInt()

    init {
        with(binding) {
            ViewCompat.setOnApplyWindowInsetsListener(content) { v, insets ->
                val safe = insets.getInsets(WindowInsetsCompat.Type.systemBars() or WindowInsetsCompat.Type.displayCutout())
                v.updatePadding(safe.left, safe.top, safe.right, safe.bottom)
                insets
            }
            tabs.isVisible = !wide
            settings.isVisible = wide
            libraryLabel.isVisible = wide
            count.isVisible = wide
            allGames.isVisible = wide
            if (wide) {
                shelf.removeView(filters)
                header.addView(filters, 1, LinearLayout.LayoutParams(dp(274), dp(48)).apply {
                    marginStart = dp(if (compact) 14 else 34)
                })
                actions.updateLayoutParams { width = dp(332) }
                if (resources.configuration.screenWidthDp >= 960) {
                    search.setText(R.string.home_search_games)
                    search.minWidth = dp(210)
                }
                hints.text = resources.getString(
                    R.string.panorama_shortcuts, resources.getString(R.string.panorama_favorite),
                    resources.getString(R.string.panorama_options), resources.getString(R.string.play)
                )
            } else {
                spacer.updateLayoutParams<LinearLayout.LayoutParams> { weight = 0.18f }
            }
            if (!wide || compact) binding.rail.updateLayoutParams { height = tile + dp(16) }
            if (compact) {
                title.textSize = 31f
                title.updateLayoutParams { height = dp(40) }
                actions.updateLayoutParams<LinearLayout.LayoutParams> {
                    height = dp(48)
                    topMargin = dp(4)
                }
                shelf.updateLayoutParams<LinearLayout.LayoutParams> { topMargin = dp(4) }
                emptyIcon.isVisible = false
            }
            val shade = GradientDrawable(
                GradientDrawable.Orientation.TOP_BOTTOM,
                intArrayOf(0xA00C0C13.toInt(), Color.TRANSPARENT, 0x270C0C13, 0xCF0C0C13.toInt(), 0xFF0C0C13.toInt())
            )
            artwork.foreground = if (wide) LayerDrawable(arrayOf(
                GradientDrawable(GradientDrawable.Orientation.LEFT_RIGHT,
                    intArrayOf(0xF50C0C13.toInt(), 0x830C0C13.toInt(), Color.TRANSPARENT)),
                shade
            )) else shade
            actions.addOnLayoutChangeListener { _, _, _, _, _, _, _, _, _ ->
                val bottom = IntArray(2)
                actions.getLocationInWindow(bottom)
                val height = bottom[1] + actions.height
                if (height > 0 && artwork.layoutParams.height != height) {
                    artwork.updateLayoutParams { this.height = height }
                }
            }
        }
    }

    fun rewind() = shelfAdapter.select(0)

    fun render(
        favorites: Set<String>,
        emptyLibrary: Boolean,
        loading: Boolean,
        scanFailed: Boolean = false
    ) = with(binding) {
        this@PanoramaScreen.favorites = favorites
        val selected = selection.selected
        details.isVisible = selected != null
        empty.isVisible = selected == null
        binding.rail.isVisible = selected != null
        shortcuts.isVisible = wide && !compact && selected != null
        shelf.isVisible = !emptyLibrary
        filters.isVisible = !emptyLibrary
        all.isSelected = selection.platform == null
        switchOne.isSelected = selection.platform == Platform.SWITCH_ONE
        switchTwo.isSelected = selection.platform == Platform.SWITCH_TWO
        if (wide) {
            sort.setText(selection.order.label())
            count.text = resources.getQuantityString(R.plurals.panorama_game_count, selection.games.size, selection.games.size)
        }
        shelfAdapter.refresh()
        if (selected != null) {
            showGame(selected)
            if (!root.isInTouchMode && !root.hasFocus()) binding.rail.requestFocus()
        } else {
            featuredPath = null
            GameIconUtils.clearGameIcon(artwork)
            artwork.updateLayoutParams { height = ViewGroup.LayoutParams.MATCH_PARENT }
            emptyTitle.setText(when {
                !emptyLibrary -> R.string.panorama_no_matches
                loading -> R.string.panorama_loading
                scanFailed -> R.string.panorama_scan_failed
                else -> R.string.panorama_empty_title
            })
            emptyDetail.isVisible = emptyLibrary && !loading && !scanFailed && add.isVisible
            emptyAction.isVisible = !loading || !emptyLibrary || add.isVisible
            emptyAction.setText(when {
                !emptyLibrary -> R.string.panorama_all_games
                scanFailed -> R.string.panorama_retry
                add.isVisible -> R.string.add_game_folder
                else -> R.string.preferences_settings
            })
        }
    }

    private fun showGame(game: Game) = with(binding) {
        if (featuredPath != null && featuredPath != game.path) {
            artwork.animate().cancel()
            artwork.alpha = 1f
            if (android.os.Build.VERSION.SDK_INT >= 26 && ValueAnimator.areAnimatorsEnabled()) {
                artwork.alpha = 0.58f
                artwork.animate().alpha(1f).setDuration(180).start()
            }
        }
        featuredPath = game.path
        title.text = game.title
        badge.isVisible = game.platform != null || game.isHomebrew
        badge.setText(when (game.platform) {
            Platform.SWITCH_ONE -> R.string.panorama_switch_one
            Platform.SWITCH_TWO -> R.string.panorama_switch_two
            null -> R.string.panorama_homebrew
        })
        val minutes = playTime(game.programId) / 60
        history.isVisible = minutes > 0 || game.isHomebrew
        history.setCompoundDrawablesRelativeWithIntrinsicBounds(
            if (minutes > 0) R.drawable.panorama_clock else 0, 0, 0, 0
        )
        history.text = when {
            minutes >= 60 -> resources.getString(R.string.panorama_time, minutes / 60, minutes % 60)
            minutes > 0 -> resources.getString(R.string.panorama_minutes, minutes)
            game.isHomebrew -> "NRO"
            else -> ""
        }
        val saved = game.path in favorites
        favorite.setImageResource(if (saved) R.drawable.panorama_star_fill else R.drawable.panorama_star)
        favorite.setColorFilter(root.context.getColor(if (saved) R.color.panorama_accent else R.color.panorama_text))
        favorite.contentDescription = resources.getString(if (saved) R.string.panorama_unfavorite else R.string.panorama_favorite)
        GameIconUtils.loadGameIcon(game, artwork)
    }
}
