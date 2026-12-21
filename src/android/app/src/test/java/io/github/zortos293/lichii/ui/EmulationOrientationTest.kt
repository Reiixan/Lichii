// SPDX-License-Identifier: GPL-3.0-or-later

package io.github.zortos293.lichii.ui

import io.github.zortos293.lichii.features.settings.model.Settings.EmulationOrientation
import org.junit.Assert.assertEquals
import org.junit.Test

class EmulationOrientationTest {
    @Test
    fun keepsLandscapeChoicesAndFallsBackForLegacyPortraitAndAuto() {
        assertEquals(EmulationOrientation.Landscape, EmulationOrientation.from(1))
        assertEquals(EmulationOrientation.ReverseLandscape, EmulationOrientation.from(2))
        for (value in listOf(0, 3, 4, 5, 6)) {
            assertEquals(EmulationOrientation.SensorLandscape, EmulationOrientation.from(value))
        }
    }
}
