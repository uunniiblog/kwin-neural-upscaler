// SPDX-FileCopyrightText: 2026 kwin-neural-upscaler contributors
// SPDX-License-Identifier: GPL-2.0-or-later
#include "inputrouter.h"

#include "target.h"
#include "neuralupscaler.h"

#include <effect/effectwindow.h>
#include <input_event.h>
#include <options.h>
#include <pointer_input.h>
#include <wayland/seat.h>
#include <wayland/surface.h>
#include <wayland_server.h>
#include <window.h>
#include <workspace.h>

#include <KDecoration3/Decoration>

#include <QCoreApplication>
#include <QHoverEvent>
#include <QMouseEvent>

namespace KWin
{

InputRouter::InputRouter(NeuralUpscalerEffect *effect)
    : InputEventFilter(InputFilterOrder::Popup)
    , m_effect(effect)
{
}

InputRouter::~InputRouter() = default;

bool InputRouter::route(Target *target, const QPointF &pos, std::chrono::microseconds time)
{
    SeatInterface *seat = waylandServer()->seat();
    seat->setTimestamp(time);
    const bool newOwner = m_owner != target;
    m_owner = target;
    m_lastPos = pos;

    QMatrix4x4 transformation;
    Window *window = nullptr;
    if (m_buttons != Qt::NoButton && m_grabWindow) {
        // implicit grab: keep sending to the pressed window, wherever the pointer is
        window = m_grabWindow;
        transformation = target->inputTransformation(window, pos);
        if (seat->focusedPointerSurfaceTransformation() != transformation) {
            seat->setFocusedPointerSurfaceTransformation(transformation);
        }
        m_transformation = transformation;
        seat->notifyPointerMotion(pos);
        return true;
    } else {
        window = target->inputWindowAt(pos, &transformation);
    }

    if (!window || !window->surface()) {
        if (seat->focusedPointerSurface()) {
            seat->notifyPointerLeave();
        }
        return true;
    }
    if (seat->focusedPointerSurface() != window->surface()) {
        seat->notifyPointerEnter(window->surface(), pos, transformation);
    } else if (!newOwner && seat->focusedPointerSurfaceTransformation() == m_transformation && transformation != m_transformation) {
        // still our own mapping, which moves with the pointer (curved CRT look)
        seat->setFocusedPointerSurfaceTransformation(transformation);
        seat->notifyPointerMotion(pos);
    } else if (newOwner || seat->focusedPointerSurfaceTransformation() != transformation) {
        // KWin updates its own pointer focus before the input filters run:
        // when the pointer crosses the game's real (small) window, KWin has
        // just entered this very surface with its native transform at this
        // position. Compare with what the seat really uses, not with what we
        // last set; a motion to the same global position would be dropped,
        // so re-enter with ours.
        seat->notifyPointerLeave();
        seat->notifyPointerEnter(window->surface(), pos, transformation);
    } else {
        seat->notifyPointerMotion(pos);
    }
    m_transformation = transformation;
    return true;
}

// The title bar of a dialog that is part of the image. KWin's own handling
// works at the pointer's real position, so its buttons get their events, and
// the drag is done, from here.
bool InputRouter::decorationPress(Target *target, PointerButtonEvent *event)
{
    Window *w = target->dialogDecorationAt(event->position);
    if (!w) {
        return false;
    }
    const QPointF q = target->globalToNative(event->position).map(event->position);
    const QPointF local = q - w->frameGeometry().topLeft();
    m_decoration = w;
    m_dragOffset = local;
    QHoverEvent hover(QEvent::HoverMove, local, local, local);
    QCoreApplication::sendEvent(w->decoration(), &hover);
    QMouseEvent press(QEvent::MouseButtonPress, local, event->position, event->button, event->buttons, event->modifiers);
    press.setAccepted(false);
    QCoreApplication::sendEvent(w->decoration(), &press);
    m_decorationDrag = !press.isAccepted() && event->button == Qt::LeftButton;
    return true;
}

void InputRouter::decorationMotion(const QPointF &pos)
{
    if (!m_owner || !m_decoration) {
        return;
    }
    const QPointF q = m_owner->globalToNative(pos).map(pos);
    if (m_decorationDrag) {
        m_owner->moveDialog(m_decoration, q - m_dragOffset);
    } else if (m_decoration->decoration()) {
        const QPointF local = q - m_decoration->frameGeometry().topLeft();
        QHoverEvent hover(QEvent::HoverMove, local, local, local);
        QCoreApplication::sendEvent(m_decoration->decoration(), &hover);
    }
}

void InputRouter::decorationRelease(PointerButtonEvent *event)
{
    const QPointer<Window> w = m_decoration;
    m_decoration.clear();
    m_decorationDrag = false;
    if (!m_owner || !w || !w->decoration()) {
        return;
    }
    const QPointF q = m_owner->globalToNative(event->position).map(event->position);
    const QPointF local = q - w->frameGeometry().topLeft();
    QMouseEvent release(QEvent::MouseButtonRelease, local, event->position, event->button, event->buttons, event->modifiers);
    QCoreApplication::sendEvent(w->decoration(), &release);
    if (w && w->decoration()) { // the button may have closed it
        QHoverEvent leave(QEvent::HoverLeave, QPointF(), QPointF(), QPointF());
        QCoreApplication::sendEvent(w->decoration(), &leave);
    }
}

void InputRouter::release(const QPointF &pos)
{
    if (!m_owner) {
        return;
    }
    m_owner.clear();
    m_grabWindow.clear();
    m_decoration.clear();
    m_decorationDrag = false;
    SeatInterface *seat = waylandServer()->seat();
    // give the seat back to whatever KWin thinks has pointer focus
    Window *focus = input()->pointer()->focus();
    if (focus && focus->surface()) {
        seat->notifyPointerEnter(focus->surface(), pos, focus->inputTransformation());
    } else if (seat->focusedPointerSurface()) {
        seat->notifyPointerLeave();
    }
}

void InputRouter::targetRemoved(Target *target)
{
    if (m_owner == target) {
        release(m_lastPos);
    }
}

bool InputRouter::pointerMotion(PointerMotionEvent *event)
{
    Target *target = nullptr;
    if (m_owner && m_buttons != Qt::NoButton) {
        target = m_owner;
    } else {
        target = m_effect->targetForInput(event->position, event->modifiers);
    }
    if (!target) {
        release(event->position);
        return false;
    }
    if (m_decoration) {
        m_lastPos = event->position;
        decorationMotion(event->position);
        return true;
    }
    return route(target, event->position, event->timestamp);
}

bool InputRouter::pointerButton(PointerButtonEvent *event)
{
    Target *target = m_owner;
    if (!target || m_buttons == Qt::NoButton) {
        target = m_effect->targetForInput(event->position, event->modifiers);
    }

    // Meta + drag moves the native window in windowed mode (the enlarged
    // image covers it, so KWin would otherwise move whatever lies beneath).
    if (!target && event->state == PointerButtonState::Pressed && m_buttons == Qt::NoButton
        && (event->modifiers & Qt::MetaModifier)) {
        if (Target *t = m_effect->windowedTargetAt(event->position)) {
            workspace()->performWindowOperation(t->window()->window(), Options::UnrestrictedMoveOp);
            return true;
        }
    }

    if (!target) {
        if (m_owner) {
            release(event->position);
        }
        return false;
    }
    if (m_owner != target || m_buttons == Qt::NoButton) {
        route(target, event->position, event->timestamp);
    }
    if (event->state == PointerButtonState::Pressed && m_buttons == Qt::NoButton) {
        if (Window *w = target->dialogDecorationAt(event->position)) {
            target->activateForInput(w);
            decorationPress(target, event);
        } else {
            QMatrix4x4 unused;
            m_grabWindow = target->inputWindowAt(event->position, &unused);
            target->activateForInput(m_grabWindow);
        }
    }
    m_buttons = event->buttons;
    if (m_decoration) {
        if (m_buttons == Qt::NoButton) {
            decorationRelease(event);
            route(target, event->position, event->timestamp); // what is there now
        }
        return true;
    }

    SeatInterface *seat = waylandServer()->seat();
    seat->setTimestamp(event->timestamp);
    seat->notifyPointerButton(event->nativeButton, event->state);

    if (m_buttons == Qt::NoButton) {
        m_grabWindow.clear();
        // the pointer may have left the image while the button was held
        if (m_effect->targetForInput(event->position, event->modifiers) != target) {
            seat->notifyPointerFrame();
            release(event->position);
            return true;
        }
    }
    return true;
}

bool InputRouter::pointerFrame()
{
    if (!m_owner) {
        return false;
    }
    waylandServer()->seat()->notifyPointerFrame();
    return true;
}

bool InputRouter::pointerAxis(PointerAxisEvent *event)
{
    Target *target = m_owner;
    if (!target || m_buttons == Qt::NoButton) {
        target = m_effect->targetForInput(event->position, event->modifiers);
    }
    if (!target) {
        return false;
    }
    if (m_owner != target) {
        route(target, event->position, event->timestamp);
    }
    SeatInterface *seat = waylandServer()->seat();
    seat->setTimestamp(event->timestamp);
    seat->notifyPointerAxis(event->orientation, event->delta, event->deltaV120, event->source, event->inverted);
    return true;
}

} // namespace KWin
