// Bar stacking policy: decides which foreign topmost windows the bar stays behind.
#pragma once

#include <windows.h>

#include <string_view>
#include <vector>

namespace atrium {

// True when a foreign topmost window overlapping the bar is a menu, tooltip,
// shell surface, or click-through overlay that the bar must stay behind.
bool ShouldIgnoreTopmostCover(std::wstring_view cls, LONG_PTR style, LONG_PTR exStyle, bool isForeground, bool ownerIsForeground);

// True when a window's visual bounds overlap the bar's resting overlap zone.
bool WindowOverlapsBar(const RECT& windowBounds, const RECT& barZone);

// Only the auto-hide cover state hides the bar. An Explorer menu that happens to overlap
// it is a z-order question (the menu session suppresses the bar's raises), not a reason to
// slide the dock away: WinUI repositions its popups constantly, so tucking on overlap
// makes the dock disappear near a menu and flicker on every menu location change.
bool ShouldTuckBar(bool visible, bool covered, bool revealed);

// Explorer's parent menu and submenus are separate owned WinUI windows.
// Keep their bounds once on the UI thread, shared by all displays.
class ExplorerFlyouts {
public:
    bool Show(HWND window, HWND foreground);
    bool Hide(HWND window);
    bool Move(HWND window);
    bool SetForeground(HWND foreground);
    bool Overlaps(const RECT& bar) const;
    // True while any popup of the current Explorer menu session is still shown.
    bool Active() const { return !popups_.empty(); }

private:
    struct Popup {
        HWND window;
        RECT bounds;
    };
    bool Tracked(HWND window) const;
    bool InSession(HWND window) const;
    HWND owner_ = nullptr;
    std::vector<Popup> popups_;
};

// The UI thread's one tracker, shared by every bar/display and by the stacking guard.
ExplorerFlyouts& BarFlyouts();

// True when a topmost non-click-through horizontal bar overlaps `barZone` in meeting toolbar dimensions.
bool IsMeetingShareToolbarBounds(LONG_PTR exStyle, const RECT& bounds, const RECT& barZone, float scale);

// True when an executable stem belongs to a meeting/screen-share app with a floating share toolbar.
bool IsMeetingShareExeStem(std::wstring_view exeStem);

} // namespace atrium
