// SPDX-License-Identifier: GPL-3.0-or-later

package io.github.zortos293.lichii.ui

import android.animation.ValueAnimator
import android.graphics.Color
import android.graphics.Typeface
import android.graphics.drawable.GradientDrawable
import android.view.Gravity
import android.view.KeyEvent
import android.view.View
import android.view.ViewGroup
import android.widget.FrameLayout
import android.widget.ImageView
import android.widget.TextView
import androidx.core.view.children
import androidx.core.view.updatePaddingRelative
import androidx.recyclerview.widget.LinearLayoutManager
import androidx.recyclerview.widget.RecyclerView
import com.google.android.material.imageview.ShapeableImageView
import io.github.zortos293.lichii.R
import io.github.zortos293.lichii.model.Game
import io.github.zortos293.lichii.utils.GameIconUtils
import kotlin.math.abs

internal class PanoramaRail(
    private val rail: RecyclerView,
    private val library: PanoramaLibrary,
    private val tile: Int,
    private val onSelect: (Game) -> Unit,
    private val isFavorite: (Game) -> Boolean,
    private val onPlay: () -> Unit,
    private val onFavorite: () -> Unit,
    private val onOptions: () -> Unit
) : RecyclerView.Adapter<PanoramaRail.Cover>() {
    private val layout = LinearLayoutManager(rail.context, RecyclerView.HORIZONTAL, false)
    private val rtl get() = rail.layoutDirection == View.LAYOUT_DIRECTION_RTL
    private val margin = rail.resources.getDimensionPixelSize(R.dimen.panorama_margin)
    private var anchor = 0

    init {
        rail.layoutManager = layout
        rail.adapter = this
        rail.itemAnimator = null
        rail.updatePaddingRelative(start = margin)
        rail.addOnLayoutChangeListener { _, _, _, _, _, _, _, _, _ ->
            anchor = ((rail.width - tile) / 2 - margin).coerceIn(0, tile * 3 / 4)
            val end = (rail.width - margin - tile - anchor).coerceAtLeast(0)
            if (rail.paddingEnd != end) {
                rail.updatePaddingRelative(end = end)
                rail.post { scrollToSelection() }
            }
        }
        rail.addOnScrollListener(object : RecyclerView.OnScrollListener() {
            override fun onScrolled(view: RecyclerView, dx: Int, dy: Int) {
                if (dx == 0) return
                val nearest = view.children.minByOrNull { abs(distance(it)) } ?: return
                select(view.getChildAdapterPosition(nearest), scroll = false)
            }

            override fun onScrollStateChanged(view: RecyclerView, state: Int) {
                if (state != RecyclerView.SCROLL_STATE_IDLE) return
                val selected = layout.findViewByPosition(library.index) ?: return
                val offset = distance(selected)
                if (offset != 0) view.smoothScrollBy(offset, 0)
            }
        })
        rail.setOnKeyListener { _, key, event ->
            if (event.action != KeyEvent.ACTION_DOWN) return@setOnKeyListener false
            when (key) {
                KeyEvent.KEYCODE_DPAD_LEFT -> select(library.index + if (rtl) 1 else -1)
                KeyEvent.KEYCODE_DPAD_RIGHT -> select(library.index + if (rtl) -1 else 1)
                KeyEvent.KEYCODE_BUTTON_X -> if (event.repeatCount == 0) onFavorite()
                KeyEvent.KEYCODE_BUTTON_Y -> if (event.repeatCount == 0) onOptions()
                KeyEvent.KEYCODE_DPAD_CENTER, KeyEvent.KEYCODE_ENTER, KeyEvent.KEYCODE_BUTTON_A ->
                    if (event.repeatCount == 0) onPlay()
                else -> return@setOnKeyListener false
            }
            true
        }
    }

    private fun offset(position: Int) = if (position > 0) anchor else 0

    private fun distance(child: View): Int {
        val target = margin + offset(rail.getChildAdapterPosition(child))
        return if (rtl) child.right - (rail.width - target) else child.left - target
    }

    private fun scrollToSelection() {
        if (library.index >= 0) layout.scrollToPositionWithOffset(library.index, offset(library.index))
    }

    fun refresh() {
        rail.stopScroll()
        notifyDataSetChanged()
        scrollToSelection()
    }

    fun select(position: Int, scroll: Boolean = true) {
        if (position == library.index || !library.select(position)) return
        rail.children.forEach {
            (rail.getChildViewHolder(it) as Cover).highlight(rail.getChildAdapterPosition(it) == position, true)
        }
        onSelect(library.games[position])
        if (scroll) scrollToSelection()
    }

    override fun getItemCount() = library.games.size

    override fun onCreateViewHolder(parent: ViewGroup, viewType: Int) =
        Cover(FrameLayout(parent.context))

    override fun onBindViewHolder(holder: Cover, position: Int) {
        holder.bind(library.games[position])
        holder.highlight(position == library.index)
    }

    inner class Cover(private val frame: FrameLayout) : RecyclerView.ViewHolder(frame) {
        private val card = FrameLayout(frame.context)
        private val art = ShapeableImageView(frame.context)
        private val fallback = TextView(frame.context)
        private val star = ImageView(frame.context)
        private val ring = GradientDrawable().apply {
            cornerRadius = tile * 0.14f
            setStroke((tile / 52).coerceAtLeast(2), frame.context.getColor(R.color.panorama_accent))
        }

        init {
            frame.layoutParams = RecyclerView.LayoutParams(tile, ViewGroup.LayoutParams.MATCH_PARENT)
            frame.addView(card, FrameLayout.LayoutParams(tile, tile, Gravity.START or Gravity.CENTER_VERTICAL))
            card.background = ring
            val inset = (tile / 24).coerceAtLeast(1)
            card.setPadding(inset, inset, inset, inset)
            fallback.gravity = Gravity.BOTTOM or Gravity.START
            fallback.setTextSize(android.util.TypedValue.COMPLEX_UNIT_PX, tile * 0.134f)
            fallback.typeface = Typeface.create("sans-serif-black", Typeface.NORMAL)
            fallback.letterSpacing = -0.035f
            fallback.isAllCaps = true
            fallback.clipToOutline = true
            fallback.importantForAccessibility = View.IMPORTANT_FOR_ACCESSIBILITY_NO
            fallback.setTextColor(Color.WHITE)
            fallback.setShadowLayer(inset * 0.6f, 0f, 1f, Color.BLACK)
            fallback.setPadding(inset * 2, inset, inset * 2, inset * 2)
            fallback.maxLines = 2
            fallback.ellipsize = android.text.TextUtils.TruncateAt.END
            card.addView(fallback)
            art.scaleType = ImageView.ScaleType.CENTER_CROP
            art.shapeAppearanceModel = art.shapeAppearanceModel.withCornerSize(tile * 0.1f)
            card.addView(art)
            star.setImageResource(R.drawable.panorama_star_fill)
            star.setColorFilter(frame.context.getColor(R.color.panorama_accent))
            star.importantForAccessibility = View.IMPORTANT_FOR_ACCESSIBILITY_NO
            card.addView(star, FrameLayout.LayoutParams(tile / 7, tile / 7, Gravity.START or Gravity.TOP).apply {
                marginStart = inset * 2
                topMargin = inset * 2
            })
            frame.setOnClickListener { select(bindingAdapterPosition) }
            frame.setOnLongClickListener {
                select(bindingAdapterPosition)
                onOptions()
                true
            }
        }

        fun bind(game: Game) {
            frame.contentDescription = game.title
            fallback.text = game.title
            fallback.background = PanoramaLandscape(game.title)
            star.visibility = if (isFavorite(game)) View.VISIBLE else View.GONE
            GameIconUtils.loadGameIcon(game, art, useDefaultIcon = false)
        }

        fun highlight(active: Boolean, animate: Boolean = false) {
            if (animate && frame.isSelected == active) return
            frame.isSelected = active
            ring.alpha = if (active) 255 else 0
            val scale = if (active) 1f else 0.86f
            card.animate().cancel()
            if (animate && android.os.Build.VERSION.SDK_INT >= 26 && ValueAnimator.areAnimatorsEnabled()) {
                card.animate().scaleX(scale).scaleY(scale).setDuration(145).start()
            } else {
                card.scaleX = scale
                card.scaleY = scale
            }
        }
    }
}
