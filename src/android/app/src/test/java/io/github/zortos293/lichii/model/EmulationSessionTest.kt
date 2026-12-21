// SPDX-License-Identifier: GPL-3.0-or-later

package io.github.zortos293.lichii.model

import io.github.zortos293.lichii.features.input.GameplayInput
import java.util.concurrent.CountDownLatch
import java.util.concurrent.TimeUnit
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNull
import org.junit.Assert.assertSame
import org.junit.Assert.assertTrue
import org.junit.Test

class EmulationSessionTest {
    private val model = EmulationViewModel(GameplayInput({ _, _, _, _ -> }, { _, _, _, _ -> }))
    private val game = Game(path = "test.nro")

    @Test
    fun replacingSurfaceDuringLoadKeepsOriginalWorkerBeforeStartedCallback() {
        val loading = CountDownLatch(1)
        val release = CountDownLatch(1)
        val session = EmulationSession(game, false) { _, _, _ ->
            loading.countDown()
            release.await(5, TimeUnit.SECONDS)
        }
        model.session = session
        val surfaces = mutableListOf<Int>()
        session.onSurfaceReady { surfaces.add(1) }
        val worker = requireNotNull(session.worker)
        try {
            assertTrue(loading.await(5, TimeUnit.SECONDS))
            val restored = requireNotNull(model.session)
            restored.onSurfaceReady { surfaces.add(2) }
            assertSame(worker, restored.worker)
            assertEquals(listOf(1, 2), surfaces)
        } finally {
            release.countDown()
            worker.join()
        }
    }

    @Test
    fun onlyProgramChangeOrNewLaunchStartsAnotherWorker() {
        val calls = mutableListOf<Pair<Int, Boolean>>()
        fun launch() = EmulationSession(game, false) { _, index, frontend ->
            calls.add(index to frontend)
        }
        val session = launch()
        session.onSurfaceReady {}
        val first = requireNotNull(session.worker)
        first.join()
        assertFalse(session.isRunning)
        session.onSurfaceReady { error("A finished worker cannot consume a surface") }
        session.changeProgram(0)
        assertSame(first, session.worker)
        session.onSurfaceReady {}
        requireNotNull(session.worker).join()
        val next = launch()
        next.onSurfaceReady {}
        requireNotNull(next.worker).join()
        assertEquals(listOf(0 to true, 0 to false, 0 to true), calls)
    }

    @Test
    fun pausedProgramHandoffWaitsForResumeWithAReplacementSurface() {
        val release = CountDownLatch(1)
        val events = mutableListOf<String>()
        val session = EmulationSession(game, false, pauseNative = { events.add("paused") }) {
                _, index, frontend ->
            if (frontend) release.await(5, TimeUnit.SECONDS) else events.add("program $index")
        }
        session.onSurfaceReady {}
        val first = requireNotNull(session.worker)
        session.pause()
        release.countDown()
        first.join()
        session.changeProgram(2)
        session.onSurfaceReady { error("Still paused") }
        assertSame(first, session.worker)
        session.resume { events.add("bound") }
        requireNotNull(session.worker).join()
        assertEquals(listOf("paused", "bound", "program 2"), events)
        assertFalse(session.isPaused)
    }

    @Test
    fun stoppingDoesNotReplayRendererSetupToTheReplacementView() {
        model.setEmulationStarted(true)
        model.setIsEmulationStopping(true)
        assertFalse(model.emulationStarted.value)
        model.setEmulationStarted(true)
        assertFalse(model.emulationStarted.value)
        model.setIsEmulationStopping(false)
        model.setEmulationStarted(true)
        assertTrue(model.emulationStarted.value)
    }

    @Test
    fun romSwapReusesTheStopAlreadyDeliveredForAPendingProgram() {
        val session = EmulationSession(game, false) { _, _, _ -> }
        session.onSurfaceReady {}
        requireNotNull(session.worker).join()
        session.changeProgram(1)

        val swap = PendingRomSwap("B", session)
        session.stop()
        assertFalse(session.hasPendingProgram)
        session.onSurfaceReady { error("The pending program was superseded") }
        assertNull(swap.takeReady())
        swap.workerStopped = true
        assertEquals("B", swap.takeReady())
        assertNull(swap.takeReady())
    }

    @Test
    fun retainedSwapConsumesTheLatestLaunchOnceInEitherStopOrder() {
        for (nativeFirst in listOf(false, true)) {
            val swap = PendingRomSwap("B")
            if (nativeFirst) swap.nativeStopped = true else swap.workerStopped = true
            assertNull(swap.takeReady())
            swap.target = "C"
            if (nativeFirst) swap.workerStopped = true else swap.nativeStopped = true
            assertEquals("C", swap.takeReady())
            assertNull(swap.takeReady())
        }
    }
}
