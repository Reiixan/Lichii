// SPDX-FileCopyrightText: Copyright 2025 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

package io.github.zortos293.lichii.adapters

import android.content.DialogInterface
import android.text.Html
import android.view.LayoutInflater
import android.view.ViewGroup
import android.widget.ImageView
import android.widget.TextView
import android.widget.Toast
import androidx.core.view.isVisible
import androidx.appcompat.app.AppCompatActivity
import androidx.core.content.pm.ShortcutInfoCompat
import androidx.core.content.pm.ShortcutManagerCompat
import androidx.documentfile.provider.DocumentFile
import androidx.lifecycle.ViewModelProvider
import androidx.lifecycle.lifecycleScope
import androidx.navigation.findNavController
import androidx.preference.PreferenceManager
import androidx.viewbinding.ViewBinding
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.launch
import kotlinx.coroutines.withContext
import io.github.zortos293.lichii.HomeNavigationDirections
import io.github.zortos293.lichii.R
import io.github.zortos293.lichii.LichiiApplication
import io.github.zortos293.lichii.databinding.CardGameListBinding
import io.github.zortos293.lichii.databinding.CardGameGridBinding
import io.github.zortos293.lichii.databinding.CardGameCarouselBinding
import io.github.zortos293.lichii.model.Game
import io.github.zortos293.lichii.model.GamesViewModel
import io.github.zortos293.lichii.utils.GameIconUtils
import io.github.zortos293.lichii.viewholder.AbstractViewHolder
import androidx.core.net.toUri
import androidx.core.content.edit
import com.google.android.material.dialog.MaterialAlertDialogBuilder
import io.github.zortos293.lichii.NativeLibrary
import io.github.zortos293.lichii.databinding.CardGameGridCompactBinding

class GameAdapter(private val activity: AppCompatActivity) :
    AbstractDiffAdapter<Game, GameAdapter.GameViewHolder>(exact = false) {

    companion object {
        const val VIEW_TYPE_GRID = 0
        const val VIEW_TYPE_GRID_COMPACT = 1
        const val VIEW_TYPE_LIST = 2
        const val VIEW_TYPE_CAROUSEL = 3

        fun launch(activity: AppCompatActivity, origin: android.view.View, game: Game) {
            val gameExists = DocumentFile.fromSingleUri(
                LichiiApplication.appContext,
                game.path.toUri()
            )?.exists() == true

            if (!gameExists) {
                Toast.makeText(
                    LichiiApplication.appContext,
                    R.string.loader_error_file_not_found,
                    Toast.LENGTH_LONG
                ).show()

                ViewModelProvider(activity)[GamesViewModel::class.java].reloadGames(true)
                return
            }

            val launch: () -> Unit = {
                val preferences =
                    PreferenceManager.getDefaultSharedPreferences(LichiiApplication.appContext)
                preferences.edit {
                    putLong(
                        game.keyLastPlayedTime,
                        System.currentTimeMillis()
                    )
                }

                activity.lifecycleScope.launch {
                    withContext(Dispatchers.IO) {
                        val shortcut =
                            ShortcutInfoCompat.Builder(LichiiApplication.appContext, game.path)
                                .setShortLabel(game.title)
                                .setIcon(GameIconUtils.getShortcutIcon(activity, game))
                                .setIntent(game.launchIntent)
                                .build()
                        ShortcutManagerCompat.pushDynamicShortcut(
                            LichiiApplication.appContext,
                            shortcut
                        )
                    }
                }

                val action = HomeNavigationDirections.actionGlobalEmulationActivity(game, true)
                origin.findNavController().navigate(action)
            }

            if (NativeLibrary.gameRequiresFirmware(game.programId) && !NativeLibrary.isFirmwareAvailable()) {
                MaterialAlertDialogBuilder(activity)
                    .setTitle(R.string.loader_requires_firmware)
                    .setMessage(
                        Html.fromHtml(
                            activity.getString(R.string.loader_requires_firmware_description),
                            Html.FROM_HTML_MODE_LEGACY
                        )
                    )
                    .setPositiveButton(android.R.string.ok) { _: DialogInterface?, _: Int ->
                        launch()
                    }
                    .setNegativeButton(android.R.string.cancel) { _, _ -> }
                    .show()
            } else {
                launch()
            }
        }
    }

    private var viewType = 0

    fun setViewType(type: Int) {
        viewType = type
        notifyDataSetChanged()
    }

    public var cardSize: Int = 0
        private set

    fun setCardSize(size: Int) {
        if (cardSize != size && size > 0) {
            cardSize = size
            notifyDataSetChanged()
        }
    }

    override fun getItemViewType(position: Int): Int = viewType

    override fun onCreateViewHolder(parent: ViewGroup, viewType: Int): GameViewHolder {
        val inflater = LayoutInflater.from(parent.context)
        return when (viewType) {
            VIEW_TYPE_LIST -> CardGameListBinding.inflate(inflater, parent, false).run {
                GameViewHolder(this, imageGameScreen, textGameTitle, textGameDeveloper)
            }
            VIEW_TYPE_GRID -> CardGameGridBinding.inflate(inflater, parent, false).run {
                GameViewHolder(this, imageGameScreen, textGameTitle)
            }
            VIEW_TYPE_GRID_COMPACT -> CardGameGridCompactBinding.inflate(inflater, parent, false).run {
                root.clipToOutline = true
                GameViewHolder(this, imageGameScreen, textGameTitle)
            }
            VIEW_TYPE_CAROUSEL -> CardGameCarouselBinding.inflate(inflater, parent, false).run {
                root.clipToOutline = true
                GameViewHolder(this, imageGameScreen, textGameTitle)
            }
            else -> throw IllegalArgumentException("Invalid view type")
        }
    }

    inner class GameViewHolder(
        private val binding: ViewBinding,
        private val cover: ImageView,
        private val title: TextView,
        private val developer: TextView? = null
    ) : AbstractViewHolder<Game>(binding) {
        init {
            cover.clipToOutline = true
        }

        override fun bind(model: Game) {
            GameIconUtils.loadGameIcon(model, cover)
            title.text = model.title.replace("[\\t\\n\\r]+".toRegex(), " ")
            developer?.apply {
                text = model.developer
                isVisible = model.developer.isNotBlank()
            }
            binding.root.setOnClickListener { onClick(model) }
            binding.root.setOnLongClickListener { onLongClick(model) }

            if (itemViewType == VIEW_TYPE_CAROUSEL) {
                binding.root.layoutParams.width = cardSize
                binding.root.scaleY = 0f
                binding.root.alpha = 0f
            }
        }

        fun onClick(game: Game) = launch(activity, binding.root, game)

        fun onLongClick(game: Game): Boolean {
            val action = HomeNavigationDirections.actionGlobalPerGamePropertiesFragment(game)
            binding.root.findNavController().navigate(action)
            return true
        }
    }
}
