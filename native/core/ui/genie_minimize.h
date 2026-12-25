// The genie effect, as macOS minimizes (setting genieMinimize): a window going down pours into its icon on
// the bar, its sides bending towards the icon while the picture slides down into it, the rows nearest the
// bar first; one the bar restores pours back out of its icon the same way and dissolves into the window.
// Windows' own animation is left alone by default: DWMWA_TRANSITIONS_FORCEDISABLED disables *all* of a
// window's transitions (minimize, maximize and restore), so holding it for the whole time a window is in
// front makes the system's maximize/restore snap instead of animate. Atrium turns it off only for the few
// moments it owns an animation: while the pointer is on the window's minimize button, and during its own
// minimize/restore flights. Everything else (maximize, restore, a tray icon's own restore) stays Windows'.
// A minimized window has nothing to show: the picture is
// kept fresh while it is in front (often while the pointer is near its caption buttons, where a minimize
// comes from), at its monitor's resolution, as Stage Manager keeps its pictures; pictures of windows
// behind stay (a byte-bounded cache) so one brought back to front is held at once, if its picture still
// has its size. The bar's own click takes a fresh one first. With the pointer near the caption buttons the
// effect's layer is on screen, empty and click-through, its swap chain and the picture already on the GPU,
// so the first frame is there as the window goes. Windows Stage Manager flies itself are left to it.
#pragma once

#include "render/genie_mesh.h"
#include "render/genie_renderer.h"
#include "shell/task_rules.h"
#include "ui/surface.h"
#include "ui/window_snapshot.h"

#include <windows.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace atrium {

struct GenieBarCandidate {
    HMONITOR monitor = nullptr;
    bool visible = false, seen = false, hasWindow = false;
    RECT entryRect{}, barRect{};
};

// First visible bar on `windowMonitor` listing the window, else first visible bar listing it; hidden bars use their centre.
inline std::optional<RECT> SelectGenieTarget(std::span<const GenieBarCandidate> bars, HMONITOR windowMonitor)
{
    auto ok = [](const GenieBarCandidate& b) { return b.visible && b.hasWindow; };
    auto it = windowMonitor ? std::ranges::find_if(bars, [&](const GenieBarCandidate& b) { return ok(b) && b.monitor == windowMonitor; }) : bars.end();
    if (it == bars.end())
        it = std::ranges::find_if(bars, ok);
    if (it == bars.end())
        return std::nullopt;
    if (it->seen)
        return it->entryRect;
    const LONG cx = (it->barRect.left + it->barRect.right) / 2, cy = (it->barRect.top + it->barRect.bottom) / 2;
    return RECT{cx - 1, cy - 1, cx + 1, cy + 1};
}

// Rejects shell Chrome, tooltip, and helper window classes that must never be genie-minimized.
inline bool IsProtectedGenieWindowClass(std::wstring_view className)
{
    if (className.empty() || IsSystemHelperWindowClass(className))
        return true;
    constexpr std::array<const wchar_t*, 8> kProtected = {
        L"Shell_TrayWnd", L"Shell_SecondaryTrayWnd", L"Progman", L"WorkerW", L"Windows.UI.Core.CoreWindow", L"tooltips_class32", L"SysShadow", L"#32768",
    };
    return std::ranges::any_of(kProtected, [className](const wchar_t* name) { return className == name; });
}

// Style/taskbar eligibility for Genie minimize: accepts standard captioned windows, frameless
// minimizable/resizable app windows (e.g. Qt/WPS), and owned WS_EX_APPWINDOW windows (e.g. WeCom),
// while rejecting tool windows, child windows, click-through overlays, and popups without taskbar identity.
inline bool IsMinimizableWindowCandidate(LONG_PTR style, LONG_PTR exStyle, bool hasOwner, LONG width, LONG height)
{
    if ((style & WS_CHILD) != 0 || (exStyle & WS_EX_TOOLWINDOW) != 0)
        return false;
    if (!IsTaskbarWindowCandidate(style, exStyle, hasOwner, false, width, height))
        return false;
    const bool hasCaption = (style & WS_CAPTION) == WS_CAPTION;
    const bool hasMinBox = (style & WS_MINIMIZEBOX) != 0;
    const bool isAppWindow = (exStyle & WS_EX_APPWINDOW) != 0;
    const bool isResizableApp = (style & WS_THICKFRAME) != 0 && (exStyle & WS_EX_TOPMOST) == 0;
    return hasCaption || hasMinBox || isAppWindow || isResizableApp;
}

