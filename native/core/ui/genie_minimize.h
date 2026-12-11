// The genie effect, as macOS minimizes (setting genieMinimize): a window going down pours into its icon on
// the bar, its sides bending towards the icon while the picture slides down into it, the rows nearest the
// bar first; one the bar restores pours back out of its icon the same way and dissolves into the window.
// Windows' own minimize animation is off for the window in front while this is on
// (DWMWA_TRANSITIONS_FORCEDISABLED), once a picture of it is at hand, and back on as soon as it is down,
// so restoring it some other way is Windows' own. For the hardware mesh a picture is
// kept fresh while it is in front (often while the pointer is near its caption buttons, where a minimize
// comes from), at its monitor's resolution, as Stage Manager keeps its pictures; pictures of windows
// behind stay (a byte-bounded cache) so one brought back to front is held at once, if its picture still
// has its size. The bar's own click takes a fresh one first. With the pointer near the caption buttons the
// effect's layer is on screen, empty and click-through, its swap chain and the picture already on the GPU,
// so the first frame is there as the window goes. Without a picture, or across an integrity boundary,
// Windows composes the Genie from live DWM thumbnails instead. Stage Manager's windows are left to it.
#pragma once

#include "render/genie_mesh.h"
#include "render/genie_renderer.h"
#include "shell/task_rules.h"
#include "ui/genie_thumbnail.h"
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
#include <utility>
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
inline bool IsMinimizableWindowCandidate(LONG_PTR style, LONG_PTR exStyle, bool hasOwner, LONG width, LONG height, bool hasDockTarget = false)
{
    if ((style & WS_CHILD) != 0 || (exStyle & WS_EX_TOOLWINDOW) != 0)
        return false;
    if (!IsTaskbarWindowCandidate(style, exStyle, hasOwner, false, width, height))
        return false;
    const bool hasCaption = (style & WS_CAPTION) == WS_CAPTION;
    const bool hasMinBox = (style & WS_MINIMIZEBOX) != 0;
    const bool isAppWindow = (exStyle & WS_EX_APPWINDOW) != 0;
    const bool isResizableApp = (style & WS_THICKFRAME) != 0 && (exStyle & WS_EX_TOPMOST) == 0;
    // Some applications draw their own minimize button and expose only WS_POPUP.
    const bool customFrame = hasDockTarget && (style & WS_POPUP) && !hasOwner && !(exStyle & (WS_EX_TOPMOST | WS_EX_NOACTIVATE));
    return hasCaption || hasMinBox || isAppWindow || isResizableApp || customFrame;
}

// Watch and urgent captures can complete back to back for the same HWND.
inline bool MatchesPendingGenieSnapshot(HWND completedWindow, HWND pendingWindow, uint64_t completedRequestId, uint64_t pendingRequestId)
{
    return completedWindow && completedWindow == pendingWindow && pendingRequestId != 0 && completedRequestId == pendingRequestId;
}

// Caches higher-integrity isolation state once per process-bound window entry so Watch() skips repeated probes.
template<class ProbeFn> inline bool CheckHigherIntegrityGate(HWND window, bool& integrityChecked, bool& higherIntegrity, ProbeFn&& probeHigherIntegrity)
{
    if (!window)
        return false;
    if (!integrityChecked) {
        higherIntegrity = std::forward<ProbeFn>(probeHigherIntegrity)(window);
        integrityChecked = true;
    }
    return higherIntegrity;
}

bool IsGenieMinimizableWindow(HWND hwnd, bool hasDockTarget = false);

// Ref-counted DWM transition-disable lease so nested holds/flights preserve the prior DWM state.
class GenieTransitionLeases {
public:
    template<class QueryFn, class SetFn> void Acquire(HWND window, QueryFn&& queryDisabled, SetFn&& setDisabled)
    {
        if (!window)
            return;
        Lease& lease = leases_[window];
        if (lease.count++ == 0) {
            BOOL prior = FALSE;
            if (!std::forward<QueryFn>(queryDisabled)(window, prior))
                prior = FALSE;
            lease.priorDisabled = prior;
            std::forward<SetFn>(setDisabled)(window, true);
        }
    }

    template<class IsValidFn, class SetFn> void Release(HWND window, bool restoreAttribute, IsValidFn&& isValid, SetFn&& setDisabled)
    {
        if (!window)
            return;
        const auto it = leases_.find(window);
        if (it == leases_.end())
            return;
        if (--it->second.count > 0)
            return;
        const BOOL priorDisabled = it->second.priorDisabled;
        leases_.erase(it);
        if (restoreAttribute && std::forward<IsValidFn>(isValid)(window))
            std::forward<SetFn>(setDisabled)(window, priorDisabled != FALSE);
    }

    template<class SkipFn, class IsValidFn, class SetFn> void Clear(SkipFn&& skip, IsValidFn&& isValid, SetFn&& setDisabled)
    {
        for (const auto& [window, lease] : leases_)
            if (!skip(window) && isValid(window))
                setDisabled(window, lease.priorDisabled != FALSE);
        leases_.clear();
    }

