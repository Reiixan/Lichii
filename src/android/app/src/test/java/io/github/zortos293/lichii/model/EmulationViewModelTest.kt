// SPDX-License-Identifier: GPL-3.0-or-later

package io.github.zortos293.lichii.model

import io.github.zortos293.lichii.features.input.GameplayInput
import io.github.zortos293.lichii.features.input.NativeInput.ButtonState
import org.junit.Assert.assertEquals
import org.junit.Test

class EmulationViewModelTest {
    private val events = mutableListOf<String>()
    private val input = GameplayInput(
        sendButton = { guid, port, id, action -> events.add("$guid:$port button $id=$action") },
        sendAxis = { guid, port, id, value -> events.add("$guid:$port axis $id=$value") }
    )
    private val model = EmulationViewModel(input)

    @Test
    fun openingMenuReleasesEachActiveControlOnceAcrossControllers() {
        input.button("pad", 0, 99, ButtonState.PRESSED)
        input.button("pad", 0, 99, ButtonState.PRESSED)
        input.button("pad", 1, 99, ButtonState.PRESSED)
        input.axis("pad", 1, 0, 0.75f)
        input.axis("pad", 1, 0, -0.5f)
        events.clear()

        model.setDrawerOpen(true)
        model.setDrawerOpen(true)
        model.setDrawerOpen(false)
        model.setDrawerOpen(true)

        assertEquals(listOf("pad:0 button 99=0", "pad:1 button 99=0", "pad:1 axis 0=0.0"), events)
    }

    @Test
    fun alreadyReleasedInputsAreNotResentAndGameplayCanResume() {
        input.button("pad", 0, 99, ButtonState.PRESSED)
        input.button("pad", 0, 99, ButtonState.RELEASED)
        input.axis("pad", 0, 1, 0.7f)
        input.axis("pad", 0, 1, 0f)
        events.clear()

        model.setDrawerOpen(true)
        model.setDrawerOpen(false)
        input.button("pad", 0, 100, ButtonState.PRESSED)
        model.setDrawerOpen(false)

        assertEquals(listOf("pad:0 button 100=1"), events)
    }
}
