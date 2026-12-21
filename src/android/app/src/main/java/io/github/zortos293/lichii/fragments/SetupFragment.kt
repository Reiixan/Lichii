// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

package io.github.zortos293.lichii.fragments

import android.Manifest
import android.animation.ValueAnimator
import android.os.Build
import android.os.Bundle
import android.view.LayoutInflater
import android.view.View
import android.view.ViewGroup
import android.widget.LinearLayout
import androidx.activity.OnBackPressedCallback
import androidx.activity.result.contract.ActivityResultContracts
import androidx.core.app.NotificationManagerCompat
import androidx.core.view.ViewCompat
import androidx.core.view.WindowInsetsCompat
import androidx.core.view.forEachIndexed
import androidx.core.view.isInvisible
import androidx.core.view.updateLayoutParams
import androidx.core.view.updatePadding
import androidx.fragment.app.Fragment
import androidx.fragment.app.activityViewModels
import androidx.navigation.findNavController
import androidx.preference.PreferenceManager
import androidx.viewpager2.widget.ViewPager2
import com.google.android.material.transition.MaterialFadeThrough
import io.github.zortos293.lichii.LichiiApplication
import io.github.zortos293.lichii.NativeLibrary
import io.github.zortos293.lichii.R
import io.github.zortos293.lichii.adapters.SetupAdapter
import io.github.zortos293.lichii.databinding.FragmentSetupBinding
import io.github.zortos293.lichii.features.settings.model.Settings
import io.github.zortos293.lichii.model.GamesViewModel
import io.github.zortos293.lichii.model.HomeViewModel
import io.github.zortos293.lichii.model.PageButton
import io.github.zortos293.lichii.model.SetupPage
import io.github.zortos293.lichii.model.SetupWarning
import io.github.zortos293.lichii.ui.main.MainActivity
import io.github.zortos293.lichii.utils.DirectoryInitialization
import io.github.zortos293.lichii.utils.LosslessScalingHelper
import io.github.zortos293.lichii.utils.NativeConfig
import io.github.zortos293.lichii.utils.collect
import java.io.File

class SetupFragment : Fragment() {
    private var _binding: FragmentSetupBinding? = null
    private val binding get() = _binding!!

    private val homeViewModel: HomeViewModel by activityViewModels()
    private val gamesViewModel: GamesViewModel by activityViewModels()
    private val mainActivity get() = requireActivity() as MainActivity
    private lateinit var hasBeenWarned: BooleanArray
    private lateinit var pages: List<SetupPage>

