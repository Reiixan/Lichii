// SPDX-FileCopyrightText: Copyright 2025 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-License-Identifier: GPL-2.0-or-later

package io.github.zortos293.lichii.adapters

import android.view.LayoutInflater
import android.view.ViewGroup
import androidx.appcompat.app.AppCompatActivity
import androidx.core.view.isVisible
import androidx.lifecycle.LifecycleOwner
import androidx.lifecycle.lifecycleScope
import io.github.zortos293.lichii.R
import io.github.zortos293.lichii.databinding.CardHomeOptionBinding
import io.github.zortos293.lichii.features.settings.ui.setSettingsPanel
import io.github.zortos293.lichii.fragments.MessageDialogFragment
import io.github.zortos293.lichii.model.HomeSetting
import io.github.zortos293.lichii.viewholder.AbstractViewHolder
import kotlinx.coroutines.Job
import kotlinx.coroutines.launch

class HomeSettingAdapter(
    private val activity: AppCompatActivity,
    private val viewLifecycle: LifecycleOwner,
    options: List<HomeSetting>,
    private val heading: Int = 0
) : AbstractListAdapter<HomeSetting, HomeSettingAdapter.HomeOptionViewHolder>(options) {
    override fun onCreateViewHolder(parent: ViewGroup, viewType: Int): HomeOptionViewHolder {
        CardHomeOptionBinding.inflate(LayoutInflater.from(parent.context), parent, false)
            .also { return HomeOptionViewHolder(it) }
    }

    override fun onViewRecycled(holder: HomeOptionViewHolder) {
        holder.details?.cancel()
        super.onViewRecycled(holder)
    }

    inner class HomeOptionViewHolder(val binding: CardHomeOptionBinding) :
        AbstractViewHolder<HomeSetting>(binding) {
        var details: Job? = null
            private set

        override fun bind(model: HomeSetting) {
            val first = bindingAdapterPosition == 0
            val last = bindingAdapterPosition == itemCount - 1
            val graphics = model.titleId == R.string.preferences_graphics
            val tablet = activity.resources.getBoolean(R.bool.panorama_settings_tablet)
            binding.optionHeading.isVisible = first && heading != 0
            if (binding.optionHeading.isVisible) {
                binding.optionHeading.setText(heading)
                if (tablet && heading == R.string.panorama_settings_emulation) {
                    binding.optionHeading.isAllCaps = false
                    binding.optionHeading.textSize = 30f
                    binding.optionHeading.letterSpacing = -0.04f
                    binding.optionHeading.setTextColor(activity.getColor(R.color.panorama_text))
                }
            }
            binding.optionTitle.setText(model.titleId)
            binding.optionDescription.setText(model.descriptionId)
            binding.optionDescription.isVisible = graphics || tablet || heading == 0
            binding.optionTitle.contentDescription = if (binding.optionDescription.isVisible) {
                null
            } else {
                "${binding.optionTitle.text}\n${binding.optionDescription.text}"
            }
            binding.optionIcon.setImageResource(model.iconId)
            binding.optionIcon.setColorFilter(
                activity.getColor(if (graphics) R.color.panorama_accent else R.color.panorama_text)
            )
            binding.optionCard.apply {
                setSettingsPanel(first, last)
                minimumHeight = if (graphics) {
                    resources.getDimensionPixelSize(R.dimen.panorama_settings_graphics_height)
                } else {
                    resources.getDimensionPixelSize(R.dimen.panorama_settings_row_height)
                }
                alpha = if (model.isEnabled()) 1f else 0.55f
                isActivated = graphics
                setOnClickListener { onClick(model) }
            }
            binding.optionDivider.isVisible = !last
            details?.cancel()
            details = viewLifecycle.lifecycleScope.launch {
                model.details.collect { detail ->
                    binding.optionDetail.text = detail
                    binding.optionDetail.isVisible = detail.isNotEmpty()
                }
            }
        }

        private fun onClick(model: HomeSetting) {
            if (model.isEnabled.invoke()) {
                model.onClick.invoke()
            } else {
                MessageDialogFragment.newInstance(
                    activity,
                    titleId = model.disabledTitleId,
                    descriptionId = model.disabledMessageId
                ).show(activity.supportFragmentManager, MessageDialogFragment.TAG)
            }
        }
    }
}
