// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

package io.github.zortos293.lichii.ui

import android.content.Context
import android.content.Intent
import android.content.res.Configuration
import android.os.Bundle
import android.view.LayoutInflater
import android.view.View
import android.view.ViewGroup
import android.view.inputmethod.EditorInfo
import android.view.inputmethod.InputMethodManager
import android.widget.PopupMenu
import android.widget.Toast
import androidx.activity.result.contract.ActivityResultContracts
import androidx.appcompat.app.AppCompatActivity
import androidx.core.view.ViewCompat
import androidx.core.view.WindowInsetsCompat
import androidx.core.view.doOnPreDraw
import androidx.core.view.isVisible
import androidx.core.view.updatePadding
import androidx.core.widget.doOnTextChanged
import androidx.fragment.app.Fragment
import androidx.fragment.app.activityViewModels
import androidx.lifecycle.Lifecycle
import androidx.navigation.fragment.findNavController
import androidx.preference.PreferenceManager
import androidx.recyclerview.widget.RecyclerView
import androidx.recyclerview.widget.GridLayoutManager
import androidx.recyclerview.widget.LinearLayoutManager
import io.github.zortos293.lichii.HomeNavigationDirections
import io.github.zortos293.lichii.NativeLibrary
import io.github.zortos293.lichii.R
import io.github.zortos293.lichii.LichiiApplication
import io.github.zortos293.lichii.adapters.GameAdapter
import io.github.zortos293.lichii.databinding.FragmentGamesBinding
import io.github.zortos293.lichii.features.settings.ui.useSettingsMotion
import io.github.zortos293.lichii.features.settings.model.BooleanSetting
import io.github.zortos293.lichii.model.AppletInfo
import io.github.zortos293.lichii.model.Game
import io.github.zortos293.lichii.model.GamesViewModel
import io.github.zortos293.lichii.model.HomeViewModel
import io.github.zortos293.lichii.ui.main.MainActivity
import io.github.zortos293.lichii.utils.GameIconUtils
import io.github.zortos293.lichii.utils.collect
import androidx.core.content.edit