    bool Contains(HWND window) const { return leases_.contains(window); }
    int Count(HWND window) const
    {
        const auto it = leases_.find(window);
        return it == leases_.end() ? 0 : it->second.count;
    }
    bool Empty() const { return leases_.empty(); }

private:
    struct Lease {
        int count = 0;
        BOOL priorDisabled = FALSE;
    };
    std::unordered_map<HWND, Lease> leases_;
};

// Drains pending restore callbacks and flight transition leases once before clearing flights.
template<class FlightRange, class IsValidFn, class ForgetFn, class ReleaseLeaseFn>
std::vector<std::function<void()>> DrainGenieShutdownRestores(FlightRange& flights, IsValidFn&& isValid, ForgetFn&& forgetImage, ReleaseLeaseFn&& releaseLease)
{
    std::vector<std::function<void()>> restores;
    for (auto& f : flights) {
        forgetImage(f.key);
        if (f.restore) {
            std::function<void()> restore = std::exchange(f.restore, nullptr);
            if (f.window && isValid(f.window))
                restores.push_back(std::move(restore));
        }
        if (f.restoreTransitions) {
            f.restoreTransitions = false;
            releaseLease(f.window);
        }
    }
    flights.clear();
    return restores;
}

// Prepares overlay and timer resources before queuing a hardware flight; on failure, releases the window and runs `cb` once.
template<class EnsureOverlayFn, class StartTimerFn, class ReleaseFn, class LogFn> inline bool
PrepareHardwareFlightLaunch(std::function<void()>& cb, EnsureOverlayFn&& ensureOverlay, StartTimerFn&& startTimer, ReleaseFn&& release, LogFn&& logFailure)
{
    if (!std::forward<EnsureOverlayFn>(ensureOverlay)()) {
        std::forward<LogFn>(logFailure)(L"genie: overlay creation failed; completing flight callback immediately");
        std::forward<ReleaseFn>(release)();
        if (cb)
            std::exchange(cb, nullptr)();
        return false;
    }
    if (!std::forward<StartTimerFn>(startTimer)()) {
        std::forward<LogFn>(logFailure)(L"genie: state timer setup failed; completing flight callback immediately");
        std::forward<ReleaseFn>(release)();
        if (cb)
            std::exchange(cb, nullptr)();
        return false;
    }
    return true;
}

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
    void Minimizing(HWND window); // EVENT_SYSTEM_MINIMIZESTART
    void Foreground() // EVENT_SYSTEM_FOREGROUND: the new front window held at once, not on the next watch
    {
        if (enabled_)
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
        bool higherIntegrity = false;
        bool integrityChecked = false;
    };
    struct CachedPictureHit {
        std::shared_ptr<const WindowPicture> picture;
        RECT frame{};
        uint64_t pictureId = 0;
    };
    struct ThumbnailFlight {
        HWND window;
        std::unique_ptr<GenieThumbnail> thumbnail;
        double startMs, durationMs;
        bool restoring;
        std::function<void()> restore;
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
    void Watch();                                              // kWatchTimer: the window in front, its picture, its animations
    HWND ResolveWatchTarget() const;
    void PruneWatchMeta(HWND root);
    void Release(HWND window, bool restoreTransitions = true); // its own animations back (unless another owner took it)
    void Hold(HWND window);                                    // its own animations off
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
    bool PlayThumbnail(HWND window, const RECT& frame, const RECT& icon, bool restoring, std::function<void()> step);
    void TickThumbnails(double now);
    void FinishThumbnails();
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
    HWINEVENTHOOK hook_ = nullptr, fgHook_ = nullptr;
    HWND front_ = nullptr, held_ = nullptr; // the window in front; the one whose animations are off
    WindowPictureCache pictureCache_;
    std::unordered_map<HWND, PictureMeta> pictureMeta_;
    uint64_t nextPictureGen_ = 0;
    uint64_t nextPictureId_ = 0;
    std::vector<Flight> flights_;
    std::vector<HardwareFlight> hwFlights_;
    std::vector<ThumbnailFlight> thumbnailFlights_;
    GenieFlightStateMachine stateMachine_;
    unsigned flightGen_ = 0;
    HWND pending_ = nullptr; // the bar's minimize, waiting for its picture
    uint64_t nextSnapshotRequestId_ = 0;
    uint64_t pendingRequestId_ = 0;
    HWND primed_ = nullptr;  // Prime()d, until primedUntil_ (GetTickCount64)
    uint64_t primedPicture_ = 0;
    RECT primedBounds_{};
    ULONGLONG primedUntil_ = 0;
    std::function<void()> pendingMinimize_;
    GenieTransitionLeases transitionLeases_;
    double flightMs_ = kGenieFlightMs;
    double dissolveMs_ = kGenieDissolveMs;
    double eventMs_ = 0; // when the last minimize came, for the log
};

} // namespace atrium
