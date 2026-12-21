// SPDX-FileCopyrightText: Copyright 2025 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-License-Identifier: GPL-2.0-or-later

package io.github.zortos293.lichii.adapters

import android.content.res.ColorStateList
import android.view.LayoutInflater
import android.view.ViewGroup
import androidx.core.view.ViewCompat
import androidx.core.view.isVisible
import io.github.zortos293.lichii.R
import io.github.zortos293.lichii.databinding.PageButtonBinding
import io.github.zortos293.lichii.databinding.PageSetupBinding
import io.github.zortos293.lichii.model.SetupPage
import io.github.zortos293.lichii.viewholder.AbstractViewHolder

class SetupAdapter(pages: List<SetupPage>) :
    AbstractListAdapter<SetupPage, SetupAdapter.SetupPageViewHolder>(pages) {
    override fun onCreateViewHolder(parent: ViewGroup, viewType: Int) = SetupPageViewHolder(
        PageSetupBinding.inflate(LayoutInflater.from(parent.context), parent, false)
    )

    class SetupPageViewHolder(private val binding: PageSetupBinding) :
        AbstractViewHolder<SetupPage>(binding) {
        override fun bind(model: SetupPage) {
            binding.intro.apply {
                logo.isVisible = model.showLogo
                textTitle.setText(model.titleId)
                textDescription.setText(model.descriptionId)
                ViewCompat.setAccessibilityHeading(textTitle, true)
            }

            val container = binding.pageButtonContainer
            container.isVisible = model.pageButtons.isNotEmpty()
            binding.actionPanel?.isVisible = container.isVisible
            if (container.childCount > model.pageButtons.size) {
                container.removeViews(model.pageButtons.size, container.childCount - model.pageButtons.size)
            }
            model.pageButtons.forEachIndexed { index, button ->
                val row = container.getChildAt(index)?.let(PageButtonBinding::bind)
                    ?: PageButtonBinding.inflate(LayoutInflater.from(container.context), container, true)
                row.icon.setImageResource(button.iconId)
                row.title.setText(button.titleId)
                val complete = button.isComplete()
                row.root.isFocusable = !complete
                ViewCompat.setScreenReaderFocusable(row.root, complete)
                if (complete) {
                    row.description.setText(button.completedDescriptionId)
                    row.status.setImageResource(R.drawable.ic_check)
                    row.status.imageTintList = ColorStateList.valueOf(
                        container.context.getColor(R.color.panorama_setup_accent)
                    )
                    row.root.setOnClickListener(null)
                    row.root.isClickable = false
                } else {
                    row.status.setImageResource(R.drawable.panorama_settings_next)
                    row.status.imageTintList = null
                    row.description.setText(button.descriptionId)
                    row.root.setOnClickListener { button.buttonAction() }
                }
            }
        }
    }
}
