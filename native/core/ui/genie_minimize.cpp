#include "ui/genie_minimize.h"

#include "clock.h"
#include "log.h"
#include "shell/process_integrity.h"
#include "shell/task_window.h"

#include <dwmapi.h>
#include <windowsx.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdlib>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace atrium {

namespace {

constexpr UINT WM_GENIE_PICTURE = WM_APP + 0x5E;
constexpr UINT WM_GENIE_RESTORE = WM_APP + 0x5F;
constexpr UINT_PTR kWatchTimer = 0x4751, kIdleTimer = 0x4752, kFreshTimer = 0x4753, kStateTimer = 0x4754, kHwIdleTimer = 0x4755,
                   kHoverTimer = 0x4756;
constexpr UINT kWatchMs = 300, kStateMs = 16, kFreshMs = 180, kIdleMs = 4000, kHoverMs = 60;
constexpr ULONGLONG kHitTestMs = 120, kHitTestStickyMs = 200, kHostedRestoreHoldMs = 1200;
constexpr ULONGLONG kDrawnMs = 350, kNearMs = 1000, kFarMs = 8000;
constexpr double kHoldMs = 90;
constexpr int kRows = 64, kBoundsPadPx = 8;
constexpr size_t kPictureBudget = 128ULL * 1024 * 1024; // pictures of windows not in front stay, for their caption-button minimize
constexpr wchar_t kOverlayClass[] = L"AtriumGenieOverlay";

GenieMinimize* g_genie = nullptr; // the one effect, for its hook

// Windows itself knows where a window's minimize button is, even for a caption the app draws
// (Chromium, WinUI, Qt). A bounded synchronous probe: a hung or elevated app never stalls the bar.
bool HitTestMinimizeButton(HWND window, POINT pt)
{
    DWORD_PTR hit = 0;
    if (!SendMessageTimeoutW(window, WM_NCHITTEST, 0, MAKELPARAM(pt.x, pt.y), SMTO_ABORTIFHUNG, 40, &hit))
        return false;
    return hit == HTMINBUTTON;
}

void CALLBACK OnMinimizeStart(HWINEVENTHOOK, DWORD, HWND h, LONG object, LONG, DWORD, DWORD)
{
    if (object == OBJID_WINDOW && g_genie)
        g_genie->Minimizing(h);
}

void CALLBACK OnForeground(HWINEVENTHOOK, DWORD, HWND window, LONG object, LONG, DWORD, DWORD)
{
    if (object == OBJID_WINDOW && g_genie)
        g_genie->Foreground(window);
}

void CALLBACK OnMinimizeEnd(HWINEVENTHOOK, DWORD, HWND window, LONG object, LONG, DWORD, DWORD)
{
    if (object == OBJID_WINDOW && g_genie)
        g_genie->Restored(window);
}

void SetTransitionsDisabled(HWND h, bool disabled)
{
    const BOOL off = disabled ? TRUE : FALSE;
    DwmSetWindowAttribute(h, DWMWA_TRANSITIONS_FORCEDISABLED, &off, sizeof(off));
}

bool IsWindowCloaked(HWND h)
{
    BOOL cloaked = FALSE;
    return SUCCEEDED(DwmGetWindowAttribute(h, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) && cloaked != FALSE;
}

RECT Frame(HWND h)
{
    RECT bounds{}, frame{};
    const HWND form = TaskWindowBounds(h, bounds);
    return form && SUCCEEDED(DwmGetWindowAttribute(form, DWMWA_EXTENDED_FRAME_BOUNDS, &frame, sizeof(frame))) ? frame : bounds;
}

RECT MonitorRect(const RECT& r)
{
    MONITORINFO mi{sizeof(mi)};
    GetMonitorInfoW(MonitorFromRect(&r, MONITOR_DEFAULTTONEAREST), &mi);
    return mi.rcMonitor;
}

template<class FlightRange> RECT CollectFlightBounds(const FlightRange& flights, const RECT& fallback)
{
    std::vector<RECT> rects;
    rects.reserve(flights.size() * 2);
    for (const auto& g : flights) {
        rects.push_back(g.from);
        rects.push_back(g.to);
    }
    if (rects.empty()) {
        if (IsRectEmpty(&fallback))
            return {};
        const RECT tight = ComputeTightFlightBounds(std::span<const RECT>(&fallback, 1), MonitorRect(fallback), kBoundsPadPx);
        return IsRectEmpty(&tight) ? MonitorRect(fallback) : tight;
    }
    RECT clampBounds{};
    for (const RECT& r : rects) {
        const RECT m = MonitorRect(r);
        if (IsRectEmpty(&clampBounds))
            clampBounds = m;
        else
            UnionRect(&clampBounds, &clampBounds, &m);
    }
    const RECT tight = ComputeTightFlightBounds(rects, clampBounds, kBoundsPadPx);
    return IsRectEmpty(&tight) ? MonitorRect(rects.front()) : tight;
}

// The large picture at the window's monitor resolution (1:1 for a 4K window), never below the old 1600 px.
int LargePictureMax(HWND h)
{
    MONITORINFO mi{sizeof(mi)};
    if (!GetMonitorInfoW(MonitorFromWindow(h, MONITOR_DEFAULTTONEAREST), &mi))
        return 1600;
    const LONG side = std::max(mi.rcMonitor.right - mi.rcMonitor.left, mi.rcMonitor.bottom - mi.rcMonitor.top);
    return std::clamp(int(side), 1600, 3840);
}

bool SameSize(const RECT& a, const RECT& b)
{
    return std::abs((a.right - a.left) - (b.right - b.left)) <= 2 && std::abs((a.bottom - a.top) - (b.bottom - b.top)) <= 2;
}

// A window covering its whole monitor (fullscreen video, presentations): no layer is laid over it ahead of time.
bool CoversMonitor(const RECT& frame)
{
    const RECT m = MonitorRect(frame);
    return frame.left <= m.left && frame.top <= m.top && frame.right >= m.right && frame.bottom >= m.bottom;
}

// Evaluates live window state, protected system/tooltip classes, and taskbar/frame styles.
bool Minimizable(HWND h) { return IsGenieMinimizableWindow(h); }

void PaintGenieSoftwareFlight(Canvas& c, const RECT& origin, const std::wstring& key, const WindowPicture& pic, const RECT& from, const RECT& to, float t,
                              float alpha, int rows)
{
    const float opacity = (1 - GenieSmoothStep(0.86f, 1.f, t)) * alpha;
    if (opacity <= 0.002f)
        return;
    GenieMeshInput in;
    in.fromRect = from;
    in.toRect = to;
    const detail::GenieRowSlices s = detail::ComputeGenieRows(in, t, rows);
    if (!s.valid)
        return;
    const float pw = float(pic.width), ph = float(pic.height), pad = float(kPicturePad), invS = 1.f / c.scale;
    const float ox = float(s.vertical ? origin.left : origin.top), oy = float(s.vertical ? origin.top : origin.left);
    const float hair = 0.5f * c.scale;
    for (int i = 0; i < rows; ++i) {
        const auto rowIdx = static_cast<size_t>(i);
        const float p0 = s.a[rowIdx], p1 = s.a[rowIdx + 1] + hair;
        if (p1 - p0 < 0.55f * c.scale)
            continue;
        const float lo0 = (s.lo[rowIdx] - ox) * invS, hi0 = (s.hi[rowIdx] - ox) * invS;
        const float lo1 = (s.lo[rowIdx + 1] - ox) * invS, hi1 = (s.hi[rowIdx + 1] - ox) * invS;
        const float y0 = (s.sign * p0 - oy) * invS, y1 = (s.sign * p1 - oy) * invS;
        const float v0 = float(i) / rows, v1 = float(i + 1) / rows;
        const float s0 = s.sign > 0 ? v0 : 1 - v1, s1 = s.sign > 0 ? v1 : 1 - v0;
        std::array<D2D1_POINT_2F, 4> quad{};
        D2D1_RECT_F src{};
        if (s.vertical) {
            quad = s.sign > 0 ? std::array{D2D1::Point2F(lo0, y0), D2D1::Point2F(hi0, y0), D2D1::Point2F(hi1, y1), D2D1::Point2F(lo1, y1)} :
                                std::array{D2D1::Point2F(lo1, y1), D2D1::Point2F(hi1, y1), D2D1::Point2F(hi0, y0), D2D1::Point2F(lo0, y0)};
            src = D2D1::RectF(pad, pad + s0 * ph, pad + pw, pad + s1 * ph);
        } else {
            quad = s.sign > 0 ? std::array{D2D1::Point2F(y0, lo0), D2D1::Point2F(y1, lo1), D2D1::Point2F(y1, hi1), D2D1::Point2F(y0, hi0)} :
                                std::array{D2D1::Point2F(y1, lo1), D2D1::Point2F(y0, lo0), D2D1::Point2F(y0, hi0), D2D1::Point2F(y1, hi1)};
            src = D2D1::RectF(pad + s0 * pw, pad, pad + s1 * pw, pad + ph);
        }
        c.ImageQuad(key, pic.image, src, quad, opacity);
    }
}

} // namespace

bool IsGenieMinimizableWindow(HWND h)
{
    if (!h || !IsWindow(h) || !IsWindowVisible(h) || IsIconic(h) || IsWindowCloaked(h) || IsHungAppWindow(h))
        return false;
    wchar_t cls[128]{};
    const int clsLen = GetClassNameW(h, cls, ARRAYSIZE(cls));
    if (clsLen <= 0 || IsProtectedGenieWindowClass(std::wstring_view(cls, static_cast<size_t>(clsLen))))
        return false;
    RECT rc{};
    if (!TaskWindowBounds(h, rc))
        return false;
    const LONG_PTR style = GetWindowLongPtrW(h, GWL_STYLE);
    const LONG_PTR exStyle = GetWindowLongPtrW(h, GWL_EXSTYLE);
    const bool hasOwner = GetWindow(h, GW_OWNER) != nullptr;
    return IsMinimizableWindowCandidate(style, exStyle, hasOwner, rc.right - rc.left, rc.bottom - rc.top);
}

LRESULT CALLBACK GenieMinimize::OverlayProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
    auto* self = reinterpret_cast<GenieMinimize*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (!self)
        return DefWindowProcW(hwnd, msg, wParam, lParam);
    if (msg == WM_NCHITTEST)
        return HTTRANSPARENT;
    if (msg == WM_GENIE_FRAME_PRESENTED) {
        const auto packed = static_cast<uint64_t>(lParam);
        self->OnHardwareFramePresented(static_cast<uint64_t>(wParam), packed >> 1, (packed & 1ULL) != 0);
        return 0;
    }
    if (msg == WM_GENIE_DEVICE_LOST) {
        self->OnHardwareDeviceLost(static_cast<uint64_t>(wParam));
        return 0;
    }
    if (msg == WM_TIMER && wParam == kStateTimer) {
        self->TickHardwareFlights(ClockMs());
        return 0;
    }
    if (msg == WM_TIMER && wParam == kHwIdleTimer) {
        KillTimer(hwnd, kHwIdleTimer);
        if (self->hwFlights_.empty()) {
            ShowWindow(hwnd, SW_HIDE);
            if (self->hardwareHost_)
                self->hardwareHost_->ClearGenieFlights();
        }
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

GenieMinimize::GenieMinimize(HINSTANCE instance, std::function<std::optional<RECT>(HWND)> target, std::function<bool(HWND)> skip)
    : instance_(instance),
      surface_(instance, L"Atrium Genie", false, 0, false, true),
      snapshots_(surface_.Hwnd(), WM_GENIE_PICTURE),
      target_(std::move(target)),
      skip_(std::move(skip))
{
    pictureCache_.SetMaxBytes(kPictureBudget);
    surface_.SetGlassless(true);
    surface_.SetRegionNone(); // over everything and out of the way until something pours
    surface_.paint = [this](Canvas& c) { Paint(c); };
    surface_.message = [this](UINT m, WPARAM w, LPARAM, LRESULT&) {
        if (m == WM_TIMER && w == kWatchTimer) {
            Watch();
        } else if (m == WM_TIMER && w == kIdleTimer) {
            KillTimer(surface_.Hwnd(), kIdleTimer);
            if (flights_.empty())
                surface_.Hide(false);
        } else if (m == WM_TIMER && w == kFreshTimer) {
            RunPending();
        } else if (m == WM_TIMER && w == kHoverTimer) {
            SyncButtonTransitions();
        } else if (m == WM_GENIE_RESTORE) {
            RunRestores();
        } else if (m == WM_GENIE_PICTURE) {
            for (WindowSnapshots::Result& r : snapshots_.Take()) {
                const bool cached = CachePicture(r);
                if ((cached && r.window == pending_) || ShouldRunPendingOnSnapshotFailure(r.window, pending_, r.requestId, pendingRequestId_, cached))
                    RunPending();
                else if (cached && r.window == front_ && held_ != front_)
                    Watch(); // use the first picture immediately, after rechecking focus and target
                else if (!cached && r.window == front_ && !pending_) {
                    // The first capture of a GPU-composited window can fail (blank PrintWindow,
                    // WGC unavailable). Retry right away a few times so its first minimize and
                    // first restore from the bar still have a picture to pour.
                    if (auto it = pictureMeta_.find(r.window); it != pictureMeta_.end() && ShouldRetryGenieSnapshot(++it->second.failures)) {
                        it->second.taken = 0;
                        Watch();
                    }
                }
            }
        } else {
            return false;
        }
        return true;
    };
}

GenieMinimize::~GenieMinimize()
{
    SetHardwareHost(nullptr);
    SetEnabled(false);
    Shutdown();
    DestroyOverlayWindow();
}

void GenieMinimize::EnsureOverlayWindow()
{
    if (hwOverlay_)
        return;
    static bool registered = false;
    if (!registered) {
        WNDCLASSEXW wc{sizeof(wc)};
        wc.hInstance = instance_;
        wc.lpfnWndProc = &GenieMinimize::OverlayProc;
        wc.lpszClassName = kOverlayClass;
        RegisterClassExW(&wc);
        registered = true;
    }
    hwOverlay_ = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TOPMOST | WS_EX_NOREDIRECTIONBITMAP | WS_EX_TRANSPARENT | WS_EX_LAYERED,
                                 kOverlayClass, L"Atrium Genie Overlay", WS_POPUP, 0, 0, 1, 1, nullptr, nullptr, instance_, nullptr);
    if (hwOverlay_) {
        SetLayeredWindowAttributes(hwOverlay_, 0, 255, LWA_ALPHA);
        SetWindowLongPtrW(hwOverlay_, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(this));
    }
}

void GenieMinimize::DestroyOverlayWindow()
{
    if (!hwOverlay_)
        return;
    SetWindowLongPtrW(hwOverlay_, GWLP_USERDATA, 0);
    DestroyWindow(hwOverlay_);
    hwOverlay_ = nullptr;
}

void GenieMinimize::SetHardwareHost(GenieHost* host)
{
    if (host == hardwareHost_)
        return;
    if (hardwareHost_) {
        ++hardwareEpoch_;
        CancelHardwareFlights();
        hardwareHost_->SetGenieOverlay(nullptr, 0);
    }
    hardwareHost_ = host;
    if (hardwareHost_) {
        surface_.SetRegionNone();
        surface_.Hide(false);
        EnsureOverlayWindow();
        ++hardwareEpoch_;
        hardwareHost_->SetGenieOverlay(hwOverlay_, hardwareEpoch_);
    }
}

GenieMinimize::PictureMeta& GenieMinimize::EnsureProcessMeta(HWND window, const WindowSnapshotKey& key)
{
    PictureMeta& meta = pictureMeta_[window];
    if (meta.key.pid != 0 && key.pid != 0 && meta.key.pid != key.pid) {
        pictureCache_.Erase(window);
        meta = PictureMeta{};
    }
    if (key.pid != 0)
        meta.key = key;
    return meta;
}

std::vector<std::function<void()>> GenieMinimize::DrainHardwareFlights()
{
    if (hwOverlay_) {
        KillTimer(hwOverlay_, kStateTimer);
        KillTimer(hwOverlay_, kHwIdleTimer);
        ShowWindow(hwOverlay_, SW_HIDE);
    }
    std::vector<std::function<void()>> pendingCallbacks = stateMachine_.DrainOnShutdown([](HWND h) { return IsWindow(h) != FALSE; });
    for (HardwareFlight& f : hwFlights_) {
        if ((!f.isRestore || f.turned) && f.window == held_)
            Release(f.window);
        if (f.restoreTransitions) {
            f.restoreTransitions = false;
            ReleaseTransitions(f.window, !(skip_ && skip_(f.window)));
        }
    }
    hwFlights_.clear();
    if (hardwareHost_)
        hardwareHost_->ClearGenieFlights();
    return pendingCallbacks;
}

void GenieMinimize::Shutdown()
{
    if (g_genie == this)
        g_genie = nullptr;
    if (hook_)
        UnhookWinEvent(hook_);
    if (fgHook_)
        UnhookWinEvent(fgHook_);
    if (restoreHook_)
        UnhookWinEvent(restoreHook_);
    hook_ = fgHook_ = restoreHook_ = nullptr;
    selfRestoreWindow_ = nullptr;
    selfRestoreUntil_ = 0;
    primed_ = nullptr;
    primedPicture_ = 0;
    KillTimer(surface_.Hwnd(), kWatchTimer);
    KillTimer(surface_.Hwnd(), kIdleTimer);
    KillTimer(surface_.Hwnd(), kHoverTimer);
    RunPending();
    Release(held_, !held_ || !(skip_ && skip_(held_)));
    SetButtonTransitions(nullptr);
    hostedRestoreHolds_.clear();

    std::vector<std::function<void()>> hwCallbacks = DrainHardwareFlights();
    std::vector<std::function<void()>> pendingRestores;
    for (Flight& f : flights_) {
        surface_.ForgetImage(f.key);
        if (f.restore && f.window && IsWindow(f.window))
            pendingRestores.push_back(std::move(f.restore));
        if (f.restoreTransitions) {
            f.restoreTransitions = false;
            ReleaseTransitions(f.window, !(skip_ && skip_(f.window)));
        }
    }
    flights_.clear();
    // Every window Atrium touched gets its system transitions back on the way out.
    for (const HWND h : transitionsDisabled_)
        if (!(skip_ && skip_(h)) && IsWindow(h))
            SetTransitionsDisabled(h, false);
    transitionsDisabled_.clear();
    transitionHolds_.clear();
    pictureCache_.Clear();
    pictureMeta_.clear();
    front_ = nullptr;
    surface_.SetRegionNone();
    surface_.Hide(false);
    for (const auto& cb : hwCallbacks)
        cb();
    for (const auto& restore : pendingRestores)
        restore();
}

void GenieMinimize::SetEnabled(bool on)
{
    if (on == enabled_)
        return;
    enabled_ = on;
    if (on) {
        g_genie = this;
        hook_ = SetWinEventHook(EVENT_SYSTEM_MINIMIZESTART, EVENT_SYSTEM_MINIMIZESTART, nullptr, OnMinimizeStart, 0, 0,
                                WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS);
        fgHook_ =
            SetWinEventHook(EVENT_SYSTEM_FOREGROUND, EVENT_SYSTEM_FOREGROUND, nullptr, OnForeground, 0, 0, WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS);
        restoreHook_ =
            SetWinEventHook(EVENT_SYSTEM_MINIMIZEEND, EVENT_SYSTEM_MINIMIZEEND, nullptr, OnMinimizeEnd, 0, 0, WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS);
        SetTimer(surface_.Hwnd(), kWatchTimer, kWatchMs, nullptr);
        SetTimer(surface_.Hwnd(), kHoverTimer, kHoverMs, nullptr);
        Watch(); // the window already in front gets its first picture without a whole timer turn
    } else {
        Shutdown();
    }
    Log(L"genie: %s", on ? L"on" : L"off");
}

void GenieMinimize::SetTiming(double flightMs, double dissolveMs)
{
    flightMs_ = std::isfinite(flightMs) ? std::clamp(flightMs, 80.0, 5000.0) : kGenieFlightMs;
    dissolveMs_ = std::isfinite(dissolveMs) ? std::clamp(dissolveMs, 30.0, 2000.0) : kGenieDissolveMs;
    GenieFlightConfig cfg = stateMachine_.Config();
    cfg.flightMs = flightMs_;
    cfg.dissolveMs = dissolveMs_;
    stateMachine_.SetConfig(cfg);
}

bool GenieMinimize::OwnsWindowTransitions(HWND window) const
{
    return window && transitionsDisabled_.contains(window);
}

// The one place that writes the attribute. Wanting a hold is decided from the minimize-button hover
// and from the short-lived flight/pending holds; everything is released as soon as none is left, so a
// maximize or restore at any other time uses Windows' own animation unchanged.
void GenieMinimize::UpdateTransitions(HWND window)
{
    if (!window)
        return;
    const auto it = transitionHolds_.find(window);
    const bool want = buttonHeld_ == window || (it != transitionHolds_.end() && it->second > 0);
    const bool held = transitionsDisabled_.contains(window);
    if (want == held)
        return;
    if (!want && skip_ && skip_(window)) {
        transitionsDisabled_.erase(window); // another animation owns it now: leave its attribute alone
        return;
    }
    if (!IsWindow(window)) {
        transitionsDisabled_.erase(window);
        return;
    }
    SetTransitionsDisabled(window, want);
    if (want)
        transitionsDisabled_.insert(window);
    else
        transitionsDisabled_.erase(window);
}

void GenieMinimize::SetButtonTransitions(HWND window)
{
    if (window == buttonHeld_)
        return;
    const HWND old = std::exchange(buttonHeld_, window);
    UpdateTransitions(old);
    UpdateTransitions(buttonHeld_);
}

void GenieMinimize::SyncButtonTransitions()
{
    const ULONGLONG now = GetTickCount64();
    // The bar's own minimize callback can be swallowed by the app; its hold must not outlive a turn.
    if (pendingTransitions_ && now > pendingTransitionsUntil_) {
        const HWND h = std::exchange(pendingTransitions_, nullptr);
        ReleaseTransitions(h, true);
    }
    ExpireHostedRestoreHolds();
    const HWND root = ResolveWatchTarget();
    POINT pt{};
    GetCursorPos(&pt);
    if (!root) {
        SetButtonTransitions(nullptr);
        return;
    }
    const float s = float(GetDpiForWindow(root)) / 96.f;
    const RECT frame = Frame(root);
    const bool geometryHit = PointerOnGenieMinimizeButton(pt, frame, s);
    const bool inCaptionButtons = PtInRect(&frame, pt) && pt.y < frame.top + LONG(56 * s) && pt.x > frame.right - LONG(200 * s);
    if (!geometryHit && inCaptionButtons && now - hitTestAt_ >= kHitTestMs) {
        hitTestAt_ = now;
        hitTestMinButton_ = HitTestMinimizeButton(root, pt);
    } else if (!inCaptionButtons) {
        hitTestMinButton_ = false;
    }
    SetButtonTransitions(ShouldHoldMinimizeButtonHover(geometryHit, hitTestMinButton_, now - hitTestAt_, kHitTestStickyMs) ? root : nullptr);
}

void GenieMinimize::AcquireTransitions(HWND window)
{
    if (!window || (skip_ && skip_(window)))
        return;
    ++transitionHolds_[window];
    UpdateTransitions(window);
}

void GenieMinimize::ReleaseTransitions(HWND window, bool restoreAttribute)
{
    const auto it = window ? transitionHolds_.find(window) : transitionHolds_.end();
    if (it == transitionHolds_.end() || --it->second > 0)
        return;
    transitionHolds_.erase(it);
    // A window another animation owns is left to it (Stage Manager's own transition state).
    if (restoreAttribute)
        UpdateTransitions(window);
}

void GenieMinimize::Release(HWND window, bool restoreTransitions)
{
    if (window && window == held_) {
        held_ = nullptr;
        ReleaseTransitions(window, restoreTransitions);
    }
}

void GenieMinimize::Hold(HWND window, RECT target)
{
    heldTarget_ = target;
    if (window == held_)
        return;
    Release(held_, !held_ || !(skip_ && skip_(held_)));
    held_ = window && IsWindow(window) ? window : nullptr;
}

bool GenieMinimize::CachePicture(WindowSnapshots::Result& result)
{
    WindowSnapshotKey key{};
    if (!result.large.ok || !pictureMeta_.contains(result.window) || !QueryWindowSnapshotKey(result.window, ++nextPictureGen_, key) ||
        !SnapshotMatchesLiveIdentity(result.key, key))
        return false;
    PictureMeta& meta = EnsureProcessMeta(result.window, key);
    const RECT frame = IsIconic(result.window) ? meta.frame : Frame(result.window);
    if (!SameSize(result.frame, frame) || !pictureCache_.Put(key, frame, std::make_shared<const WindowPicture>(std::move(result.large))))
        return false;
    meta.frame = frame;
    meta.pictureId = ++nextPictureId_;
    meta.failures = 0;
    return true;
}

std::optional<GenieMinimize::CachedPictureHit> GenieMinimize::LookupCachedPicture(HWND window)
{
    WindowSnapshotKey key{};
    if (!QueryWindowSnapshotKey(window, 0, key)) {
        pictureCache_.Erase(window);
        pictureMeta_.erase(window);
        return std::nullopt;
    }
    const WindowPictureCache::Entry* entry = pictureCache_.Find(window, key.pid);
    if (!entry || !entry->picture || !entry->picture->ok || entry->picture->image.Empty()) {
        if (const auto it = pictureMeta_.find(window); it != pictureMeta_.end() && it->second.key.pid != key.pid)
            pictureMeta_.erase(it);
        return std::nullopt;
    }
    const auto metaIt = pictureMeta_.find(window);
    const RECT frame = (metaIt != pictureMeta_.end() && !IsRectEmpty(&metaIt->second.frame)) ? metaIt->second.frame : entry->frame;
    if (!SameSize(entry->frame, frame))
        return std::nullopt;
    const uint64_t pictureId = (metaIt != pictureMeta_.end() && metaIt->second.pictureId != 0) ? metaIt->second.pictureId : ++nextPictureId_;
    return CachedPictureHit{entry->picture, frame, pictureId};
}

bool GenieMinimize::HasActiveHardwareMinimize(HWND window) const
{
    return std::ranges::any_of(hwFlights_, [window](const HardwareFlight& f) { return f.window == window && !f.isRestore; });
}

RECT GenieMinimize::FlightBounds(const RECT& fallback) const { return CollectFlightBounds(flights_, fallback); }

RECT GenieMinimize::HardwareFlightBounds() const { return CollectFlightBounds(hwFlights_, RECT{}); }

void GenieMinimize::Arm(const RECT& frame)
{
    if (hardwareHost_)
        return;
    const RECT bounds = FlightBounds(frame);
    if (!surface_.Visible()) {
        surface_.Show(bounds, false, POINT{bounds.left, bounds.top}, false);
    } else {
        const RECT now = surface_.Rect();
        if (!EqualRect(&now, &bounds))
            surface_.Move(bounds);
    }
    SetTimer(surface_.Hwnd(), kIdleTimer, kIdleMs, nullptr);
}

HWND GenieMinimize::ResolveWatchTarget() const
{
    HWND fg = GetForegroundWindow();
    HWND root = fg ? GetAncestor(fg, GA_ROOT) : nullptr;
    if (root && !Minimizable(root)) {
        // Owned popups/dialogs without WS_EX_APPWINDOW defer to their unowned owner;
        // WS_EX_APPWINDOW windows with a hidden GW_OWNER (e.g. WeCom) stay on GA_ROOT.
        HWND ownerRoot = GetAncestor(fg, GA_ROOTOWNER);
        if (ownerRoot && ownerRoot != root && Minimizable(ownerRoot))
            root = ownerRoot;
    }
    if (!root)
        return nullptr;
    DWORD pid = 0;
    GetWindowThreadProcessId(root, &pid);
    if (pid == GetCurrentProcessId() || !Minimizable(root) || (skip_ && skip_(root)))
        return nullptr;
    return root;
}

void GenieMinimize::PruneWatchMeta(HWND root)
{
    const auto inFlight = [&](HWND h) {
        return std::ranges::any_of(flights_, [h](const Flight& f) { return f.window == h; }) ||
               std::ranges::any_of(hwFlights_, [h](const HardwareFlight& f) { return f.window == h; });
    };
    std::erase_if(pictureMeta_, [&](const auto& kv) {
        const HWND h = kv.first;
        if (h != root && !inFlight(h) && (!IsWindowVisible(h) || (IsIconic(h) && !kv.second.poured && h != pending_))) {
            pictureCache_.Erase(h);
            return true;
        }
        return false;
    });
}

// The window in front: its picture kept fresh, and its own minimize animation off once there is one.
void GenieMinimize::Watch()
{
    if (pending_)
        return;
    HWND root = ResolveWatchTarget();
    const ULONGLONG now = GetTickCount64();
    const bool changed = root != front_;
    if (changed) {
        if (!held_ || !HasActiveHardwareMinimize(held_))
            Release(held_, !(skip_ && skip_(held_)));
        front_ = root;
        frontSince_ = now;
        if (root)
            if (auto it = pictureMeta_.find(root); it != pictureMeta_.end())
                it->second.failures = 0; // a new turn in front gets its own attempts
    }
    PruneWatchMeta(root);
    if (primed_ && (primed_ != root || now > primedUntil_))
        Unprime();
    if (!root) {
        SetButtonTransitions(nullptr);
        return;
    }
    WindowSnapshotKey key{};
    if (!QueryWindowSnapshotKey(root, 0, key))
        return;
    PictureMeta& meta = EnsureProcessMeta(root, key);
    if (!meta.integrityChecked) {
        meta.higherIntegrity = WindowHasHigherIntegrity(root);
        meta.integrityChecked = true;
    }
    if (meta.higherIntegrity) {
        if (held_ == root && !HasActiveHardwareMinimize(root))
            Release(root);
        return;
    }
    meta.frame = Frame(root);
    meta.poured = false;
    // Held (a picture and a target, ready to pour) only with a picture of the window as it is now:
    // a stale one of another size would pour the wrong shape. The system animation is not touched here.
    const WindowPictureCache::Entry* cached = pictureCache_.Find(root, key.pid);
    const bool fits = cached && cached->picture && cached->picture->ok && SameSize(cached->frame, meta.frame);
    if (const auto target = fits && target_ ? target_(root) : std::nullopt)
        Hold(root, *target);
    else if (held_ == root && !HasActiveHardwareMinimize(root))
        Release(root);
    POINT pt{};
    GetCursorPos(&pt);
    const float s = float(GetDpiForWindow(root)) / 96.f;
    const RECT& r = meta.frame;
    SetButtonTransitions(PointerOnGenieMinimizeButton(pt, r, s) ? root : nullptr);
    const bool atButtons = PtInRect(&r, pt) && pt.y < r.top + LONG(56 * s) && pt.x > r.right - LONG(200 * s);
    if (atButtons && held_ == root) {
        Arm(r);
        Prime(root);
    }
    // Ask for the first picture on the very tick a window takes the foreground. Waiting
    // another 300 ms turn loses its first caption click, and leaves no picture for its
    // first restore from the bar. The worker pings the window's thread before printing
    // and rejects blank frames, so an app that has not drawn yet is simply retried.
    const ULONGLONG pictureAgeMs = now - meta.taken;
    if (pictureAgeMs < GeniePictureRefreshAfterMs(fits, atButtons, kDrawnMs, kNearMs, kFarMs))
        return;
    // PrintWindow can force an application repaint. Reuse the existing picture
    // while the desktop is idle, but still refresh after a focus or size change.
    LASTINPUTINFO input{sizeof(input)};
    const bool desktopIdle = GetLastInputInfo(&input) && ULONGLONG(GetTickCount() - input.dwTime) >= pictureAgeMs;
    if (ShouldReuseIdleGeniePicture(changed, fits, atButtons, meta.taken >= frontSince_, desktopIdle))
        return;
    meta.taken = now;
    snapshots_.Request(root, 64, 64, 0, LargePictureMax(root));
}

void GenieMinimize::PlaceOverlay(const RECT& bounds)
{
    HWND zAnchor = hardwareHost_ ? hardwareHost_->OverlayAnchorHwnd() : nullptr;
    if (hwOverlay_)
        SetWindowPos(hwOverlay_, (zAnchor && IsWindowVisible(zAnchor)) ? zAnchor : HWND_TOPMOST, bounds.left, bounds.top, bounds.right - bounds.left,
                     bounds.bottom - bounds.top, SWP_NOACTIVATE | SWP_SHOWWINDOW);
}

void GenieMinimize::Prime(HWND window)
{
    if (!hardwareHost_ || !hwFlights_.empty())
        return;
    const std::optional<CachedPictureHit> hit = LookupCachedPicture(window);
    if (!hit || CoversMonitor(hit->frame))
        return;
    const std::array<HardwareFlight, 1> probe{HardwareFlight{0, hit->pictureId, hit->picture, hit->frame, heldTarget_, window}};
    const RECT bounds = CollectFlightBounds(probe, RECT{});
    primedUntil_ = GetTickCount64() + kIdleMs;
    if (primed_ == window && primedPicture_ == hit->pictureId && EqualRect(&primedBounds_, &bounds))
        return;
    EnsureOverlayWindow();
    if (!hwOverlay_ || IsRectEmpty(&bounds))
        return;
    KillTimer(hwOverlay_, kHwIdleTimer);
    PlaceOverlay(bounds);
    primed_ = window;
    primedPicture_ = hit->pictureId;
    primedBounds_ = bounds;
    GenieSceneSnapshot scene{0, hardwareEpoch_, hwOverlay_, bounds, {}};
    scene.primes.push_back(GenieFlightDraw{0, hit->pictureId, std::shared_ptr<const IconImage>(hit->picture, &hit->picture->image), hit->picture->width,
                                           hit->picture->height, kPicturePad, hit->frame, heldTarget_, GenieFlightPhase::CoverWait});
    hardwareHost_->SubmitGenieFlights(std::move(scene));
}

void GenieMinimize::Unprime()
{
    primed_ = nullptr;
    primedPicture_ = 0;
    if (hwFlights_.empty())
        PublishHardwareFlights();
}

void GenieMinimize::Minimizing(HWND window)
{
    if (!enabled_)
        return;
    if (window != held_) {
        // Windows animates it (not held yet): its picture, taken in front, stays for its restore. Others
        // going down (Stage Manager's, Win+D) are not the user's minimize and are not logged.
        const auto meta = pictureMeta_.find(window);
        const bool hadMeta = meta != pictureMeta_.end();
        const bool higherIntegrity = hadMeta && meta->second.higherIntegrity;
        if (!ShouldKeepPictureAfterUnheldMinimize(hadMeta, higherIntegrity)) {
            if (higherIntegrity) // Windows keeps an elevated app's picture and animation from Atrium (#412)
                Log(L"genie: %p went down without it (the app runs as administrator)", window);
            return;
        }
        // Also keep it when the foreground moved elsewhere before MINIMIZESTART arrived:
        // PruneWatchMeta() drops iconic windows that never poured, which would leave
        // the bar with nothing to pour back out on this window's first restore.
        meta->second.poured = true;
        if (window != front_ || !ShouldPourOverWindowTransitions(OwnsWindowTransitions(window), HasActiveHardwareMinimize(window)))
            return; // Windows is animating this minimize: its own animation is the only one
        // LookupCachedPicture can erase pictureMeta_, so `meta` is not used past here.
        const auto hit = LookupCachedPicture(window);
        const std::optional<RECT> to = target_ ? target_(window) : std::nullopt;
        if (!hit || !to || (skip_ && skip_(window)) || HasActiveHardwareMinimize(window)) {
            Log(L"genie: %p went down not held (picture %d, icon %d, other owner %d)", window, hit.has_value(), to.has_value(), skip_ && skip_(window));
            return;
        }
        // The first caption click can beat Watch() to Hold() even when a good picture is
        // already cached. Pour it instead of losing the effect to Windows' own animation.
        eventMs_ = ClockMs();
        front_ = nullptr;
        Log(L"genie: %p went down not held; pouring its cached picture", window);
        if (hardwareHost_) {
            LaunchHardwareFlight(window, *hit, *to, nullptr, false, false);
            return;
        }
        Launch(Flight{hit->picture, {}, hit->frame, *to, 0, window});
        return;
    }
    if (skip_ && skip_(window)) {
        Release(window, false);
        front_ = nullptr;
        return;
    }
    if (!ShouldPourOverWindowTransitions(OwnsWindowTransitions(window), HasActiveHardwareMinimize(window))) {
        // Windows owns this minimize (no hover, no bar click): leave its animation untouched, but
        // keep the picture: PruneWatchMeta() would otherwise drop it and its first bar restore loses
        // the genie effect entirely.
        if (auto it = pictureMeta_.find(window); it != pictureMeta_.end())
            it->second.poured = true;
        Log(L"genie: %p went down with Windows' own animation (no minimize button/bar click)", window);
        Release(window);
        front_ = nullptr;
        return;
    }
    eventMs_ = ClockMs();
    const std::optional<CachedPictureHit> hit = LookupCachedPicture(window);
    // Foxmail hides its form before the owner's MINIMIZESTART. The task can
    // briefly disappear from the bar while Windows updates the owner's state.
    const RECT to = target_(window).value_or(heldTarget_);
    Release(window);
    front_ = nullptr;
    if (!hit) {
        Log(L"genie: %p went down without a picture", window);
        return;
    }
    pictureMeta_[window].poured = true;
    if (hardwareHost_) {
        LaunchHardwareFlight(window, *hit, to, nullptr, false, false);
        return;
    }
    Launch(Flight{hit->picture, {}, hit->frame, to, 0, window});
}

bool GenieMinimize::Minimize(HWND window, std::function<void()> minimize)
{
    if (!enabled_ || WindowHasHigherIntegrity(window) || pending_ || !Minimizable(window) || (skip_ && skip_(window)) || !target_) {
        Log(L"genie: bar minimize rejected %p (on %d, pending %d, minimizable %d, other owner %d)", window, enabled_, pending_ != nullptr,
            Minimizable(window), skip_ && skip_(window));
        return false;
    }
    const auto target = target_(window);
    if (!target) {
        Log(L"genie: bar minimize %p has no icon to pour into", window);
        return false;
    }
    WindowSnapshotKey key{};
    QueryWindowSnapshotKey(window, 0, key);
    PictureMeta& meta = EnsureProcessMeta(window, key);
    meta.frame = Frame(window);
    meta.taken = GetTickCount64();
    Hold(window, *target);
    // The bar's click owns this minimize: take Windows' animation off only until the
    // MINIMIZESTART event arrives (or the hold's short timeout), then give it straight back.
    AcquireTransitions(window);
    pendingTransitions_ = window;
    pendingTransitionsUntil_ = GetTickCount64() + ULONGLONG(kFreshMs + 1200);
    front_ = window;
    Arm(meta.frame);
    pending_ = window;
    pendingRetries_ = 0;
    pendingRequestId_ = ++nextSnapshotRequestId_;
    pendingMinimize_ = std::move(minimize);
    snapshots_.Request(window, 64, 64, 0, LargePictureMax(window), true, pendingRequestId_);
    SetTimer(surface_.Hwnd(), kFreshTimer, kFreshMs, nullptr);
    return true;
}

void GenieMinimize::RunPending()
{
    KillTimer(surface_.Hwnd(), kFreshTimer);
    const HWND window = std::exchange(pending_, nullptr);
    pendingRequestId_ = 0;
    std::function<void()> minimize = std::exchange(pendingMinimize_, nullptr);
    if (!window || !minimize)
        return;
    const std::optional<CachedPictureHit> hit = LookupCachedPicture(window);
    const std::optional<RECT> to = target_ ? target_(window) : std::nullopt;
    if (!enabled_ || !hit || !to) {
        // The first capture of a composited window often arrives a turn late. Ask once or twice
        // more before letting Windows animate the minimize instead of the genie.
        constexpr int kMaxPendingRetries = 2;
        if (enabled_ && to && pendingRetries_ < kMaxPendingRetries && IsWindow(window)) {
            ++pendingRetries_;
            pending_ = window;
            pendingMinimize_ = std::move(minimize);
            pendingRequestId_ = ++nextSnapshotRequestId_;
            snapshots_.Request(window, 64, 64, 0, LargePictureMax(window), true, pendingRequestId_);
            SetTimer(surface_.Hwnd(), kFreshTimer, kFreshMs, nullptr);
            Log(L"genie: %p bar minimize waits for its picture (%d/%d)", window, pendingRetries_, kMaxPendingRetries);
            return;
        }
        Log(L"genie: %p bar minimize fell back to Windows (on %d, picture %d, icon %d, retries %d)", window, enabled_, hit.has_value(),
            to.has_value(), pendingRetries_);
        Release(window);
        ReleaseTransitions(window, true); // no flight: give Windows' animation back before minimizing
        pendingTransitions_ = nullptr;
        minimize();
        return;
    }
    pendingRetries_ = 0;
    pictureMeta_[window].poured = true;
    if (hardwareHost_) {
        eventMs_ = ClockMs();
        LaunchHardwareFlight(window, *hit, *to, std::move(minimize), false, true);
        return;
    }
    minimize();
}

bool GenieMinimize::Restore(HWND window, std::function<void()> restore)
{
    if (!enabled_ || WindowHasHigherIntegrity(window) || (skip_ && skip_(window)))
        return false;
    const std::optional<CachedPictureHit> hit = LookupCachedPicture(window);
    const std::optional<RECT> to = target_ ? target_(window) : std::nullopt;
    if (!hit || !to) {
        Log(L"genie: bar restore %p fell back to Windows (picture %d, icon %d)", window, hit.has_value(), to.has_value());
        return false;
    }
    eventMs_ = ClockMs();
    // Our callback raises the window, which fires MINIMIZEEND. That event must not
    // start a second flight for the restore we are already animating.
    selfRestoreWindow_ = window;
    selfRestoreUntil_ = GetTickCount64() + ULONGLONG(flightMs_ + dissolveMs_ + 1000);
    if (hardwareHost_) {
        LaunchHardwareFlight(window, *hit, *to, std::move(restore), true, false);
        return true;
    }
    Launch(Flight{hit->picture, {}, hit->frame, *to, 0, window, std::move(restore)});
    return true;
}

// A tray icon's left click restores its app's window with Windows' own animation, while our
// MINIMIZEEND hook pours the cached picture out. Setting the attribute when that event arrives
// is too late: the shell has already started the animation. Do it before the callback leaves
// Atrium, only for the minimized windows of that icon's process the hook would actually pour.
// A short, expiring per-window hold: no session-wide preference is ever written.
void GenieMinimize::PrepareHostedRestore(DWORD pid)
{
    if (!enabled_ || !pid)
        return;
    const ULONGLONG now = GetTickCount64();
    ExpireHostedRestoreHolds();
    struct Look {
        GenieMinimize* self;
        DWORD pid;
        std::vector<HWND> hits;
    } look{this, pid, {}};
    EnumWindows(
        [](HWND hwnd, LPARAM param) -> BOOL {
            auto& l = *reinterpret_cast<Look*>(param);
            DWORD windowPid = 0;
            GetWindowThreadProcessId(hwnd, &windowPid);
            if (windowPid != l.pid || !IsIconic(hwnd) || !IsWindowVisible(hwnd))
                return TRUE;
            GenieMinimize& g = *l.self;
            if (hwnd == g.pending_ || (g.skip_ && g.skip_(hwnd)) || WindowHasHigherIntegrity(hwnd) || !g.LookupCachedPicture(hwnd))
                return TRUE;
            l.hits.push_back(hwnd);
            return TRUE;
        },
        reinterpret_cast<LPARAM>(&look));
    for (HWND hwnd : look.hits) {
        if (auto it = hostedRestoreHolds_.find(hwnd); it != hostedRestoreHolds_.end()) {
            it->second = now + kHostedRestoreHoldMs; // a second click only extends the hold
            continue;
        }
        AcquireTransitions(hwnd);
        hostedRestoreHolds_[hwnd] = now + kHostedRestoreHoldMs;
        Log(L"genie: tray restore pid=%lu holds %p (its own restore animation off)", pid, hwnd);
    }
    if (look.hits.empty())
        Log(L"genie: tray restore pid=%lu: no minimized window with a cached picture", pid);
}

void GenieMinimize::ExpireHostedRestoreHolds()
{
    if (hostedRestoreHolds_.empty())
        return;
    const ULONGLONG now = GetTickCount64();
    for (auto it = hostedRestoreHolds_.begin(); it != hostedRestoreHolds_.end();) {
        const HWND window = it->first;
        const bool flying = std::ranges::any_of(hwFlights_, [window](const HardwareFlight& f) { return f.window == window; }) ||
                            std::ranges::any_of(flights_, [window](const Flight& f) { return f.window == window; });
        if (!ShouldExpireHostedRestoreHold(flying, now, it->second)) {
            ++it;
            continue;
        }
        ReleaseTransitions(window, !(skip_ && skip_(window)));
        it = hostedRestoreHolds_.erase(it);
    }
}

void GenieMinimize::Restored(HWND window)
{
    // EVENT_SYSTEM_MINIMIZEEND: the shell, an app's tray icon or a shortcut restored
    // a window without going through TaskModel::SetWindowSteps. Atrium owns only the
    // flight, not the restore: the window is already visible underneath the overlay.
    if (!window)
        return;
    if (HWND root = GetAncestor(window, GA_ROOT))
        window = root;
    const bool ownRestore = window == selfRestoreWindow_ && GetTickCount64() < selfRestoreUntil_;
    const bool alreadyFlying = std::ranges::any_of(hwFlights_, [window](const HardwareFlight& f) { return f.window == window; }) ||
                              std::ranges::any_of(flights_, [window](const Flight& f) { return f.window == window; });
    if (!ShouldPourOnExternalRestore(enabled_, ownRestore, alreadyFlying))
        return;
    // The shell or an app restored this window itself: its system animation is running. Never
    // lay a second animation over it; only a window Atrium already owns may pour.
    if (!OwnsWindowTransitions(window)) {
        Log(L"genie: %p restored externally with Windows' own animation (no flight)", window);
        return;
    }
    selfRestoreWindow_ = nullptr;
    if (WindowHasHigherIntegrity(window) || (skip_ && skip_(window)) || pending_ == window)
        return;
    const std::optional<CachedPictureHit> hit = LookupCachedPicture(window);
    const std::optional<RECT> to = target_ ? target_(window) : std::nullopt;
    if (!hit || !to)
        return;
    eventMs_ = ClockMs();
    Log(L"genie: %p came back without the bar; pouring its cached picture out", window);
    if (hardwareHost_) {
        LaunchHardwareFlight(window, *hit, *to, nullptr, true, false);
        return;
    }
    Launch(Flight{hit->picture, {}, hit->frame, *to, 0, window});
}

void GenieMinimize::LaunchHardwareFlight(HWND window, const CachedPictureHit& hit, const RECT& to, std::function<void()> cb, bool isRestore, bool waitForCover)
{
    EnsureOverlayWindow();
    if (!hwOverlay_ || !SetTimer(hwOverlay_, kStateTimer, kStateMs, nullptr)) {
        Log(L"genie: %s; completing flight callback immediately", !hwOverlay_ ? L"overlay creation failed" : L"state timer setup failed");
        Release(window);
        if (cb)
            std::exchange(cb, nullptr)();
        return;
    }

    const double nowMs = ClockMs();
    primed_ = nullptr;
    primedPicture_ = 0;
    const bool turns = isRestore && stateMachine_.TurnsBack(window);
    const uint64_t id =
        isRestore ? stateMachine_.BeginRestore(window, nowMs, std::move(cb)) : stateMachine_.BeginMinimize(window, nowMs, std::move(cb), waitForCover);
    // The window's flight under way goes on (turned back, or already pouring out): no second one (#300).
    if (const auto it = std::ranges::find_if(hwFlights_, [id](const HardwareFlight& hf) { return hf.id == id; }); it != hwFlights_.end()) {
        if (turns) {
            it->isRestore = it->turned = true;
            const double startMs = stateMachine_.FlightStartMs(id);
            it->phaseStartMs = startMs > 0.0 ? startMs : nowMs;
        }
        PublishHardwareFlights();
        return;
    }
    hwFlights_.push_back(HardwareFlight{id, hit.pictureId, hit.picture, hit.frame, to, window, isRestore, false, false, nowMs, flightMs_, dissolveMs_});
    PublishHardwareFlights();
}

void GenieMinimize::PublishHardwareFlights()
{
    if (!hardwareHost_)
        return;
    EnsureOverlayWindow();
    if (hwOverlay_)
        KillTimer(hwOverlay_, kHwIdleTimer);

    const RECT bounds = HardwareFlightBounds();
    if (hwFlights_.empty() || IsRectEmpty(&bounds)) {
        hardwareHost_->SubmitGenieFlights(GenieSceneSnapshot{0, hardwareEpoch_, hwOverlay_, {}, {}});
        if (hwOverlay_)
            SetTimer(hwOverlay_, kHwIdleTimer, kIdleMs, nullptr);
        return;
    }
    PlaceOverlay(bounds);

    const std::vector<GenieFlightFrame> frames = stateMachine_.ActiveFrames();
    GenieSceneSnapshot scene{0, hardwareEpoch_, hwOverlay_, bounds, {}};
    scene.flights.reserve(hwFlights_.size());
    for (HardwareFlight& hf : hwFlights_) {
        const auto frameIt = std::ranges::find_if(frames, [&](const GenieFlightFrame& fr) { return fr.id == hf.id; });
        if (frameIt == frames.end() || !hf.picture || !hf.picture->ok || hf.picture->image.Empty())
            continue;
        GenieFlightDraw flightDraw{hf.id,
                                   hf.pictureId,
                                   std::shared_ptr<const IconImage>(hf.picture, &hf.picture->image),
                                   hf.picture->width,
                                   hf.picture->height,
                                   kPicturePad,
                                   hf.from,
                                   hf.to,
                                   frameIt->phase,
                                   hf.isRestore,
                                   hf.phaseStartMs};
        flightDraw.flightMs = hf.flightMs;
        flightDraw.dissolveMs = hf.dissolveMs;
        scene.flights.push_back(std::move(flightDraw));
    }
    hardwareHost_->SubmitGenieFlights(std::move(scene));
}

void GenieMinimize::ObserveRestoredHardwareWindows(const std::vector<GenieFlightFrame>& before, double nowMs)
{
    for (const GenieFlightFrame& fr : before) {
        if (fr.phase != GenieFlightPhase::RestoreHolding || fr.restoreObserved)
            continue;
        auto it = std::ranges::find_if(hwFlights_, [&](const HardwareFlight& hf) { return hf.id == fr.id; });
        if (it == hwFlights_.end())
            continue;
        if (!it->holdPrimed) {
            it->holdPrimed = true;
            continue;
        }
        if (!IsWindow(it->window) || (IsWindowVisible(it->window) && !IsIconic(it->window) && !IsWindowCloaked(it->window)))
            stateMachine_.NotifyRestoreContentObserved(fr.id, nowMs);
    }
}

bool GenieMinimize::ReconcileHardwareFlights(const std::vector<GenieFlightFrame>& before, const std::vector<GenieFlightFrame>& after, double nowMs)
{
    bool needRepublish = false;
    for (auto it = hwFlights_.begin(); it != hwFlights_.end();) {
        const auto prevIt = std::ranges::find_if(before, [&](const GenieFlightFrame& fr) { return fr.id == it->id; });
        const auto nextIt = std::ranges::find_if(after, [&](const GenieFlightFrame& fr) { return fr.id == it->id; });
        if (nextIt == after.end()) {
            if ((!it->isRestore || it->turned) && it->window == held_)
                Release(it->window);
            if (it->restoreTransitions) {
                it->restoreTransitions = false;
                ReleaseTransitions(it->window, !(skip_ && skip_(it->window)));
            }
            it = hwFlights_.erase(it);
            needRepublish = true;
            continue;
        }
        if (prevIt == before.end() || prevIt->phase != nextIt->phase) {
            needRepublish = true;
            it->phaseStartMs = nowMs;
            if (nextIt->phase == GenieFlightPhase::RestoreHolding && it->window && IsWindow(it->window) && !it->restoreTransitions) {
                AcquireTransitions(it->window);
                it->restoreTransitions = true;
            }
        }
        ++it;
    }
    return needRepublish;
}

void GenieMinimize::TickHardwareFlights(double nowMs)
{
    if (!hardwareHost_ || hwFlights_.empty()) {
        if (hwOverlay_)
            KillTimer(hwOverlay_, kStateTimer);
        return;
    }
    const std::vector<GenieFlightFrame> before = stateMachine_.ActiveFrames();
    ObserveRestoredHardwareWindows(before, nowMs);
    const std::vector<std::function<void()>> due = stateMachine_.Tick(nowMs);
    const std::vector<GenieFlightFrame> after = stateMachine_.ActiveFrames();
    const bool needRepublish = ReconcileHardwareFlights(before, after, nowMs);
    if (hwFlights_.empty() && hwOverlay_)
        KillTimer(hwOverlay_, kStateTimer);
    if (needRepublish)
        PublishHardwareFlights();
    for (const auto& cb : due)
        cb();
    if (hwFlights_.empty() && hwOverlay_)
        KillTimer(hwOverlay_, kStateTimer);
}

void GenieMinimize::OnHardwareFramePresented(uint64_t flightId, uint64_t epoch, bool pourFinished)
{
    if (!hardwareHost_ || epoch != hardwareEpoch_)
        return;
    double nowMs = ClockMs();
    if (auto it = std::ranges::find_if(hwFlights_, [flightId](const HardwareFlight& hf) { return hf.id == flightId; }); it != hwFlights_.end()) {
        stateMachine_.NotifyCoverPresented(flightId, nowMs);
        if (pourFinished)
            nowMs = std::max(nowMs, it->phaseStartMs + it->flightMs);
    }
    TickHardwareFlights(nowMs);
}

void GenieMinimize::OnHardwareDeviceLost(uint64_t epoch)
{
    if (epoch != hardwareEpoch_)
        return;
    Log(L"genie: hardware device lost; completing pending callbacks safely");
    CancelHardwareFlights();
}

void GenieMinimize::CancelHardwareFlights()
{
    for (const auto& cb : DrainHardwareFlights())
        cb();
}

// Software fallback (no hardware host): the flights painted on GenieMinimize's own surface.
void GenieMinimize::Launch(Flight f)
{
    f.key = L"genie|" + std::to_wstring(++flightGen_);
    f.flightMs = flightMs_;
    f.dissolveMs = dissolveMs_;
    flights_.push_back(std::move(f));
    Arm(flights_.back().from);
    const RECT origin = surface_.Rect();
    const float s = surface_.Scale();
    const float maxW = float(origin.right - origin.left) / s, maxH = float(origin.bottom - origin.top) / s;
    D2D1_RECT_F area = D2D1::RectF(1e9f, 1e9f, -1e9f, -1e9f);
    for (const Flight& g : flights_)
        for (const RECT& r : {g.from, g.to})
            area = D2D1::RectF(std::min(area.left, float(r.left - origin.left) / s), std::min(area.top, float(r.top - origin.top) / s),
                               std::max(area.right, float(r.right - origin.left) / s), std::max(area.bottom, float(r.bottom - origin.top) / s));
    area =
        D2D1::RectF(std::clamp(area.left, 0.f, maxW), std::clamp(area.top, 0.f, maxH), std::clamp(area.right, 0.f, maxW), std::clamp(area.bottom, 0.f, maxH));
    if (area.right > area.left && area.bottom > area.top)
        surface_.SetRegion(area);
    else
        surface_.SetRegionNone();
    surface_.Invalidate();
}

// Out of the icon and landed: the window comes back under its picture, without an animation of its own.
void GenieMinimize::RunRestores()
{
    std::vector<std::function<void()>> due;
    for (Flight& f : flights_)
        if (f.restoreDue && f.restore) {
            std::function<void()> restore = std::exchange(f.restore, nullptr);
            if (f.window && IsWindow(f.window)) {
                if (!f.restoreTransitions) {
                    AcquireTransitions(f.window);
                    f.restoreTransitions = true;
                }
                due.push_back(std::move(restore));
            }
        }
    for (const auto& restore : due)
        restore();
}

void GenieMinimize::Paint(Canvas& c)
{
    for (auto it = flights_.begin(); it != flights_.end();) {
        if (PaintOne(c, *it)) {
            if (it->restoreTransitions) {
                it->restoreTransitions = false;
                ReleaseTransitions(it->window, !(skip_ && skip_(it->window)));
            }
            surface_.ForgetImage(it->key);
            it = flights_.erase(it);
        } else {
            ++it;
        }
    }
    if (!flights_.empty()) {
        c.Continue();
    } else {
        surface_.SetRegionNone();
        SetTimer(surface_.Hwnd(), kIdleTimer, kIdleMs, nullptr);
    }
}

bool GenieMinimize::PaintOne(Canvas& c, Flight& f)
{
    if (f.startMs <= 0) {
        f.startMs = c.now;
        Log(L"genie: %s, first frame %.0f ms after it began", f.restore ? L"restore" : L"minimize", c.now - eventMs_);
    }
    const double ms = c.now - f.startMs;
    const double flightMs = std::max(1.0, f.flightMs);
    const double dissolveMs = std::max(1.0, f.dissolveMs);
    const float t = float(std::clamp(ms / flightMs, 0.0, 1.0));
    if (!f.restore && !f.restoreDue) {
        PaintFlight(c, f, t, 1);
        return t >= 1;
    }
    if (t >= 1 && !f.restoreDue) {
        f.restoreDue = true;
        PostMessageW(surface_.Hwnd(), WM_GENIE_RESTORE, 0, 0);
    }
    const float fade = 1 - GenieSmoothStep(float(flightMs + kHoldMs), float(flightMs + kHoldMs + dissolveMs), float(ms));
    PaintFlight(c, f, 1 - t, fade);
    return ms >= flightMs + kHoldMs + dissolveMs && !f.restore;
}

void GenieMinimize::PaintFlight(Canvas& c, const Flight& f, float t, float alpha)
{
    PaintGenieSoftwareFlight(c, surface_.Rect(), f.key, *f.picture, f.from, f.to, t, alpha, kRows);
}

} // namespace atrium
