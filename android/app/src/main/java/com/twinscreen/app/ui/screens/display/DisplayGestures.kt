package com.twinscreen.app.ui.screens.display

import androidx.compose.foundation.gestures.awaitEachGesture
import androidx.compose.foundation.gestures.awaitFirstDown
import androidx.compose.ui.Modifier
import androidx.compose.ui.input.pointer.AwaitPointerEventScope
import androidx.compose.ui.input.pointer.PointerEvent
import androidx.compose.ui.input.pointer.PointerInputChange
import androidx.compose.ui.input.pointer.pointerInput
import androidx.compose.ui.unit.Density
import androidx.compose.ui.unit.IntSize
import androidx.compose.ui.unit.dp
import kotlin.math.abs
import kotlin.math.hypot

/** Lo que se espera al segundo dedo antes de apretar el botón: si llega después, ya hubo un clic. */
private const val SECOND_FINGER_MS = 90L

private class GestureTracker(
    viewSize: IntSize,
    firstDown: PointerInputChange,
) {
    private val width = viewSize.width.coerceAtLeast(1)
    private val height = viewSize.height.coerceAtLeast(1)

    val firstDownId = firstDown.id
    val downTimeMs = System.currentTimeMillis()
    val downX = firstDown.position.x
    val downY = firstDown.position.y

    var isMultiTouch = false
    var didTwoFingerScroll = false
    var twoFingerLastY: Float? = null
    var prevPressedCount = 1
    var twoFingerAccumY = 0f
    var sentDown = false
    var lastX = normX(downX)
    var lastY = normY(downY)

    fun normX(px: Float): Int = ((px / width) * 65535f).toInt().coerceIn(0, 65535)
    fun normY(py: Float): Int = ((py / height) * 65535f).toInt().coerceIn(0, 65535)
}

internal fun Modifier.displayTouchInput(
    density: Density,
    getViewSize: () -> IntSize,
    isTouchEnabled: () -> Boolean,
    touchQueue: TouchQueue,
    onToggleOverlay: () -> Unit,
): Modifier = pointerInput(Unit) {
    val scrollStepPx = with(density) { 12.dp.toPx() }
    val dragSlopPx = with(density) { 6.dp.toPx() }
    awaitEachGesture {
        handleDisplayGesture(
            scrollStepPx = scrollStepPx,
            dragSlopPx = dragSlopPx,
            getViewSize = getViewSize,
            isTouchEnabled = isTouchEnabled,
            touchQueue = touchQueue,
            onToggleOverlay = onToggleOverlay,
        )
    }
}

private suspend fun AwaitPointerEventScope.handleDisplayGesture(
    scrollStepPx: Float,
    dragSlopPx: Float,
    getViewSize: () -> IntSize,
    isTouchEnabled: () -> Boolean,
    touchQueue: TouchQueue,
    onToggleOverlay: () -> Unit,
) {
    val firstDown = awaitFirstDown(requireUnconsumed = true)
    val state = GestureTracker(getViewSize(), firstDown)
    try {
        while (true) {
            val event = awaitNextGestureEvent(state, isTouchEnabled(), touchQueue) ?: continue
            val pressedChanges = event.changes.filter { it.pressed }
            val pressed = pressedChanges.size
            processMultiTouch(state, pressedChanges, scrollStepPx, isTouchEnabled(), touchQueue)
            state.prevPressedCount = pressed

            val mainChange = event.changes.firstOrNull { it.id == state.firstDownId }
            if (mainChange != null) {
                processMainPointer(state, mainChange, dragSlopPx, isTouchEnabled(), touchQueue)
            }
            if (pressed == 0) {
                finishGesture(state, isTouchEnabled(), touchQueue, onToggleOverlay)
                break
            }
        }
    } finally {
        if (state.sentDown) {
            touchQueue.enqueueAction(2, state.lastX, state.lastY)
            state.sentDown = false
        }
    }
}

