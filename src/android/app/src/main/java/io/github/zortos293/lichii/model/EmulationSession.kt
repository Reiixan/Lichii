// SPDX-License-Identifier: GPL-3.0-or-later

package io.github.zortos293.lichii.model

import androidx.annotation.MainThread
import io.github.zortos293.lichii.NativeLibrary

@MainThread
internal class EmulationSession(
    val game: Game,
    val useCustom: Boolean,
    private val pauseNative: () -> Unit = {
        NativeLibrary.pauseEmulation()
        NativeLibrary.playTimeManagerStop()
    },
    private val run: (String, Int, Boolean) -> Unit = { path, index, frontend ->
        NativeLibrary.run(path, index, frontend)
    }
) {
    var worker: Thread? = null
        private set
    private var stopping = false
    private var pendingProgram: Int? = null
    val hasPendingProgram get() = pendingProgram != null
    var isPaused = false
        private set
    val isRunning get() = worker?.isAlive == true && !isPaused && !stopping && !hasPendingProgram

    fun onSurfaceReady(bind: () -> Unit) {
        if (stopping || isPaused) return
        val next = pendingProgram
        if (next != null) {
            worker?.join()
            pendingProgram = null
            bind()
            start(next, false)
            return
        }
        if (worker != null && !isRunning) return
        bind()
        if (worker == null) start(0, true)
    }

    fun changeProgram(programIndex: Int) {
        if (!stopping) pendingProgram = programIndex
    }

    private fun start(programIndex: Int, frontend: Boolean) {
        val thread = Thread({ run(game.path, programIndex, frontend) }, "NativeEmulation")
        worker = thread
        thread.start()
    }

    fun pause() {
        if (!isRunning) return
        pauseNative()
        isPaused = true
    }

    fun resume(bind: () -> Unit) {
        if (!isPaused || stopping) return
        if (hasPendingProgram) {
            isPaused = false
            onSurfaceReady(bind)
            return
        }
        if (worker?.isAlive != true) return
        bind()
        NativeLibrary.unpauseEmulation()
        NativeLibrary.playTimeManagerStart()
        isPaused = false
    }

    fun stop() {
        stopping = true
        if (!hasPendingProgram && worker?.isAlive == true) NativeLibrary.stopEmulation()
        pendingProgram = null
    }
}