    companion object {
        private const val KEY_HAS_BEEN_WARNED = "HasBeenWarned"
    }

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        exitTransition = MaterialFadeThrough()
    }

    override fun onCreateView(
        inflater: LayoutInflater,
        container: ViewGroup?,
        savedInstanceState: Bundle?
    ): View {
        _binding = FragmentSetupBinding.inflate(inflater, container, false)
        return binding.root
    }

    override fun onViewCreated(view: View, savedInstanceState: Bundle?) {
        ViewCompat.setOnApplyWindowInsetsListener(view) { root, windowInsets ->
            val safe = windowInsets.getInsets(
                WindowInsetsCompat.Type.systemBars() or WindowInsetsCompat.Type.displayCutout()
            )
            root.updatePadding(safe.left, safe.top, safe.right, safe.bottom)
            windowInsets
        }

        pages = setupPages()
        hasBeenWarned = savedInstanceState?.getBooleanArray(KEY_HAS_BEEN_WARNED)
            ?: BooleanArray(pages.size)
        val dotSize = resources.getDimensionPixelSize(R.dimen.panorama_setup_dot)
        repeat(pages.size) {
            val dot = View(requireContext())
            dot.setBackgroundResource(R.drawable.panorama_setup_dot)
            binding.steps.addView(
                dot,
                LinearLayout.LayoutParams(dotSize, dotSize).apply {
                    marginStart = dotSize / 2
                    marginEnd = dotSize / 2
                }
            )
        }

        binding.viewPager2.apply {
            adapter = SetupAdapter(pages)
            offscreenPageLimit = pages.lastIndex
            isUserInputEnabled = false
            registerOnPageChangeCallback(object : ViewPager2.OnPageChangeCallback() {
                override fun onPageSelected(position: Int) {
                    binding.buttonBack.isInvisible = position == 0
                    binding.buttonNext.setText(
                        if (position == pages.lastIndex) {
                            R.string.panorama_setup_open
                        } else {
                            R.string.continue_button
                        }
                    )
                    binding.steps.contentDescription =
                        getString(R.string.panorama_setup_step, position + 1, pages.size)
                    binding.steps.forEachIndexed { index, dot ->
                        dot.alpha = if (index == position) 1f else 0.28f
                        dot.updateLayoutParams {
                            width = if (index == position) {
                                resources.getDimensionPixelSize(R.dimen.panorama_setup_active_dot)
                            } else {
                                dotSize
                            }
                        }
                    }
                }
            })
        }

        requireActivity().onBackPressedDispatcher.addCallback(
            viewLifecycleOwner,
            object : OnBackPressedCallback(true) {
                override fun handleOnBackPressed() {
                    if (binding.viewPager2.currentItem > 0) {
                        pageBackward()
                    } else {
                        requireActivity().finish()
                    }
                }
            }
        )
        binding.buttonBack.setOnClickListener { pageBackward() }
        binding.buttonNext.setOnClickListener {
            if (binding.viewPager2.scrollState != ViewPager2.SCROLL_STATE_IDLE) {
                return@setOnClickListener
            }
            val index = binding.viewPager2.currentItem
            if (index == pages.lastIndex) {
                finishSetup()
                return@setOnClickListener
            }
            val warnings = pages[index].pageButtons.mapNotNull { button ->
                button.warning?.takeUnless { button.isComplete() }
            }
            if (warnings.isNotEmpty() && !hasBeenWarned[index]) {
                SetupWarningDialogFragment.newInstance(
                    warnings.map { it.titleId }.toIntArray(),
                    warnings.map { it.descriptionId }.toIntArray(),
                    warnings.map { it.helpLinkId }.toIntArray(),
                    index
                ).show(childFragmentManager, SetupWarningDialogFragment.TAG)
            } else {
                pageForward()
            }
        }

        homeViewModel.shouldPageForward.collect(
            viewLifecycleOwner,
            resetState = { homeViewModel.setShouldPageForward(false) }
        ) { if (it) pageForward() }
        homeViewModel.gamesDirSelected.collect(
            viewLifecycleOwner,
            resetState = { homeViewModel.setGamesDirSelected(false) }
        ) { if (it) refreshPage() }
    }

    private fun setupPages() = listOf(
        SetupPage(
            R.string.panorama_setup_welcome,
            R.string.panorama_setup_welcome_body,
            pageButtons = buildList {
                if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.TIRAMISU) {
                    add(
                        PageButton(
                            R.drawable.ic_notification,
                            R.string.notifications,
                            R.string.panorama_setup_notifications,
                            buttonAction = {
                                permissionLauncher.launch(Manifest.permission.POST_NOTIFICATIONS)
                            },
                            isComplete = {
                                NotificationManagerCompat.from(requireContext())
                                    .areNotificationsEnabled()
                            },
                            completedDescriptionId = R.string.panorama_setup_notifications_on
                        )
                    )
                }
            }
        ),
        SetupPage(
            R.string.panorama_setup_files,
            R.string.panorama_setup_files_body,
            showLogo = false,
            pageButtons = listOf(
                PageButton(
                    R.drawable.ic_key,
                    R.string.install_prod_keys,
                    R.string.install_prod_keys_description,
                    buttonAction = { getProdKey.launch(arrayOf("*/*")) },
                    isComplete = {
                        File(DirectoryInitialization.userDirectory + "/keys/prod.keys").exists() &&
                            NativeLibrary.areKeysPresent()
                    },
                    warning = SetupWarning(
                        R.string.install_prod_keys_warning,
                        R.string.install_prod_keys_warning_description
                    )
                ),
                PageButton(
                    R.drawable.panorama_settings_cpu,
                    R.string.install_firmware,
                    R.string.panorama_setup_firmware,
                    buttonAction = { getFirmware.launch(arrayOf("application/zip")) },
                    isComplete = { NativeLibrary.isFirmwareAvailable() },
                    warning = SetupWarning(
                        R.string.install_firmware_warning,
                        R.string.install_firmware_warning_description
                    )
                ),
                PageButton(
                    R.drawable.panorama_settings_folder,
                    R.string.add_game_folder,
                    R.string.panorama_setup_games,
                    buttonAction = { getGamesDirectory.launch(null) },
                    isComplete = { NativeConfig.getGameDirs().isNotEmpty() },
                    warning = SetupWarning(
                        R.string.add_games_warning,
                        R.string.add_games_warning_description
                    )
                ),
                PageButton(
                    R.drawable.panorama_settings_layers,
                    R.string.lossless_scaling,
                    R.string.panorama_setup_scaling,
                    buttonAction = { getLosslessDll.launch(arrayOf("*/*")) },
                    isComplete = { LosslessScalingHelper.isInstalled() }
                )
            )
        ),
        SetupPage(R.string.panorama_setup_ready, R.string.panorama_setup_ready_body)
    )

    override fun onResume() {
        super.onResume()
        if (binding.viewPager2.currentItem == 0) {
            refreshPage()
        }
    }

    override fun onStop() {
        super.onStop()
        NativeConfig.saveGlobalConfig()
    }

    override fun onSaveInstanceState(outState: Bundle) {
        super.onSaveInstanceState(outState)
        outState.putBooleanArray(KEY_HAS_BEEN_WARNED, hasBeenWarned)
    }

    override fun onDestroyView() {
        super.onDestroyView()
        _binding = null
    }

    private fun refreshPage() {
        val pager = _binding?.viewPager2 ?: return
        pager.adapter?.notifyItemChanged(pager.currentItem, Unit)
    }

    private val permissionLauncher =
        registerForActivityResult(ActivityResultContracts.RequestPermission()) { granted ->
            if (granted) {
                refreshPage()
            } else if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.TIRAMISU &&
                !shouldShowRequestPermissionRationale(Manifest.permission.POST_NOTIFICATIONS)
            ) {
                PermissionDeniedDialogFragment().show(
                    childFragmentManager,
                    PermissionDeniedDialogFragment.TAG
                )
            }
        }

    private val getProdKey =
        registerForActivityResult(ActivityResultContracts.OpenDocument()) { result ->
            if (result != null) {
                mainActivity.processKey(result, "keys")
                if (NativeLibrary.areKeysPresent()) {
                    refreshPage()
                }
            }
        }

    private val getFirmware =
        registerForActivityResult(ActivityResultContracts.OpenDocument()) { result ->
            if (result != null) {
                mainActivity.processFirmware(result) {
                    if (NativeLibrary.isFirmwareAvailable()) {
                        refreshPage()
                    }
                }
            }
        }

    private val getLosslessDll =
        registerForActivityResult(ActivityResultContracts.OpenDocument()) { result ->
            if (result == null) {
                return@registerForActivityResult
            }

            val resultStrings = resources.getStringArray(R.array.losslessDllResults)
            ProgressDialogFragment.newInstance(
                requireActivity(),
                R.string.lossless_scaling_installing,
                false
            ) { _, _ ->
                val installResult = LosslessScalingHelper.install(result)
                if (installResult == LosslessScalingHelper.RESULT_OK) {
                    getString(R.string.lossless_scaling_install_success)
                } else {
                    MessageDialogFragment.newInstance(
                        titleId = R.string.lossless_scaling_install_failed,
                        descriptionString = resultStrings[installResult]
                    )
                }
            }.apply {
                onDialogComplete = { refreshPage() }
            }.show(parentFragmentManager, ProgressDialogFragment.TAG)
        }

    private val getGamesDirectory =
        registerForActivityResult(ActivityResultContracts.OpenDocumentTree()) { result ->
            if (result != null) {
                mainActivity.processGamesDir(result)
            }
        }

    private fun finishSetup() {
        PreferenceManager.getDefaultSharedPreferences(LichiiApplication.appContext)
            .edit()
            .putBoolean(Settings.PREF_FIRST_APP_LAUNCH, false)
            .apply()

        gamesViewModel.reloadGames(directoriesChanged = true, firstStartup = false)

        mainActivity.finishSetup(binding.root.findNavController())
    }

    fun pageForward() = movePage(1)

    private fun pageBackward() = movePage(-1)

    private fun movePage(delta: Int) {
        val pager = _binding?.viewPager2 ?: return
        val animate = Build.VERSION.SDK_INT >= Build.VERSION_CODES.O &&
            ValueAnimator.areAnimatorsEnabled()
        pager.setCurrentItem(pager.currentItem + delta, animate)
    }

    fun setPageWarned(page: Int) {
        hasBeenWarned[page] = true
    }
}