class GamesFragment : Fragment() {
    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        useSettingsMotion(savedInstanceState != null)
    }

    private var _binding: FragmentGamesBinding? = null
    private val binding get() = _binding!!

    private val header get() = binding.libraryHeader
    private val searchOnly get() = arguments?.getBoolean(PanoramaFragment.SEARCH) == true

    private var pendingPostReloadListSettle = false
    private var pendingPostReloadListSettleGeneration = 0
    private var gameListSubmitGeneration = 0
    private var committedGameListSubmitGeneration = 0

    companion object {
        private const val SEARCH_TEXT = "SearchText"
        private const val PREF_SORT_TYPE = "GamesSortType"
        private const val SEARCH_FILTER = "SearchFilter"
    }

    private val gamesViewModel: GamesViewModel by activityViewModels()
    private val homeViewModel: HomeViewModel by activityViewModels()
    private lateinit var gameAdapter: GameAdapter

    private val preferences =
        PreferenceManager.getDefaultSharedPreferences(LichiiApplication.appContext)

    private lateinit var mainActivity: MainActivity
    private val getGamesDirectory =
        registerForActivityResult(ActivityResultContracts.OpenDocumentTree()) { result ->
            if (result != null) {
                mainActivity.processGamesDir(result, true)
            }
        }

    private fun getCurrentViewType(): Int {
        if (searchOnly) return GameAdapter.VIEW_TYPE_GRID
        val isLandscape = resources.configuration.orientation == Configuration.ORIENTATION_LANDSCAPE
        val key = if (isLandscape) CarouselRecyclerView.CAROUSEL_VIEW_TYPE_LANDSCAPE else CarouselRecyclerView.CAROUSEL_VIEW_TYPE_PORTRAIT
        val fallback = if (isLandscape) GameAdapter.VIEW_TYPE_CAROUSEL else GameAdapter.VIEW_TYPE_GRID
        return preferences.getInt(key, fallback)
    }

    private fun setCurrentViewType(type: Int) {
        val isLandscape = resources.configuration.orientation == Configuration.ORIENTATION_LANDSCAPE
        val key = if (isLandscape) CarouselRecyclerView.CAROUSEL_VIEW_TYPE_LANDSCAPE else CarouselRecyclerView.CAROUSEL_VIEW_TYPE_PORTRAIT
        preferences.edit { putInt(key, type) }
    }
    override fun onCreateView(
        inflater: LayoutInflater,
        container: ViewGroup?,
        savedInstanceState: Bundle?
    ): View {
        _binding = FragmentGamesBinding.inflate(inflater, container, false)
        return binding.root
    }

    override fun onViewCreated(view: View, savedInstanceState: Bundle?) {
        super.onViewCreated(view, savedInstanceState)
        homeViewModel.setStatusBarShadeVisibility(false)
        mainActivity = requireActivity() as MainActivity

        currentFilter = if (searchOnly) {
            savedInstanceState?.getInt(SEARCH_FILTER, R.id.all) ?: R.id.all
        } else {
            preferences.getInt(PREF_SORT_TYPE, View.NO_ID)
        }
        if (savedInstanceState != null) {
            header.searchText.setText(savedInstanceState.getString(SEARCH_TEXT))
        }

        gameAdapter = GameAdapter(
            requireActivity() as AppCompatActivity
        )

        applyGridGamesBinding()

        binding.swipeRefresh.apply {
            setOnRefreshListener { gamesViewModel.reloadGames(false) }
            setProgressBackgroundColorSchemeColor(requireContext().getColor(R.color.panorama_raised))
            setColorSchemeColors(requireContext().getColor(R.color.panorama_accent))
        }

        gamesViewModel.isReloading.collect(viewLifecycleOwner) {
            binding.swipeRefresh.isRefreshing = it
            updateNotice()
        }
        gamesViewModel.games.collect(viewLifecycleOwner, Lifecycle.State.STARTED) { filterAndSearch(it) }
        gamesViewModel.shouldSwapData.collect(
            viewLifecycleOwner,
            resetState = { gamesViewModel.setShouldSwapData(false) }
        ) {
            if (it) {
                filterAndSearch()
            }
        }
        gamesViewModel.shouldScrollToTop.collect(
            viewLifecycleOwner,
            resetState = { gamesViewModel.setShouldScrollToTop(false) }
        ) { if (it) scrollToTop() }

        gamesViewModel.shouldScrollAfterReload.collect(viewLifecycleOwner) { shouldScroll ->
            if (shouldScroll) {
                pendingPostReloadListSettle = true
                pendingPostReloadListSettleGeneration = gameListSubmitGeneration
                schedulePostReloadListSettle()
                gamesViewModel.setShouldScrollAfterReload(false)
            }
        }

        setupTopView()
        if (searchOnly && savedInstanceState == null) {
            header.searchText.doOnPreDraw { if (_binding != null) focusSearch() }
        }
        setInsets()
    }

    private fun applyGridGamesBinding() {
        binding.gridGames.apply {
            val isLandscape = resources.configuration.orientation == Configuration.ORIENTATION_LANDSCAPE
            val currentViewType = getCurrentViewType()
            val savedViewType = if (isLandscape || currentViewType != GameAdapter.VIEW_TYPE_CAROUSEL) currentViewType else GameAdapter.VIEW_TYPE_GRID

            //This prevents Grid/List views from reusing scaled or otherwise modified ViewHolders left over from the carousel.
            adapter = null
            recycledViewPool.clear()

            gameAdapter.setViewType(savedViewType)

            // Set the correct layout manager
            layoutManager = when (savedViewType) {
                GameAdapter.VIEW_TYPE_GRID, GameAdapter.VIEW_TYPE_GRID_COMPACT -> {
                    val tile = if (savedViewType == GameAdapter.VIEW_TYPE_GRID_COMPACT) {
                        R.dimen.library_tile_compact
                    } else {
                        R.dimen.library_tile
                    }
                    val width = resources.configuration.screenWidthDp * resources.displayMetrics.density
                    val columns = (width / resources.getDimension(tile)).toInt().coerceAtLeast(2)
                    GridLayoutManager(context, columns)
                }
                GameAdapter.VIEW_TYPE_LIST -> {
                    val columns = resources.getInteger(R.integer.game_columns_list)
                    GridLayoutManager(context, columns)
                }
                GameAdapter.VIEW_TYPE_CAROUSEL -> {
                    LinearLayoutManager(context, RecyclerView.HORIZONTAL, false)
                }
                else -> throw IllegalArgumentException("Invalid view type: $savedViewType")
            }
            if (savedViewType != GameAdapter.VIEW_TYPE_CAROUSEL) {
                (this as? CarouselRecyclerView)?.setupCarousel(false)
                clipToPadding = false
                val margin = resources.getDimensionPixelSize(R.dimen.library_margin)
                setPadding(margin, 0, margin, margin)
            }
            adapter = gameAdapter
            ViewCompat.requestApplyInsets(binding.root)
        }
    }

    override fun onSaveInstanceState(outState: Bundle) {
        super.onSaveInstanceState(outState)
        if (_binding != null) {
            outState.putString(SEARCH_TEXT, header.searchText.text.toString())
            outState.putInt(SEARCH_FILTER, currentFilter)
        }
    }

    override fun onPause() {
        super.onPause()
        if (getCurrentViewType() == GameAdapter.VIEW_TYPE_CAROUSEL) {
            gamesViewModel.lastScrollPosition = (binding.gridGames as? CarouselRecyclerView)?.getClosestChildPosition() ?: 0
        }
    }

    override fun onResume() {
        super.onResume()
        if (currentFilter == R.id.recent || currentFilter == R.id.filter_recently_played) {
            filterAndSearch()
        }
        if (getCurrentViewType() == GameAdapter.VIEW_TYPE_CAROUSEL) {
            (binding.gridGames as? CarouselRecyclerView)?.setupCarousel(true)
            (binding.gridGames as? CarouselRecyclerView)?.restoreScrollState(gamesViewModel.lastScrollPosition)
        }
    }

    private fun updateNotice() {
        binding.noticeText.isVisible =
            gameAdapter.itemCount == 0 && !gamesViewModel.isReloading.value
        binding.noticeText.setText(
            when {
                gamesViewModel.games.value.isNotEmpty() -> R.string.panorama_no_matches
                gamesViewModel.scanFailed -> R.string.panorama_scan_failed
                else -> R.string.panorama_empty_detail
            }
        )
    }

    private fun submitGameList(games: List<Game>) {
        val submitGeneration = ++gameListSubmitGeneration
        val adapter = gameAdapter
        val previous = adapter.currentList.firstOrNull()
        adapter.submitList(games) {
            if (_binding == null || adapter !== gameAdapter) return@submitList
            val artwork = games.firstOrNull()
            if (artwork == null) {
                GameIconUtils.clearGameIcon(binding.backdrop)
            } else if (artwork != previous || binding.backdrop.drawable == null) {
                GameIconUtils.loadGameIcon(artwork, binding.backdrop)
            }
            updateNotice()
            if (committedGameListSubmitGeneration < submitGeneration) {
                committedGameListSubmitGeneration = submitGeneration
            }
            schedulePostReloadListSettle()
        }
    }


    private fun schedulePostReloadListSettle() {
        if (!pendingPostReloadListSettle || _binding == null) return

        binding.gridGames.doOnPreDraw {
            if (!pendingPostReloadListSettle || _binding == null) return@doOnPreDraw
            if (committedGameListSubmitGeneration < pendingPostReloadListSettleGeneration) {
                schedulePostReloadListSettle()
                return@doOnPreDraw
            }
            pendingPostReloadListSettle = false

            if (!header.searchText.hasFocus()) {
                (binding.gridGames as? CarouselRecyclerView)?.refreshView()
            }
        }
    }

    private fun setupTopView() = with(header) {
        toolbar.isVisible = !searchOnly
        filters.isVisible = searchOnly
        done.isVisible = searchOnly
        backHome.setOnClickListener { findNavController().popBackStack() }
        done.setOnClickListener {
            ViewCompat.getWindowInsetsController(root)?.hide(WindowInsetsCompat.Type.ime())
            findNavController().popBackStack()
        }
        clearButton.isVisible = !searchText.text.isNullOrEmpty()
        searchText.doOnTextChanged { text, _, _, _ ->
            clearButton.isVisible = !text.isNullOrEmpty()
            filterAndSearch()
        }
        searchText.setOnEditorActionListener { _, action, _ ->
            if (action != EditorInfo.IME_ACTION_SEARCH) return@setOnEditorActionListener false
            ViewCompat.getWindowInsetsController(root)?.hide(WindowInsetsCompat.Type.ime())
            true
        }
        clearButton.setOnClickListener { searchText.text.clear() }
        if (searchOnly) {
            val tabs = listOf(all, favorites, recent)
            tabs.forEach { tab ->
                tab.isSelected = tab.id == currentFilter
                tab.setOnClickListener {
                    tabs.forEach { it.isSelected = it == tab }
                    currentFilter = tab.id
                    filterAndSearch()
                }
            }
        } else {
            viewButton.setOnClickListener { showViewMenu(it) }
            filterButton.setOnClickListener { showFilterMenu(it) }
            settingsButton.setOnClickListener { navigateToSettings() }
            addDirectory.isVisible = BooleanSetting.ENABLE_FOLDER_BUTTON.getBoolean()
            addDirectory.setOnClickListener {
                getGamesDirectory.launch(Intent(Intent.ACTION_OPEN_DOCUMENT_TREE).data)
            }
            launchQlaunch.isVisible = BooleanSetting.ENABLE_QLAUNCH_BUTTON.getBoolean() &&
                NativeLibrary.isFirmwareAvailable()
            launchQlaunch.setOnClickListener { launchQLaunch() }
        }
    }

    private fun navigateToSettings() {
        val navController = findNavController()
        navController.navigate(R.id.action_gamesFragment_to_homeSettingsFragment)
    }

    private fun showViewMenu(anchor: View) {
        val popup = PopupMenu(anchor.context, anchor)
        popup.menuInflater.inflate(R.menu.menu_game_views, popup.menu)
        val isLandscape = resources.configuration.orientation == Configuration.ORIENTATION_LANDSCAPE
        if (!isLandscape) {
            popup.menu.findItem(R.id.view_carousel)?.isVisible = false
        }

        val currentViewType = getCurrentViewType()
        when (currentViewType) {
            GameAdapter.VIEW_TYPE_LIST -> popup.menu.findItem(R.id.view_list).isChecked = true
            GameAdapter.VIEW_TYPE_GRID_COMPACT -> popup.menu.findItem(R.id.view_grid_compact).isChecked = true
            GameAdapter.VIEW_TYPE_GRID -> popup.menu.findItem(R.id.view_grid).isChecked = true
            GameAdapter.VIEW_TYPE_CAROUSEL -> popup.menu.findItem(R.id.view_carousel).isChecked = true
        }

        popup.setOnMenuItemClickListener { item ->
            when (item.itemId) {
                R.id.view_grid -> {
                    if (getCurrentViewType() == GameAdapter.VIEW_TYPE_CAROUSEL) onPause()
                    setCurrentViewType(GameAdapter.VIEW_TYPE_GRID)
                    applyGridGamesBinding()
                    item.isChecked = true
                    true
                }

                R.id.view_grid_compact -> {
                    if (getCurrentViewType() == GameAdapter.VIEW_TYPE_CAROUSEL) onPause()
                    setCurrentViewType(GameAdapter.VIEW_TYPE_GRID_COMPACT)
                    applyGridGamesBinding()
                    item.isChecked = true
                    true
                }

                R.id.view_list -> {
                    if (getCurrentViewType() == GameAdapter.VIEW_TYPE_CAROUSEL) onPause()
                    setCurrentViewType(GameAdapter.VIEW_TYPE_LIST)
                    applyGridGamesBinding()
                    item.isChecked = true
                    true
                }

                R.id.view_carousel -> {
                    if (!item.isChecked || getCurrentViewType() != GameAdapter.VIEW_TYPE_CAROUSEL) {
                        setCurrentViewType(GameAdapter.VIEW_TYPE_CAROUSEL)
                        applyGridGamesBinding()
                        item.isChecked = true
                        onResume()
                    }
                    true
                }

                else -> false
            }
        }

        popup.show()
    }

    private fun showFilterMenu(anchor: View) {
        val popup = PopupMenu(anchor.context, anchor)
        popup.menuInflater.inflate(R.menu.menu_game_filters, popup.menu)

        // Set checked state based on current filter
        when (currentFilter) {
            R.id.alphabetical -> popup.menu.findItem(R.id.alphabetical).isChecked = true
            R.id.filter_recently_played -> popup.menu.findItem(R.id.filter_recently_played).isChecked =
                true

            R.id.filter_recently_added -> popup.menu.findItem(R.id.filter_recently_added).isChecked =
                true
        }

        popup.setOnMenuItemClickListener { item ->
            currentFilter = item.itemId
            preferences.edit { putInt(PREF_SORT_TYPE, currentFilter) }
            filterAndSearch()
            true
        }

        popup.show()
    }

    // Track current filter
    private var currentFilter = View.NO_ID

    private fun filterAndSearch(baseList: List<Game> = gamesViewModel.games.value) {
        val filteredList: List<Game> = when (currentFilter) {
            R.id.alphabetical -> baseList.sortedBy { it.title }
            R.id.favorites -> {
                val favorites = preferences.getStringSet(PanoramaFragment.FAVORITES, emptySet()).orEmpty()
                baseList.filter { it.path in favorites }
            }
            R.id.recent -> baseList.filter {
                preferences.getLong(it.keyLastPlayedTime, 0L) > 0L
            }.sortedByDescending { preferences.getLong(it.keyLastPlayedTime, 0L) }
            R.id.filter_recently_played -> {
                baseList.filter {
                    val lastPlayedTime = preferences.getLong(it.keyLastPlayedTime, 0L)
                    lastPlayedTime > (System.currentTimeMillis() - 24 * 60 * 60 * 1000)
                }.sortedByDescending { preferences.getLong(it.keyLastPlayedTime, 0L) }
            }
            R.id.filter_recently_added -> {
                baseList.filter {
                    val addedTime = preferences.getLong(it.keyAddedToLibraryTime, 0L)
                    addedTime > (System.currentTimeMillis() - 24 * 60 * 60 * 1000)
                }.sortedByDescending { preferences.getLong(it.keyAddedToLibraryTime, 0L) }
            }
            else -> baseList
        }

        val results = filteredList.searchTitles(header.searchText.text.toString())
        submitGameList(results)
        gamesViewModel.setFilteredGames(results)
    }

    private fun focusSearch() {
        header.searchText.requestFocus()
        val imm = requireActivity()
            .getSystemService(Context.INPUT_METHOD_SERVICE) as InputMethodManager?
        imm?.showSoftInput(header.searchText, InputMethodManager.SHOW_IMPLICIT)
    }

    override fun onDestroyView() {
        super.onDestroyView()
        _binding = null
    }

    private fun scrollToTop() {
        if (_binding != null) {
            binding.gridGames.smoothScrollToPosition(0)
        }
    }

    private fun launchQLaunch() {
        try {
            val appletPath = NativeLibrary.getAppletLaunchPath(AppletInfo.QLaunch.entryId)
            if (appletPath.isEmpty()) {
                Toast.makeText(
                    requireContext(),
                    R.string.applets_error_applet,
                    Toast.LENGTH_SHORT
                ).show()
                return
            }

            NativeLibrary.setCurrentAppletId(AppletInfo.QLaunch.appletId)

            val qlaunchGame = Game(
                title = getString(R.string.qlaunch_applet),
                path = appletPath
            )

            val action = HomeNavigationDirections.actionGlobalEmulationActivity(qlaunchGame)
            findNavController().navigate(action)
        } catch (e: Exception) {
            Toast.makeText(
                requireContext(),
                "Failed to launch QLaunch: ${e.message}",
                Toast.LENGTH_SHORT
            ).show()
        }
    }

    private fun setInsets() {
        ViewCompat.setOnApplyWindowInsetsListener(binding.root) { _, insets ->
            val bars = insets.getInsets(
                WindowInsetsCompat.Type.systemBars() or WindowInsetsCompat.Type.displayCutout()
            )
            val ime = insets.getInsets(WindowInsetsCompat.Type.ime())
            val carousel = getCurrentViewType() == GameAdapter.VIEW_TYPE_CAROUSEL
            val short = resources.configuration.orientation == Configuration.ORIENTATION_LANDSCAPE
            header.toolbar.isVisible = !searchOnly && !(short && ime.bottom > 0)
            header.filters.isVisible = searchOnly && !(short && ime.bottom > 0)
            binding.content.updatePadding(
                left = bars.left,
                top = bars.top,
                right = bars.right,
                bottom = maxOf(ime.bottom, if (carousel) 0 else bars.bottom)
            )
            insets
        }
    }
}
