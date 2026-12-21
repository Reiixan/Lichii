// SPDX-License-Identifier: GPL-3.0-or-later

package io.github.zortos293.lichii.features.input

internal class GameplayInput(
    private val sendButton: (String, Int, Int, Int) -> Unit = NativeInput::onGamePadButtonEvent,
    private val sendAxis: (String, Int, Int, Float) -> Unit = NativeInput::onGamePadAxisEvent
) {
    private data class Control(val guid: String, val port: Int, val id: Int)

    private val buttons = mutableSetOf<Control>()
    private val axes = mutableSetOf<Control>()

    fun button(guid: String, port: Int, id: Int, action: Int) {
        val key = Control(guid, port, id)
        if (action == NativeInput.ButtonState.PRESSED) buttons.add(key) else buttons.remove(key)
        sendButton(guid, port, id, action)
    }

    fun axis(guid: String, port: Int, id: Int, value: Float) {
        val key = Control(guid, port, id)
        if (value != 0f) axes.add(key) else axes.remove(key)
        sendAxis(guid, port, id, value)
    }

    fun release() {
        buttons.forEach { sendButton(it.guid, it.port, it.id, NativeInput.ButtonState.RELEASED) }
        axes.forEach { sendAxis(it.guid, it.port, it.id, 0f) }
        buttons.clear()
        axes.clear()
    }
}
