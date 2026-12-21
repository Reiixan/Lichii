// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-License-Identifier: GPL-2.0-or-later

package io.github.zortos293.lichii.adapters

import android.view.LayoutInflater
import android.view.ViewGroup
import android.widget.ImageButton
import androidx.appcompat.widget.TooltipCompat
import androidx.core.view.isVisible
import androidx.lifecycle.LifecycleOwner
import androidx.lifecycle.lifecycleScope
import io.github.zortos293.lichii.R
import io.github.zortos293.lichii.databinding.ItemGamePropertyBinding
import io.github.zortos293.lichii.model.GameProperty
import io.github.zortos293.lichii.model.InstallableProperty
import io.github.zortos293.lichii.model.SubmenuProperty
import io.github.zortos293.lichii.viewholder.AbstractViewHolder
import kotlinx.coroutines.Job
import kotlinx.coroutines.launch

class GamePropertiesAdapter(
    private val viewLifecycle: LifecycleOwner,
    properties: List<GameProperty>
) : AbstractListAdapter<GameProperty, GamePropertiesAdapter.PropertyViewHolder>(properties) {
    override fun onCreateViewHolder(parent: ViewGroup, viewType: Int) = PropertyViewHolder(
        ItemGamePropertyBinding.inflate(LayoutInflater.from(parent.context), parent, false)
    )

    override fun onViewRecycled(holder: PropertyViewHolder) {
        holder.detailsJob?.cancel()
    }

    inner class PropertyViewHolder(private val binding: ItemGamePropertyBinding) :
        AbstractViewHolder<GameProperty>(binding) {
        var detailsJob: Job? = null
            private set

        override fun bind(model: GameProperty) = with(binding) {
            detailsJob?.cancel()
            title.setText(model.titleId)
            description.setText(model.descriptionId)
            icon.setImageResource(model.iconId)
            actions.removeAllViews()
            details.isVisible = false
            next.isVisible = model is SubmenuProperty
            root.isFocusable = model is SubmenuProperty

            when (model) {
                is SubmenuProperty -> {
                    root.setOnClickListener { model.action() }
                    details.text = model.details?.invoke() ?: model.detailsFlow?.value
                    details.isVisible = !details.text.isNullOrEmpty()
                    model.detailsFlow?.let { flow ->
                        detailsJob = viewLifecycle.lifecycleScope.launch {
                            flow.collect {
                                details.text = it
                                details.isVisible = it.isNotEmpty()
                            }
                        }
                    }
                    model.secondaryActions?.filter { it.isShown }?.forEach {
                        addAction(it.iconId, it.descriptionId, it.action)
                    }
                }

                is InstallableProperty -> {
                    root.setOnClickListener(null)
                    root.isClickable = false
                    model.install?.let { addAction(R.drawable.ic_import, R.string.string_import, it) }
                    model.export?.let { addAction(R.drawable.ic_export, R.string.export, it) }
                }
            }
            actions.isVisible = actions.childCount > 0
        }

        private fun addAction(icon: Int, label: Int, action: () -> Unit) {
            val parent = binding.actions
            val button = LayoutInflater.from(parent.context)
                .inflate(R.layout.item_secondary_action_button, parent, false) as ImageButton
            button.setImageResource(icon)
            button.contentDescription = parent.context.getString(label)
            TooltipCompat.setTooltipText(button, button.contentDescription)
            button.setOnClickListener { action() }
            parent.addView(button)
        }
    }
}
