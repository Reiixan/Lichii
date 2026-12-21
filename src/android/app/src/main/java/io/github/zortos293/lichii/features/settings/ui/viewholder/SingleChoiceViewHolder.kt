// SPDX-License-Identifier: GPL-2.0-or-later

package io.github.zortos293.lichii.features.settings.ui.viewholder

import android.view.View
import io.github.zortos293.lichii.R
import io.github.zortos293.lichii.databinding.ListItemSettingBinding
import io.github.zortos293.lichii.features.settings.model.IntSetting
import io.github.zortos293.lichii.features.settings.model.view.IntSingleChoiceSetting
import io.github.zortos293.lichii.features.settings.model.view.SettingsItem
import io.github.zortos293.lichii.features.settings.model.view.SingleChoiceSetting
import io.github.zortos293.lichii.features.settings.model.view.StringSingleChoiceSetting
import io.github.zortos293.lichii.features.settings.ui.SettingsAdapter
import io.github.zortos293.lichii.utils.ViewUtils.setVisible

class SingleChoiceViewHolder(val binding: ListItemSettingBinding, adapter: SettingsAdapter) :
    SettingViewHolder(binding.root, adapter) {
    private lateinit var setting: SettingsItem

    override fun bind(item: SettingsItem) {
        setting = item
        val context = binding.root.context
        val compact = adapter.graphics && context.resources.getBoolean(R.bool.panorama_settings_wide)
        val title = if (compact) {
            when (item.setting) {
                IntSetting.RENDERER_RESOLUTION -> context.getString(R.string.panorama_settings_resolution)
                IntSetting.RENDERER_ANTI_ALIASING -> context.getString(R.string.panorama_settings_antialiasing)
                IntSetting.RENDERER_SCALING_FILTER -> context.getString(R.string.panorama_settings_filter)
                else -> item.title
            }
        } else {
            item.title
        }
        binding.textSettingName.text = title
        val brief = compact && item.setting == IntSetting.RENDERER_ACCURACY
        binding.textSettingName.contentDescription = if (brief) "${item.title}\n${item.description}" else null
        binding.textSettingDescription.setVisible(!brief && item.description.isNotEmpty())
        binding.textSettingDescription.text = item.description

        val featured = adapter.graphics && item.setting == IntSetting.RENDERER_RESOLUTION
        binding.root.isActivated = featured
        binding.textSettingValue.setTextColor(
            context.getColor(if (featured) R.color.panorama_accent else R.color.panorama_settings_secondary)
        )
        binding.textSettingValue.setCompoundDrawablesRelativeWithIntrinsicBounds(
            0, 0, R.drawable.panorama_settings_down, 0
        )
        binding.textSettingValue.text = when (item) {
            is SingleChoiceSetting -> {
                val values = context.resources.getIntArray(item.valuesId)
                val index = values.indexOf(item.getSelectedValue(item.needsRuntimeGlobal))
                context.resources.getStringArray(item.choicesId).getOrNull(index)
            }

            is StringSingleChoiceSetting -> item.getSelectedValue(item.needsRuntimeGlobal)
            is IntSingleChoiceSetting -> item.getChoiceAt(item.getSelectedValue(item.needsRuntimeGlobal))
            else -> null
        }
        binding.textSettingValue.setVisible(binding.textSettingValue.text.isNotEmpty())

        binding.buttonClear.setVisible(setting.clearable)
        binding.buttonClear.setOnClickListener {
            adapter.onClearClick(setting, bindingAdapterPosition)
        }

        setStyle(setting.isEditable, binding)
    }

    override fun onClick(clicked: View) {
        if (!setting.isEditable) {
            return
        }

        when (setting) {
            is SingleChoiceSetting -> adapter.onSingleChoiceClick(
                setting as SingleChoiceSetting,
                bindingAdapterPosition
            )

            is StringSingleChoiceSetting -> {
                adapter.onStringSingleChoiceClick(
                    setting as StringSingleChoiceSetting,
                    bindingAdapterPosition
                )
            }

            is IntSingleChoiceSetting -> {
                adapter.onIntSingleChoiceClick(
                    setting as IntSingleChoiceSetting,
                    bindingAdapterPosition
                )
            }
        }
    }

    override fun onLongClick(clicked: View): Boolean {
        if (setting.isEditable) {
            return adapter.onLongClick(setting, bindingAdapterPosition)
        }
        return false
    }
}