private suspend fun AwaitPointerEventScope.awaitNextGestureEvent(
    state: GestureTracker,
    touchEnabled: Boolean,
    touchQueue: TouchQueue,
): PointerEvent? {
    if (state.sentDown || state.isMultiTouch || !touchEnabled) {
        return awaitPointerEvent()
    }
    val rem = SECOND_FINGER_MS - (System.currentTimeMillis() - state.downTimeMs)
    if (rem > 0L) {
        val ev = withTimeoutOrNull(rem) { awaitPointerEvent() }
        if (ev == null) {
            touchQueue.enqueueAction(0, state.normX(state.downX), state.normY(state.downY))
            state.sentDown = true
            return null
        }
        return ev
    }
    touchQueue.enqueueAction(0, state.normX(state.downX), state.normY(state.downY))
    state.sentDown = true
    return awaitPointerEvent()
}

private fun processMultiTouch(
    state: GestureTracker,
    pressedChanges: List<PointerInputChange>,
    scrollStepPx: Float,
    touchEnabled: Boolean,
    touchQueue: TouchQueue,
) {
    val pressed = pressedChanges.size
    if (pressed < 2) {
        state.twoFingerLastY = null
        return
    }
    state.isMultiTouch = true
    if (state.sentDown) {
        state.sentDown = false
        touchQueue.enqueueAction(2, state.lastX, state.lastY)
    }
    val pair = pressedChanges.take(2)
    val avgY = (pair[0].position.y + pair[1].position.y) * 0.5f
    if (pressed != state.prevPressedCount) {
        state.twoFingerLastY = avgY
        return
    }
    val prevY = state.twoFingerLastY
    state.twoFingerLastY = avgY
    if (prevY == null) return

    state.twoFingerAccumY += (avgY - prevY)
    if (abs(state.twoFingerAccumY) < scrollStepPx) return

    if (!state.didTwoFingerScroll && touchEnabled) {
        // La rueda de Windows actúa donde está el cursor.
        val avgX = (pair[0].position.x + pair[1].position.x) * 0.5f
        touchQueue.enqueueAction(1, state.normX(avgX), state.normY(avgY))
    }
    // Con el táctil apagado no hay nada que desplazar: dos dedos siempre abren el panel
    state.didTwoFingerScroll = touchEnabled
    val steps = (state.twoFingerAccumY / scrollStepPx).toInt()
    state.twoFingerAccumY -= steps * scrollStepPx
    val wheelDelta = (steps * 120).coerceIn(-32000, 32000)
    if (touchEnabled && wheelDelta != 0) {
        touchQueue.enqueueAction(
            4,
            state.lastX,
            (32768 + wheelDelta).coerceIn(0, 65535),
        )
    }
}

private fun processMainPointer(
    state: GestureTracker,
    mainChange: PointerInputChange,
    dragSlopPx: Float,
    touchEnabled: Boolean,
    touchQueue: TouchQueue,
) {
    state.lastX = state.normX(mainChange.position.x)
    state.lastY = state.normY(mainChange.position.y)
    if (!mainChange.pressed || state.isMultiTouch || !touchEnabled) return

    val movedFar = hypot(
        (mainChange.position.x - state.downX).toDouble(),
        (mainChange.position.y - state.downY).toDouble(),
    ) >= dragSlopPx
    if (!state.sentDown && (movedFar || System.currentTimeMillis() - state.downTimeMs >= SECOND_FINGER_MS)) {
        touchQueue.enqueueAction(0, state.normX(state.downX), state.normY(state.downY))
        state.sentDown = true
    }
    if (state.sentDown) {
        touchQueue.enqueueMove(state.lastX, state.lastY)
    }
}

private fun finishGesture(
    state: GestureTracker,
    touchEnabled: Boolean,
    touchQueue: TouchQueue,
    onToggleOverlay: () -> Unit,
) {
    if (state.isMultiTouch) {
        if (!state.didTwoFingerScroll) {
            onToggleOverlay()
        }
    } else if (touchEnabled) {
        if (!state.sentDown) {
            touchQueue.enqueueAction(0, state.lastX, state.lastY)
        }
        touchQueue.enqueueAction(2, state.lastX, state.lastY)
        state.sentDown = false
    }
}
