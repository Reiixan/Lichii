// SPDX-FileCopyrightText: Copyright 2025 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-License-Identifier: GPL-2.0-or-later

package io.github.zortos293.lichii.model

import androidx.annotation.DrawableRes
import androidx.annotation.StringRes
import io.github.zortos293.lichii.R

data class SetupPage(
    @StringRes val titleId: Int,
    @StringRes val descriptionId: Int,
    val showLogo: Boolean = true,
    val pageButtons: List<PageButton> = emptyList()
)

data class PageButton(
    @DrawableRes val iconId: Int,
    @StringRes val titleId: Int,
    @StringRes val descriptionId: Int,
    val buttonAction: () -> Unit,
    val isComplete: () -> Boolean,
    @StringRes val completedDescriptionId: Int = R.string.done,
    val warning: SetupWarning? = null
)

data class SetupWarning(
    @StringRes val titleId: Int,
    @StringRes val descriptionId: Int,
    @StringRes val helpLinkId: Int = 0
)
