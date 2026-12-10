// Touch and pen pointer input for the Atrium taskbar (WM_POINTER* primary with WM_TOUCH fallback).
#include "bar.h"
#include "clock.h"
#include "ui/surface.h"

#include <windowsx.h>

#include <algorithm>
#include <cmath>
#include <vector>

namespace atrium {

void Bar::HandleTouch(HWND h, TouchPhase phase, uint32_t id, POINT screen, ULONGLONG now)
{
    if (!settings_.touchGestures)
        return;
    POINT client = screen;
    ScreenToClient(h, &client);
    const POINT pt = LayoutPoint(client);
    lastTouchTick_ = now;
    touchActive_ = true;
    suppressTouchMouse_ = true;
    touchPointerId_ = id;

    auto captureForegroundForKey = [&](const std::wstring& key) {
        if (key == kStartKey || key == kNotifyKey || key == kLaunchpadKey || key == kSpotlightKey) {
            previousForeground_ = GetForegroundWindow();
            if (previousForeground_ == input_ || previousForeground_ == visual_)
                previousForeground_ = nullptr;
        }
    };

    switch (phase) {
    case TouchPhase::Down:
        if (!revealed_) {
            revealed_ = true;
            revealedOverGame_ = false;
            leftAt_ = 0;
            summonGraceUntil_ = now + 1200;
            UpdateAutoHide();
        }
        touch_.Down(id, pt, now);
        onInteract();
        pressPt_ = pt;
        pressed_ = HitTest(pt);
        touchPressed_ = pressed_;
        captureForegroundForKey(pressed_);
        if (ClickShowsWindowPicker(pressed_)) {
            KillTimer(h, kTooltipTimer);
            tooltip_->Hide(false);
        } else {
            HideTooltip();
            if (onPreviewClose)
                onPreviewClose();
        }
        pressedLeft_ = true;
        scene_.pressedKey = pressed_;
        scene_.rippleX = float(pt.x);
        scene_.rippleY = float(pt.y);
        scene_.rippleMs = ClockMs();
        Publish();
        break;
    case TouchPhase::Move:
        touch_.Move(id, pt, now);
        if (!touch_.Active())
            return;
        if (dragging_ || std::abs(pt.y - pressPt_.y) < Px(18, scale_))
            HandleMouseMove(h, MK_LBUTTON, pt);
        break;
    case TouchPhase::Up: {
        const TouchGesture gesture = touch_.Up(id, pt, now, std::max(36, Px(56, scale_)), std::max(8, Px(12, scale_)));
        if (dragging_) {
            HandleButtonUp(WM_LBUTTONUP, MK_LBUTTON, pt);
            touchPressed_.clear();
            break;
        }
        if (gesture == TouchGesture::SwipeUp || gesture == TouchGesture::SwipeDown) {
            pressed_.clear();
            touchPressed_.clear();
            pressedLeft_ = false;
            scene_.pressedKey.clear();
            Publish();
            const std::wstring target = gesture == TouchGesture::SwipeUp ? kStartKey : kNotifyKey;
            captureForegroundForKey(target);
            ClickEntry(target);
            break;
        }
        if (gesture == TouchGesture::Tap || !touchPressed_.empty()) {
            pressed_ = touchPressed_;
            HandleButtonUp(WM_LBUTTONUP, MK_LBUTTON, pressPt_);
        } else {
            pressed_.clear();
            pressedLeft_ = false;
            scene_.pressedKey.clear();
            Publish();
        }
        touchPressed_.clear();
        break;
    }
    case TouchPhase::Cancel:
        touch_.Cancel();
        if (dragging_) {
            EndDrag(false);
            SetRegion(false);
        }
        pressed_.clear();
        touchPressed_.clear();
        pressedLeft_ = false;
        scene_.pressedKey.clear();
        ReleaseCapture();
        Publish();
        break;
    }
}

bool Bar::HandleTouchPointer(HWND h, UINT message, WPARAM w, LPARAM l)
{
    if (!settings_.touchGestures)
        return false;

    const uint32_t id = GET_POINTERID_WPARAM(w);
    POINT screen{GET_X_LPARAM(l), GET_Y_LPARAM(l)};
    POINTER_INPUT_TYPE type = PT_POINTER;
    bool touchLike = GetPointerType(id, &type) && (type == PT_TOUCH || type == PT_PEN);
    if (!touchLike) {
        POINTER_INFO info{};
        if (GetPointerInfo(id, &info)) {
            type = info.pointerType;
            screen = info.ptPixelLocation;
            touchLike = type == PT_TOUCH || type == PT_PEN;
        }
    }
    if (!touchLike && type == PT_MOUSE && message == WM_POINTERDOWN && !touch_.Active()) {
        touchActive_ = false;
        suppressTouchMouse_ = false;
        return false;
    }
    if (!touchLike && touch_.Active() && id == touchPointerId_ &&
        (message == WM_POINTERUPDATE || message == WM_POINTERUP || message == WM_POINTERCAPTURECHANGED)) {
        touchLike = true;
    }
    if (!touchLike)
        return false;

    const ULONGLONG now = GetTickCount64();
    lastPointerTick_ = now;
    TouchPhase phase = TouchPhase::Cancel;
    switch (message) {
    case WM_POINTERDOWN: phase = TouchPhase::Down; break;
    case WM_POINTERUPDATE: phase = TouchPhase::Move; break;
    case WM_POINTERUP: phase = TouchPhase::Up; break;
    default: break;
    }
    HandleTouch(h, phase, id, screen, now);
    return true;
}

void Bar::HandleTouchFallback(HWND h, WPARAM w, LPARAM l)
{
    auto* const touch = reinterpret_cast<HTOUCHINPUT>(l);
    const ULONGLONG now = GetTickCount64();
    const UINT count = LOWORD(w);
    if (settings_.touchGestures && now - lastPointerTick_ >= 2000 && count > 0) {
        std::vector<TOUCHINPUT> inputs(count);
        if (GetTouchInputInfo(touch, count, inputs.data(), sizeof(TOUCHINPUT))) {
            for (const TOUCHINPUT& in : inputs) {
                TouchPhase phase = TouchPhase::Cancel;
                if ((in.dwFlags & TOUCHEVENTF_DOWN) != 0)
                    phase = TouchPhase::Down;
                else if ((in.dwFlags & TOUCHEVENTF_UP) != 0)
                    phase = TouchPhase::Up;
                else if ((in.dwFlags & TOUCHEVENTF_MOVE) != 0)
                    phase = TouchPhase::Move;
                else
                    continue;
                const POINT screen{std::lround(in.x / 100.0), std::lround(in.y / 100.0)};
                HandleTouch(h, phase, in.dwID, screen, now);
            }
        }
    }
    CloseTouchInputHandle(touch);
}

} // namespace atrium