// Triggers the pending minimize fallback immediately when a capture fails or cannot be cached for the active pending request.
inline bool ShouldRunPendingOnSnapshotFailure(HWND completedWindow, HWND pendingWindow, uint64_t completedRequestId, uint64_t pendingRequestId, bool ok)
{
    return !ok && completedWindow != nullptr && completedWindow == pendingWindow && pendingRequestId != 0 && completedRequestId == pendingRequestId;
}

// DWM caption buttons are 46x32 at 100% scaling, close, maximize and minimize from the right edge of
// the visible frame. Only the minimize button earns Atrium a turn at the animation; the maximize button
// (and the rest of the title bar) must always keep Windows' own transition. Deliberately conservative:
// missing a custom-drawn title bar costs a clean genie, never the system animation.
inline RECT GenieMinimizeButtonRect(const RECT& frame, float scale)
{
    if (IsRectEmpty(&frame))
        return {};
    const LONG w = std::max(1L, LONG(46 * scale));
    const LONG h = std::max(1L, LONG(32 * scale));
    return RECT{frame.right - 3 * w, frame.top, frame.right - 2 * w, frame.top + h};
}

inline bool PointerOnGenieMinimizeButton(POINT pt, const RECT& frame, float scale)
{
    const RECT button = GenieMinimizeButtonRect(frame, scale);
    return !IsRectEmpty(&button) && PtInRect(&button, pt) != FALSE;
}

// A flight may pour only when Atrium took the window's transitions off beforehand. Otherwise Windows is
// animating that window and superposition would show two animations at once.
inline bool ShouldPourOverWindowTransitions(bool ownsTransitions, bool alreadyFlying)
{
    return ownsTransitions && !alreadyFlying;
}

// Geometry covers the standard DWM caption; WM_NCHITTEST covers apps that draw their own title bar
// (Chromium, WinUI, Qt). The hit-test answer is sticky for a short while between two probes.
inline bool ShouldHoldMinimizeButtonHover(bool geometryHit, bool hitTestMinButton, ULONGLONG ageMs, ULONGLONG stickyMs)
{
    return geometryHit || (hitTestMinButton && ageMs < stickyMs);
}

// A tray callback's hold is kept while its flight is on screen, then released on its deadline.
inline bool ShouldExpireHostedRestoreHold(bool flying, ULONGLONG nowMs, ULONGLONG untilMs)
{
    return !flying && nowMs >= untilMs;
}

// How long Watch() waits before asking for another picture of the front window.
inline ULONGLONG GeniePictureRefreshAfterMs(bool fits, bool atButtons, ULONGLONG drawnMs, ULONGLONG nearMs, ULONGLONG farMs)
{
    return fits ? (atButtons ? nearMs : farMs) : drawnMs;
}

// PrintWindow can force an application repaint, so an unchanged picture is reused on an
// idle desktop. A focus change never reuses one: the window may have redrawn itself, and
// its first caption click must not arrive before its first picture.
inline bool ShouldReuseIdleGeniePicture(bool changed, bool fits, bool atButtons, bool takenSinceFront, bool desktopIdle)
{
    return !changed && fits && !atButtons && takenSinceFront && desktopIdle;
}

// A window going down before Watch() held it (its first caption click) keeps its cached
// picture; PruneWatchMeta() otherwise drops iconic windows that never poured.
inline bool ShouldKeepPictureAfterUnheldMinimize(bool hadMeta, bool higherIntegrity)
{
    return hadMeta && !higherIntegrity;
}

// A failed first capture (an app not drawn yet, or a WGC fallback that failed) is retried
// at once a few times instead of waiting a whole 300 ms timer turn: the first caption click
// and the first restore from the bar both need that picture. Bounded so a window that can
// never be captured does not spin the worker.
inline constexpr uint64_t kGenieSnapshotRetries = 6;
inline bool ShouldRetryGenieSnapshot(uint64_t failures)
{
    return failures <= kGenieSnapshotRetries;
}

// EVENT_SYSTEM_MINIMIZEEND can also be our own Restore()'s callback raising the window,
// or a window whose flight is still on screen. Only a genuinely external restore needs
// Atrium to pour the cached picture out over an already-visible window.
inline bool ShouldPourOnExternalRestore(bool enabled, bool ownRestore, bool alreadyFlying)
{
    return enabled && !ownRestore && !alreadyFlying;
}

