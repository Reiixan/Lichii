// SPDX-License-Identifier: GPL-3.0-or-later

package io.github.zortos293.lichii.features.settings.ui

import android.animation.ValueAnimator
import android.content.pm.ActivityInfo
import android.graphics.drawable.GradientDrawable
import android.os.Build
import android.view.LayoutInflater
import android.view.View
import android.view.ViewGroup
import android.widget.TextView
import androidx.appcompat.app.AppCompatActivity
import androidx.core.view.WindowCompat
import androidx.fragment.app.Fragment
import com.google.android.material.transition.MaterialSharedAxis
import io.github.zortos293.lichii.NativeLibrary
import io.github.zortos293.lichii.R

internal fun Fragment.useSettingsMotion(restored: Boolean) {
    if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.O && !ValueAnimator.areAnimatorsEnabled()) return
    fun slide(forward: Boolean) = MaterialSharedAxis(MaterialSharedAxis.X, forward).apply {
        duration = 220
        excludeTarget(R.id.panorama_settings_sidebar, true)
    }
    if (!restored) enterTransition = slide(true)
    returnTransition = slide(false)
    reenterTransition = slide(false)
    exitTransition = slide(true)
}

internal fun AppCompatActivity.applySettingsChrome() {
    theme.applyStyle(R.style.panorama_settings_theme, true)
    if (NativeLibrary.isRunning() || NativeLibrary.isPaused()) {
        requestedOrientation = ActivityInfo.SCREEN_ORIENTATION_BEHIND
    }
    WindowCompat.getInsetsController(window, window.decorView).apply {
        isAppearanceLightStatusBars = false
        isAppearanceLightNavigationBars = false
    }
}

internal fun ViewGroup.addSettingsDestination(
    title: Int,
    icon: Int,
    selected: Boolean = false,
    onClick: () -> Unit
) {
    val row = LayoutInflater.from(context)
        .inflate(R.layout.panorama_settings_destination, this, false) as TextView
    row.isSelected = selected
    row.setText(title)
    val color = context.getColor(if (selected) R.color.panorama_accent else R.color.panorama_text)
    row.setTextColor(color)
    val image = context.getDrawable(icon)?.mutate()
    image?.setTint(color)
    row.setCompoundDrawablesRelativeWithIntrinsicBounds(image, null, null, null)
    row.setOnClickListener { onClick() }
    addView(row)
}

internal fun View.setSettingsPanel(first: Boolean, last: Boolean) {
    val radius = 20f * resources.displayMetrics.density
    val top = if (first) radius else 0f
    val bottom = if (last) radius else 0f
    background = GradientDrawable().apply {
        setColor(context.getColor(R.color.panorama_settings_panel))
        cornerRadii = floatArrayOf(top, top, top, top, bottom, bottom, bottom, bottom)
    }
}
