// SPDX-License-Identifier: GPL-3.0-or-later

package io.github.zortos293.lichii.model

import android.content.Intent
import androidx.lifecycle.ViewModel
import io.github.zortos293.lichii.features.input.GameplayInput
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow

internal class PendingRomSwap<T : Any>(var target: T?, session: EmulationSession? = null) {
    var nativeStopped = session?.hasPendingProgram == true
    var workerStopped = false

    fun takeReady(): T? {
        if (!nativeStopped || !workerStopped) return null
        return target.also { target = null }
    }
}

class EmulationViewModel internal constructor(
    internal val gameplayInput: GameplayInput
) : ViewModel() {
    constructor() : this(GameplayInput())

    internal var session: EmulationSession? = null
    internal var pendingSwap: PendingRomSwap<Intent>? = null

    val emulationStarted: StateFlow<Boolean> get() = _emulationStarted
    private val _emulationStarted = MutableStateFlow(false)

    val isEmulationStopping: StateFlow<Boolean> get() = _isEmulationStopping
    private val _isEmulationStopping = MutableStateFlow(false)

    private val _emulationStopped = MutableStateFlow(false)
    val emulationStopped = _emulationStopped.asStateFlow()

    private val _programChanged = MutableStateFlow(-1)
    val programChanged = _programChanged.asStateFlow()

    val shaderProgress: StateFlow<Int> get() = _shaderProgress
    private val _shaderProgress = MutableStateFlow(0)

    val totalShaders: StateFlow<Int> get() = _totalShaders
    private val _totalShaders = MutableStateFlow(0)

    val shaderMessage: StateFlow<String> get() = _shaderMessage
    private val _shaderMessage = MutableStateFlow("")

    private val _drawerOpen = MutableStateFlow(false)
    val drawerOpen = _drawerOpen.asStateFlow()

    fun setEmulationStarted(started: Boolean) {
        _emulationStarted.value = started && !_isEmulationStopping.value
    }

    fun setIsEmulationStopping(value: Boolean) {
        _isEmulationStopping.value = value
        if (value) _emulationStarted.value = false
    }

    fun setEmulationStopped(value: Boolean) {
        if (value) {
            _emulationStarted.value = false
        }
        _emulationStopped.value = value
    }

    fun setProgramChanged(programIndex: Int) {
        _programChanged.value = programIndex
    }

    fun setShaderProgress(progress: Int) {
        _shaderProgress.value = progress
    }

    fun setTotalShaders(max: Int) {
        _totalShaders.value = max
    }

    fun setShaderMessage(msg: String) {
        _shaderMessage.value = msg
    }

    fun updateProgress(msg: String, progress: Int, max: Int) {
        setShaderMessage(msg)
        setShaderProgress(progress)
        setTotalShaders(max)
    }

    fun setDrawerOpen(value: Boolean) {
        if (value && !_drawerOpen.value) gameplayInput.release()
        _drawerOpen.value = value
    }
}