bool IsGenieMinimizableWindow(HWND hwnd);

class GenieMinimize {
public:
    // target: the icon of the window's app on a bar (screen px), else none; skip: a window another
    // animation owns.
    GenieMinimize(HINSTANCE instance, std::function<std::optional<RECT>(HWND)> target, std::function<bool(HWND)> skip);
    ~GenieMinimize();
    GenieMinimize(const GenieMinimize&) = delete;
    GenieMinimize& operator=(const GenieMinimize&) = delete;

    void SetHardwareHost(GenieHost* host);
    void SetEnabled(bool on);
    void SetTiming(double flightMs, double dissolveMs);
    void PrepareHostedRestore(DWORD pid); // a tray callback is about to raise an app's window
    void Minimizing(HWND window); // EVENT_SYSTEM_MINIMIZESTART
    void Restored(HWND window);   // EVENT_SYSTEM_MINIMIZEEND: a restore the shell or an app did itself
    void Foreground(HWND window)
    {
        // An owned form can briefly activate its owner just before MINIMIZESTART.
        // Rechecking the same task here would discard its picture mid-minimize.
        if (enabled_ && window != front_)
            Watch();
    }
    // The bar's click (TaskModel::SetWindowSteps): `minimize` runs once a fresh picture of the window is at
    // hand; `restore` runs when the window has poured back out of its icon. False: not for the genie.
    bool Minimize(HWND window, std::function<void()> minimize);
    bool Restore(HWND window, std::function<void()> restore);
    void SignalSnapshotStop() { snapshots_.SignalStop(); }
    bool WaitSnapshotStop(DWORD timeoutMs) const { return snapshots_.WaitStop(timeoutMs); }

private:
    friend struct GenieMinimizeTestAccess;
    struct PictureMeta {
        WindowSnapshotKey key;
        ULONGLONG taken = 0; // asked for or taken
        RECT frame{};        // where the window was, screen px
        uint64_t pictureId = 0;
        bool poured = false; // went down in front (into its icon or not; else a picture of it minimized is dropped)
        uint64_t failures = 0; // consecutive failed first captures of the front window
        bool higherIntegrity = false;
        bool integrityChecked = false;
    };
    struct CachedPictureHit {
        std::shared_ptr<const WindowPicture> picture;
        RECT frame{};
        uint64_t pictureId = 0;
    };
    struct Flight {
        std::shared_ptr<const WindowPicture> picture;
        std::wstring key;
        RECT from{}, to{}; // screen px
        double startMs = 0; // 0: from its first frame on screen
        HWND window = nullptr;
        std::function<void()> restore; // set: out of the icon, then this
        bool restoreDue = false;
        bool restoreTransitions = false;
        double flightMs = kGenieFlightMs;
        double dissolveMs = kGenieDissolveMs;
    };
    struct HardwareFlight {
        uint64_t id = 0;
        uint64_t pictureId = 0;
        std::shared_ptr<const WindowPicture> picture;
        RECT from{}, to{};
        HWND window = nullptr;
        bool isRestore = false;
        bool restoreTransitions = false;
        bool holdPrimed = false;
        double phaseStartMs = 0.0;
        double flightMs = kGenieFlightMs;
        double dissolveMs = kGenieDissolveMs;
        bool turned = false; // a minimize turned back into a restore (#300): it holds the window as a minimize does
    };

