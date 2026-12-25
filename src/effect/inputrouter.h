// SPDX-FileCopyrightText: 2026 kwin-neural-upscaler contributors
// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <input.h>

#include <QMatrix4x4>
#include <QPointer>

namespace KWin
{

class Target;
class NeuralUpscalerEffect;
class Window;

/*
 * Maps pointer input on an enlarged image (fullscreen overlay or windowed
 * mode) back to the native game window.
 *
 * KWin's pointer focus is left alone (it rests on the overlay, or on whatever
 * window lies under the enlarged image); the seat's focused surface is set to
 * the game window with a transformation that folds in the scaling, so the
 * game sees ordinary pointer events at native coordinates. Keyboard focus is
 * never touched: the game stays the active window.
 */
class InputRouter : public InputEventFilter
{
public:
    explicit InputRouter(NeuralUpscalerEffect *effect);
    ~InputRouter() override;

    bool pointerMotion(PointerMotionEvent *event) override;
    bool pointerButton(PointerButtonEvent *event) override;
    bool pointerFrame() override;
    bool pointerAxis(PointerAxisEvent *event) override;

    // Target is going away: give the pointer back to KWin.
    void targetRemoved(Target *target);

private:
    bool route(Target *target, const QPointF &pos, std::chrono::microseconds time);
    void release(const QPointF &pos);
    bool decorationPress(Target *target, PointerButtonEvent *event);
    void decorationMotion(const QPointF &pos);
    void decorationRelease(PointerButtonEvent *event);

    NeuralUpscalerEffect *m_effect;
    QPointer<Target> m_owner;
    QPointer<Window> m_grabWindow; // implicit grab while buttons are held
    // title bar of a dialog inside the image, pressed: a button or a drag
    QPointer<Window> m_decoration;
    bool m_decorationDrag = false;
    QPointF m_dragOffset; // pointer to the dialog's corner, native coordinates
    Qt::MouseButtons m_buttons;
    QPointF m_lastPos;
    QMatrix4x4 m_transformation;
};

} // namespace KWin