    static LRESULT CALLBACK OverlayProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
    void EnsureOverlayWindow();
    void DestroyOverlayWindow();
    void Watch();                                              // kWatchTimer: the window in front and its picture
    HWND ResolveWatchTarget() const;
    void PruneWatchMeta(HWND root);
    bool CachePicture(WindowSnapshots::Result& result);
    void Release(HWND window, bool restoreTransitions = true);
    void Hold(HWND window, RECT target);                       // a picture and a target are ready: a flight may pour
    bool OwnsWindowTransitions(HWND window) const;
    void UpdateTransitions(HWND window);
    void SetButtonTransitions(HWND window);
    void SyncButtonTransitions();                              // kHoverTimer: only on the minimize button
    void ExpireHostedRestoreHolds();
    void AcquireTransitions(HWND window);
    void ReleaseTransitions(HWND window, bool restoreAttribute);
    std::optional<CachedPictureHit> LookupCachedPicture(HWND window);
    bool HasActiveHardwareMinimize(HWND window) const;
    RECT FlightBounds(const RECT& fallback) const;
    RECT HardwareFlightBounds() const;
    void Arm(const RECT& frame); // the layer on the flights' monitor(s), empty, for a while
    void Prime(HWND window);     // hardware: its flight's layer, swap chain and picture ready on the GPU, for a while
    void Unprime();
    void PlaceOverlay(const RECT& bounds);
    void Shutdown();
    void Launch(Flight f);
    void LaunchHardwareFlight(HWND window, const CachedPictureHit& hit, const RECT& to, std::function<void()> cb, bool isRestore, bool waitForCover);
    PictureMeta& EnsureProcessMeta(HWND window, const WindowSnapshotKey& key);
    std::vector<std::function<void()>> DrainHardwareFlights();
    void PublishHardwareFlights();
    void TickHardwareFlights(double nowMs);
    void ObserveRestoredHardwareWindows(const std::vector<GenieFlightFrame>& before, double nowMs);
    bool ReconcileHardwareFlights(const std::vector<GenieFlightFrame>& before, const std::vector<GenieFlightFrame>& after, double nowMs);
    void OnHardwareFramePresented(uint64_t flightId, uint64_t epoch, bool pourFinished);
    void OnHardwareDeviceLost(uint64_t epoch);
    void CancelHardwareFlights();
    void RunPending();            // the bar's minimize, its picture taken (or not in time)
    void RunRestores();           // flights out of the icon that have landed
    void Paint(Canvas& c);
    bool PaintOne(Canvas& c, Flight& f); // true: done
    void PaintFlight(Canvas& c, const Flight& f, float t, float alpha);

    HINSTANCE instance_ = nullptr;
    Surface surface_; // D2D fallback layer when no hardware GenieHost is attached
    HWND hwOverlay_ = nullptr;
    GenieHost* hardwareHost_ = nullptr;
    uint64_t hardwareEpoch_ = 1;
    WindowSnapshots snapshots_;
    std::function<std::optional<RECT>(HWND)> target_;
    std::function<bool(HWND)> skip_;
    bool enabled_ = false;
    HWINEVENTHOOK hook_ = nullptr, fgHook_ = nullptr, restoreHook_ = nullptr;
    HWND front_ = nullptr, held_ = nullptr; // the window in front; the one with a picture and a target
    HWND buttonHeld_ = nullptr;             // the one window currently under the minimize button (its transitions off)
    bool hitTestMinButton_ = false;         // last WM_NCHITTEST answer (self-drawn caption buttons)
    ULONGLONG hitTestAt_ = 0;
    std::unordered_map<HWND, ULONGLONG> hostedRestoreHolds_; // tray callback in flight: window -> expiry
    std::unordered_set<HWND> transitionsDisabled_; // windows whose DWM transitions Atrium has actually turned off
    HWND selfRestoreWindow_ = nullptr;      // our own Restore(): its MINIMIZEEND must not launch a second flight
    ULONGLONG selfRestoreUntil_ = 0;
    RECT heldTarget_{}; // last taskbar position before an app hides its form to minimize
    ULONGLONG frontSince_ = 0;
    WindowPictureCache pictureCache_;
    std::unordered_map<HWND, PictureMeta> pictureMeta_;
    uint64_t nextPictureGen_ = 0;
    uint64_t nextPictureId_ = 0;
    std::vector<Flight> flights_;
    std::vector<HardwareFlight> hwFlights_;
    GenieFlightStateMachine stateMachine_;
    unsigned flightGen_ = 0;
    HWND pending_ = nullptr; // the bar's minimize, waiting for its picture
    HWND pendingTransitions_ = nullptr;      // its short-lived hold, until MINIMIZESTART or the timeout
    ULONGLONG pendingTransitionsUntil_ = 0;
    uint64_t nextSnapshotRequestId_ = 0;
    uint64_t pendingRequestId_ = 0;
    int pendingRetries_ = 0;
    HWND primed_ = nullptr;  // Prime()d, until primedUntil_ (GetTickCount64)
    uint64_t primedPicture_ = 0;
    RECT primedBounds_{};
    ULONGLONG primedUntil_ = 0;
    std::function<void()> pendingMinimize_;
    std::unordered_map<HWND, int> transitionHolds_;
    double flightMs_ = kGenieFlightMs;
    double dissolveMs_ = kGenieDissolveMs;
    double eventMs_ = 0; // when the last minimize came, for the log
};

} // namespace atrium
