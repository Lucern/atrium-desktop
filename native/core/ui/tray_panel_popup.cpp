// TrayPanel external menu-follow, hover-popup session retention, and topmost Z-order coordination.
#include "ui/tray_panel.h"

#include "log.h"
#include "shell/keyboard_hook.h"
#include "shell/process_integrity.h"
#include "shell/shell_taskbar.h"
#include "shell/tray_click.h"

#include <dwmapi.h>
#include <shlwapi.h>
#include <windowsx.h>

#include <algorithm>
#include <cmath>
#include <utility>

namespace atrium {

namespace {

enum class ProcessMatch { Match, Mismatch, AccessDenied };

ProcessMatch MatchProcessExe(DWORD pid, const std::wstring& exe)
{
    if (!pid || exe.empty())
        return ProcessMatch::Mismatch;
    if (HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid)) {
        wchar_t buf[32768];
        DWORD size = DWORD(std::size(buf));
        const bool same = QueryFullProcessImageNameW(process, 0, buf, &size) && CompareStringOrdinal(buf, int(size), exe.c_str(), -1, TRUE) == CSTR_EQUAL;
        CloseHandle(process);
        return same ? ProcessMatch::Match : ProcessMatch::Mismatch;
    }
    return GetLastError() == ERROR_ACCESS_DENIED ? ProcessMatch::AccessDenied : ProcessMatch::Mismatch;
}

bool IsShellTrayClass(const wchar_t* cls)
{
    return wcscmp(cls, L"Shell_TrayWnd") == 0 || wcscmp(cls, L"Shell_SecondaryTrayWnd") == 0 || wcscmp(cls, L"TopLevelWindowForOverflowXamlIsland") == 0;
}

bool IsCustomMenuStyle(HWND hwnd, const wchar_t* cls)
{
    const LONG_PTR style = GetWindowLongPtrW(hwnd, GWL_STYLE), ex = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
    return (style & WS_POPUP) && (style & WS_CAPTION) != WS_CAPTION && (ex & (WS_EX_TOOLWINDOW | WS_EX_TOPMOST)) && !(ex & WS_EX_APPWINDOW) &&
           _wcsicmp(cls, L"tooltips_class32") != 0;
}

constexpr UINT kMenuFollowMs = 30000; // a moved menu is followed until it closes, at most this long
constexpr int kMaxMenuMoves = 8;      // and moved back at most this often (an app that fights forever wins)
constexpr UINT kMenuSettleMs = 120;   // Chromium finishes sizing its popup after SHOW
constexpr int kMaxMenuSettles = 5;    // look again for at most 600 ms, then leave the app alone

struct MenuFollow {
    HWINEVENTHOOK hook = nullptr;
    POINT at{};
    std::optional<RECT> icon; // the bar icon that was clicked, in screen px
    POINT target{};           // where the visible edge of an icon-anchored menu belongs
    int placedW = 0, placedH = 0; // the menu's visible size when it was last placed
    bool placed = false;
    std::wstring exe;
    UINT_PTR timer = 0, settleTimer = 0;
    int settles = 0;
    DWORD pid = 0, clickInput = 0;
    ULONGLONG until = 0;
    HWND menu = nullptr;
    int moves = 0;
} g_follow;

void StopFollow()
{
    if (g_follow.hook)
        UnhookWinEvent(g_follow.hook);
    if (g_follow.timer)
        KillTimer(nullptr, g_follow.timer);
    if (g_follow.settleTimer)
        KillTimer(nullptr, g_follow.settleTimer);
    g_follow.hook = nullptr, g_follow.menu = nullptr, g_follow.timer = 0, g_follow.settleTimer = 0, g_follow.pid = 0;
    g_follow.icon.reset(), g_follow.target = {}, g_follow.placed = false, g_follow.placedW = g_follow.placedH = 0;
    g_follow.moves = g_follow.settles = 0;
}

void CALLBACK FollowSettled(HWND, UINT, UINT_PTR, DWORD);

void CALLBACK FollowExpired(HWND, UINT, UINT_PTR timer, DWORD)
{
    if (timer == g_follow.timer && GetTickCount64() >= g_follow.until)
        StopFollow();
}

bool FollowStillValid()
{
    if (GetTickCount64() > g_follow.until)
        return StopFollow(), false;
    // Once a menu has been identified, it is followed until it closes: pointing at it or using its
    // keys is expected, and some apps (Qt's WPS sync assistant, #142) move it back on hover.
    if (g_follow.menu)
        return IsWindow(g_follow.menu) && IsWindowVisible(g_follow.menu) ? true : (StopFollow(), false);
    constexpr int kKeys[] = {VK_LBUTTON, VK_RBUTTON, VK_MBUTTON, VK_RETURN, VK_ESCAPE, VK_SPACE};
    const bool keyDown = std::ranges::any_of(kKeys, [](int vk) { return (GetAsyncKeyState(vk) & 0x8000) != 0; });
    LASTINPUTINFO input{sizeof(input)};
    POINT cursor{};
    const SIZE dblClick{GetSystemMetrics(SM_CXDOUBLECLK), GetSystemMetrics(SM_CYDOUBLECLK)};
    if (!GetLastInputInfo(&input) || !GetCursorPos(&cursor) ||
        TrayFollowCancelled(input.dwTime, g_follow.clickInput, TrayModel::LastSyntheticInput(), TrayModel::SyntheticPointerInFlight(), g_follow.at, cursor,
                            dblClick, keyDown)) {
        StopFollow();
        return false;
    }
    return true;
}

bool FollowProcessAllowed(DWORD pid, std::wstring& path)
{
    if (g_follow.exe.empty() || !pid)
        return false;
    DWORD selfSession = 0;
    DWORD targetSession = 0;
    if (!ProcessIdToSessionId(GetCurrentProcessId(), &selfSession) || !ProcessIdToSessionId(pid, &targetSession) || selfSession != targetSession)
        return false;
    DWORD targetRid = 0;
    if (HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid)) {
        wchar_t buf[32768];
        DWORD size = DWORD(std::size(buf));
        if (QueryFullProcessImageNameW(process, 0, buf, &size))
            path.assign(buf, size);
        targetRid = ProcessIntegrityRid(process);
        CloseHandle(process);
    }
    // Target at higher or unknown integrity cannot be moved across UIPI.
    const IntegrityRelation relation = CompareIntegrity(targetRid, SelfIntegrityRid());
    if (relation == IntegrityRelation::Higher || relation == IntegrityRelation::Unknown)
        return false;
    if (path.empty() || CompareStringOrdinal(path.c_str(), -1, g_follow.exe.c_str(), -1, TRUE) != CSTR_EQUAL)
        return false;
    return g_follow.menu || g_follow.pid == 0 || pid == g_follow.pid;
}

void PlaceFollowedMenu(HWND hwnd, DWORD pid, const wchar_t* name, const wchar_t* cls, bool nativeMenu)
{
    RECT r{};
    if (GetAncestor(hwnd, GA_ROOT) != hwnd || !IsWindowVisible(hwnd) || !GetWindowRect(hwnd, &r))
        return;
    RECT frame{};
    if (FAILED(DwmGetWindowAttribute(hwnd, DWMWA_EXTENDED_FRAME_BOUNDS, &frame, sizeof(frame))) || frame.right <= frame.left || frame.bottom <= frame.top)
        frame = r;
    MONITORINFO mi{sizeof(mi)};
    const POINT monitorAnchor = g_follow.icon ? POINT{(g_follow.icon->left + g_follow.icon->right) / 2, (g_follow.icon->top + g_follow.icon->bottom) / 2}
                                             : g_follow.at;
    GetMonitorInfoW(MonitorFromPoint(monitorAnchor, MONITOR_DEFAULTTONEAREST), &mi);
    // A shadowed popup's window rectangle includes transparent padding; the visible
    // DWM frame is what must line up with the icon. The panel/menu-bar path (no icon
    // anchor) keeps its historic window-rectangle behaviour.
    const RECT bounds = g_follow.icon ? frame : r;
    const int w = bounds.right - bounds.left, h = bounds.bottom - bounds.top;
    if (w < 40 || h < 20 || w > (mi.rcWork.right - mi.rcWork.left) * 3 / 5 || h > (mi.rcWork.bottom - mi.rcWork.top) * 19 / 20)
        return;
    // Some apps finish sizing or positioning after SHOW. Keep the same popup
    // for the original discovery period even when its first rectangle fits.
    g_follow.menu = hwnd;
    g_follow.pid = pid;
    // Chromium/Electron size their popup after SHOW. A placement made from that first
    // small rectangle would leave the finished menu offset from its icon, so place it
    // again when the rectangle changes (only for a menu anchored to one of our icons).
    const bool resized = g_follow.icon && g_follow.placed && tray::ShouldReplaceMenuPlacement(w, h, g_follow.placedW, g_follow.placedH);
    // An icon-anchored menu is placed over its icon once even when the app already put
    // it near the pointer: "near the pointer" is not the same as centred on the icon.
    const bool firstIconPlacement = g_follow.icon && !g_follow.placed;
    if (!firstIconPlacement && !resized && !tray::ShouldMoveFollowedMenu(r, g_follow.at, mi.rcMonitor, mi.rcWork, nativeMenu))
        return;
    const POINT visible = g_follow.icon ? tray::PlaceMenuAtIcon(*g_follow.icon, w, h, mi.rcWork) : POINT{};
    const POINT p = g_follow.icon ? tray::PlaceVisibleMenuAtIcon(r, frame, *g_follow.icon, mi.rcWork) : tray::PlaceMenu(g_follow.at, w, h, mi.rcWork);
    if (!SetWindowPos(hwnd, nullptr, p.x, p.y, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_ASYNCWINDOWPOS)) {
        Log(L"tray: %s's menu (%s) at %ld,%ld could not be moved (%lu)", name, cls, r.left, r.top, GetLastError());
        StopFollow();
        return;
    }
    if (g_follow.icon)
        Log(L"tray: %s's menu (%s) moved from %ld,%ld to %ld,%ld (visible %ld,%ld %dx%d, icon %ld,%ld-%ld,%ld)", name, cls, r.left, r.top, p.x, p.y,
            visible.x, visible.y, w, h, g_follow.icon->left, g_follow.icon->top, g_follow.icon->right, g_follow.icon->bottom);
    else
        Log(L"tray: %s's menu (%s) moved from %ld,%ld to %ld,%ld", name, cls, r.left, r.top, p.x, p.y);
    g_follow.placed = true, g_follow.placedW = w, g_follow.placedH = h;
    if (g_follow.icon) {
        g_follow.target = visible;
        // SHOW/LOCATIONCHANGE may never report Chromium's final size. Recheck the
        // visible frame a few times and put it back over the icon if it grew or moved.
        if (!g_follow.settleTimer)
            g_follow.settleTimer = SetTimer(nullptr, 0, kMenuSettleMs, FollowSettled);
    }
    if (++g_follow.moves >= kMaxMenuMoves) {
        StopFollow();
        return;
    }
    if (g_follow.moves > 1)
        return;
    g_follow.until = GetTickCount64() + kMenuFollowMs;
    if (g_follow.timer)
        KillTimer(nullptr, g_follow.timer);
    g_follow.timer = SetTimer(nullptr, 0, kMenuFollowMs, FollowExpired);
    if (!g_follow.timer)
        StopFollow();
}

// A final-size popup that we placed from its first, smaller rectangle (or that the
// app moved back itself) is offset from the icon even though no win-event arrives.
void RealignFollowedMenu()
{
    if (!g_follow.icon || !g_follow.placed || !g_follow.menu || !IsWindowVisible(g_follow.menu))
        return;
    RECT r{}, frame{};
    if (!GetWindowRect(g_follow.menu, &r))
        return;
    if (FAILED(DwmGetWindowAttribute(g_follow.menu, DWMWA_EXTENDED_FRAME_BOUNDS, &frame, sizeof(frame))) || frame.right <= frame.left || frame.bottom <= frame.top)
        frame = r;
    if (std::abs(frame.left - g_follow.target.x) <= 2 && std::abs(frame.top - g_follow.target.y) <= 2)
        return;
    MONITORINFO mi{sizeof(mi)};
    const POINT anchor{(g_follow.icon->left + g_follow.icon->right) / 2, (g_follow.icon->top + g_follow.icon->bottom) / 2};
    GetMonitorInfoW(MonitorFromPoint(anchor, MONITOR_DEFAULTTONEAREST), &mi);
    const int w = frame.right - frame.left, h = frame.bottom - frame.top;
    if (w < 40 || h < 20 || w > (mi.rcWork.right - mi.rcWork.left) * 3 / 5 || h > (mi.rcWork.bottom - mi.rcWork.top) * 19 / 20)
        return;
    const POINT visible = tray::PlaceMenuAtIcon(*g_follow.icon, w, h, mi.rcWork);
    const POINT p = tray::PlaceVisibleMenuAtIcon(r, frame, *g_follow.icon, mi.rcWork);
    if (!SetWindowPos(g_follow.menu, nullptr, p.x, p.y, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_ASYNCWINDOWPOS))
        return StopFollow();
    Log(L"tray: icon menu settled from visible %ld,%ld to %ld,%ld (%dx%d)", frame.left, frame.top, visible.x, visible.y, w, h);
    g_follow.target = visible, g_follow.placedW = w, g_follow.placedH = h;
    if (++g_follow.moves >= kMaxMenuMoves)
        StopFollow();
}

void CALLBACK FollowSettled(HWND, UINT, UINT_PTR timer, DWORD)
{
    if (timer != g_follow.settleTimer || !FollowStillValid())
        return;
    if (++g_follow.settles >= kMaxMenuSettles) {
        KillTimer(nullptr, timer);
        g_follow.settleTimer = 0;
        return;
    }
    RealignFollowedMenu();
}

void CALLBACK MenuShown(HWINEVENTHOOK, DWORD event, HWND hwnd, LONG idObject, LONG idChild, DWORD, DWORD)
{
    if (event == EVENT_OBJECT_HIDE && hwnd && hwnd == g_follow.menu && idObject == OBJID_WINDOW) {
        StopFollow();
        return;
    }
    if ((event != EVENT_OBJECT_SHOW && event != EVENT_OBJECT_LOCATIONCHANGE) || !FollowStillValid())
        return;
    if (!hwnd || idObject != OBJID_WINDOW || idChild != CHILDID_SELF || (!g_follow.menu && event != EVENT_OBJECT_SHOW))
        return;
    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    std::wstring path;
    if (!pid || (g_follow.menu && (hwnd != g_follow.menu || pid != g_follow.pid)) || !FollowProcessAllowed(pid, path))
        return;
    wchar_t cls[64]{};
    if (!GetClassNameW(hwnd, cls, 64))
        return;
    const bool nativeMenu = wcscmp(cls, L"#32768") == 0;
    // Explorer also owns the taskbar, overflow and shell flyouts. Only follow
    // a native popup menu from the tray process (e.g. Safely Remove Hardware).
    if (!nativeMenu && (tray::IsShellExplorerExe(g_follow.exe) || !IsCustomMenuStyle(hwnd, cls)))
        return;
    PlaceFollowedMenu(hwnd, pid, PathFindFileNameW(path.c_str()), cls, nativeMenu);
}

void FollowMenu(POINT at, const std::wstring& exe, DWORD preferredPid, std::optional<RECT> icon)
{
    StopFollow();
    if (exe.empty())
        return;
    // Hosted icons can have a synthetic shell session. Bind to Explorer's live taskbar.
    if (tray::IsShellExplorerExe(exe) && !GetWindowThreadProcessId(ShellTaskbar(), &preferredPid))
        return;
    LASTINPUTINFO input{sizeof(input)};
    if (!GetLastInputInfo(&input))
        return;
    g_follow.clickInput = input.dwTime, g_follow.at = at, g_follow.exe = exe, g_follow.pid = preferredPid;
    g_follow.icon = icon, g_follow.until = GetTickCount64() + 3000;
    g_follow.hook = SetWinEventHook(EVENT_OBJECT_SHOW, EVENT_OBJECT_LOCATIONCHANGE, nullptr, MenuShown, 0, 0, WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS);
    if (g_follow.hook)
        g_follow.timer = SetTimer(nullptr, 0, 3000, FollowExpired);
    if (!g_follow.timer)
        StopFollow();
}

bool IsMenuPopupWindow(HWND root, DWORD menuPid, const std::wstring& menuExe)
{
    if (!root || !IsWindowVisible(root))
        return false;
    if (g_follow.menu && root == g_follow.menu)
        return true;
    wchar_t cls[64]{};
    if (!GetClassNameW(root, cls, 64) || IsShellTrayClass(cls))
        return false;
    if (wcscmp(cls, L"#32768") == 0)
        return true;
    DWORD pid = 0;
    const DWORD tid = GetWindowThreadProcessId(root, &pid);
    if (!pid || pid == GetCurrentProcessId())
        return false;
    const ProcessMatch match = (menuPid && pid == menuPid) ? ProcessMatch::Match : MatchProcessExe(pid, menuExe);
    if (match == ProcessMatch::AccessDenied)
        return IsCustomMenuStyle(root, cls) && (root == GetForegroundWindow() || (GetWindowLongPtrW(root, GWL_EXSTYLE) & WS_EX_TOPMOST) != 0);
    if (match != ProcessMatch::Match)
        return false;
    GUITHREADINFO gui{sizeof(gui)};
    return (GetGUIThreadInfo(tid, &gui) && (gui.flags & GUI_INMENUMODE)) || IsCustomMenuStyle(root, cls);
}

bool IsHoverPopupWindow(HWND hwnd, DWORD hoverPid, const std::wstring& hoverExe)
{
    HWND root = hwnd ? GetAncestor(hwnd, GA_ROOT) : nullptr;
    if (!root || !IsWindowVisible(root))
        return false;
    DWORD pid = 0;
    GetWindowThreadProcessId(root, &pid);
    if (!pid || pid == GetCurrentProcessId())
        return false;
    if ((!hoverPid || pid != hoverPid) && MatchProcessExe(pid, hoverExe) != ProcessMatch::Match)
        return false;
    wchar_t cls[64]{};
    if (!GetClassNameW(root, cls, 64) || _wcsicmp(cls, L"tooltips_class32") == 0 || IsShellTrayClass(cls))
        return false;
    RECT r{};
    if (!GetWindowRect(root, &r))
        return false;
    MONITORINFO mi{sizeof(mi)};
    GetMonitorInfoW(MonitorFromWindow(root, MONITOR_DEFAULTTONEAREST), &mi);
    const LONG_PTR style = GetWindowLongPtrW(root, GWL_STYLE), ex = GetWindowLongPtrW(root, GWL_EXSTYLE);
    return tray::IsHoverPopupStyle(style, ex, wcscmp(cls, L"#32768") == 0, r, mi.rcWork);
}

HWND FindVisibleHoverPopup(DWORD hoverPid, const std::wstring& hoverExe)
{
    HWND fg = GetForegroundWindow();
    if (IsHoverPopupWindow(fg, hoverPid, hoverExe))
        return GetAncestor(fg, GA_ROOT);
    struct Ctx {
        DWORD pid;
        const std::wstring& exe;
        HWND found = nullptr;
    } ctx{hoverPid, hoverExe};
    EnumWindows(
        [](HWND h, LPARAM param) -> BOOL {
            auto& c = *reinterpret_cast<Ctx*>(param);
            return IsHoverPopupWindow(h, c.pid, c.exe) ? (c.found = h, FALSE) : TRUE;
        },
        reinterpret_cast<LPARAM>(&ctx));
    return ctx.found;
}

} // namespace

void TrayPanel::FollowMenuAt(POINT at, const std::wstring& exe, DWORD preferredPid, std::optional<RECT> icon)
{
    FollowMenu(at, exe, preferredPid, icon);
}
void TrayPanel::StopMenuFollow() { StopFollow(); }

bool TrayPanel::MatchesIconProcess(DWORD pid, const TrayIcon& icon)
{
    return pid != 0 && pid != GetCurrentProcessId() && ((icon.pid && pid == icon.pid) || MatchProcessExe(pid, icon.exe) == ProcessMatch::Match);
}

void TrayPanel::YieldTopmostForMenu()
{
    if (!surface_.Visible())
        return;
    HideTip();
    SetWindowPos(surface_.Hwnd(), HWND_NOTOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
    yieldedTopmost_ = true;
}

void TrayPanel::RestoreTopmostIfYielded()
{
    if (yieldedTopmost_ && surface_.Visible())
        SetWindowPos(surface_.Hwnd(), HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    yieldedTopmost_ = false;
}

void TrayPanel::StartMenuSession(const TrayIcon& icon)
{
    EndPopupSession();
    YieldTopmostForMenu(); // Let non-topmost owner-drawn menus appear above the panel.
    sessionMode_ = SessionMode::Menu, menuObserved_ = false, menuSessionAt_ = GetTickCount64();
    menuPid_ = icon.pid ? icon.pid : tray::RecordPid(icon.recordId);
    menuExe_ = icon.exe, hoverPopupHwnd_ = nullptr;
    if (HWND hwnd = surface_.Hwnd())
        SetTimer(hwnd, kMenuTimer, kMenuPollMs, nullptr);
}

void TrayPanel::StartHoverSession(const TrayIcon& icon, HWND popup)
{
    EndPopupSession();
    sessionMode_ = SessionMode::Hover, menuObserved_ = true, menuSessionAt_ = GetTickCount64();
    menuPid_ = icon.pid ? icon.pid : tray::RecordPid(icon.recordId);
    menuExe_ = icon.exe, hoverPopupHwnd_ = popup;
    if (HWND hwnd = surface_.Hwnd())
        SetTimer(hwnd, kMenuTimer, kMenuPollMs, nullptr);
}

void TrayPanel::EndPopupSession()
{
    if (HWND hwnd = surface_.Hwnd())
        KillTimer(hwnd, kMenuTimer);
    sessionMode_ = SessionMode::None, menuObserved_ = false, hoverSettle_ = false, menuSessionAt_ = 0, panelReenterUntil_ = 0, menuPid_ = 0,
    hoverPopupHwnd_ = nullptr, menuExe_.clear();
    if (yieldedTopmost_ && surface_.Visible() && GetForegroundWindow() == surface_.Hwnd())
        RestoreTopmostIfYielded();
}

bool TrayPanel::IsPointInActiveMenu(POINT screenPt) const
{
    HWND under = WindowFromPoint(screenPt);
    HWND root = under ? GetAncestor(under, GA_ROOT) : nullptr;
    return root && (root == surface_.Hwnd() || (tip_ && root == tip_->Hwnd()) || IsMenuPopupWindow(root, menuPid_, menuExe_));
}

bool TrayPanel::IsPointInActivePopup(POINT screenPt) const
{
    if (sessionMode_ == SessionMode::Menu)
        return IsPointInActiveMenu(screenPt);
    HWND under = WindowFromPoint(screenPt);
    HWND root = under ? GetAncestor(under, GA_ROOT) : nullptr;
    return root && (root == surface_.Hwnd() || (tip_ && root == tip_->Hwnd()) || (hoverPopupHwnd_ && root == hoverPopupHwnd_) ||
                    IsHoverPopupWindow(root, menuPid_, menuExe_));
}

bool TrayPanel::IsActiveMenuOpen() const
{
    if (g_follow.menu && IsWindowVisible(g_follow.menu))
        return true;
    struct Ctx {
        DWORD pid;
        const std::wstring& exe;
        bool open = false;
    } ctx{menuPid_, menuExe_};
    EnumWindows(
        [](HWND h, LPARAM param) -> BOOL {
            auto& c = *reinterpret_cast<Ctx*>(param);
            return IsMenuPopupWindow(h, c.pid, c.exe) ? (c.open = true, FALSE) : TRUE;
        },
        reinterpret_cast<LPARAM>(&ctx));
    return ctx.open;
}

bool TrayPanel::IsActiveHoverPopupOpen() const
{
    if (hoverPopupHwnd_ && IsWindow(hoverPopupHwnd_) && IsWindowVisible(hoverPopupHwnd_))
        return true;
    return FindVisibleHoverPopup(menuPid_, menuExe_) != nullptr;
}

void TrayPanel::HandleMenuSessionTimer()
{
    if (IsActiveMenuOpen()) {
        menuObserved_ = true;
        return;
    }
    if (!menuObserved_ && GetTickCount64() - menuSessionAt_ < 3500)
        return;
    if (GetForegroundWindow() == surface_.Hwnd()) {
        EndPopupSession();
        return;
    }
    if (menuObserved_ && GetTickCount64() < panelReenterUntil_) {
        SetForegroundWindow(surface_.Hwnd());
        if (GetForegroundWindow() == surface_.Hwnd())
            EndPopupSession();
        return;
    }
    Close();
}

void TrayPanel::HandleHoverSessionTimer()
{
    HWND fg = GetForegroundWindow();
    if (fg == surface_.Hwnd()) {
        EndPopupSession();
        return;
    }
    const RECT panelRect = surface_.Rect();
    POINT cur{};
    const bool cursorInPanel = GetCursorPos(&cur) && PtInRect(&panelRect, cur);
    const bool fgIsHoverPopup = fg && (fg == hoverPopupHwnd_ || IsHoverPopupWindow(fg, menuPid_, menuExe_));
    if (fg && !fgIsHoverPopup) {
        if (cursorInPanel && GetTickCount64() < panelReenterUntil_)
            SetForegroundWindow(surface_.Hwnd());
        else
            Close();
        return;
    }
    if (IsActiveHoverPopupOpen())
        return;
    if (cursorInPanel || GetTickCount64() < panelReenterUntil_) {
        SetForegroundWindow(surface_.Hwnd());
        if (GetForegroundWindow() == surface_.Hwnd())
            EndPopupSession();
        return;
    }
    Close();
}

void TrayPanel::HandleSettleTimer()
{
    KillTimer(surface_.Hwnd(), kSettleTimer);
    const bool wasHoverSettle = std::exchange(hoverSettle_, false);
    HWND fg = GetForegroundWindow();
    if (wasHoverSettle && sessionMode_ == SessionMode::None) {
        if (const auto idx = IconIndex(hover_); idx && *idx < icons_.size() && !icons_[*idx].hostKey.empty()) {
            const TrayIcon& hovered = icons_[*idx];
            const DWORD hPid = hovered.pid ? hovered.pid : tray::RecordPid(hovered.recordId);
            if (IsHoverPopupWindow(fg, hPid, hovered.exe)) {
                StartHoverSession(hovered, GetAncestor(fg, GA_ROOT));
                return;
            }
            if (HWND found = FindVisibleHoverPopup(hPid, hovered.exe)) {
                StartHoverSession(hovered, found);
                return;
            }
        }
    }
    wchar_t cls[64] = {};
    if (fg)
        GetClassNameW(fg, cls, 64);
    const ULONGLONG now = GetTickCount64();
    const ULONGLONG doubleClickMs = GetDoubleClickTime();
    const ULONGLONG elapsed = lastClick_ && now >= lastWhen_ ? now - lastWhen_ : doubleClickMs;
    if (sessionMode_ != SessionMode::None || fg == surface_.Hwnd())
        return;
    if (fg && IsShellTrayClass(cls) && lastClick_ && elapsed < doubleClickMs) {
        SetTimer(surface_.Hwnd(), kSettleTimer, kSettleMs, nullptr);
        return;
    }
    Close();
}

void TrayPanel::OnOutsideMouseDown(LPARAM l)
{
    if (!surface_.Visible())
        return;
    const POINT screenPt{GET_X_LPARAM(l), GET_Y_LPARAM(l)};
    const RECT panelRect = surface_.Rect();
    if (sessionMode_ == SessionMode::None) {
        if (PtInRect(&panelRect, screenPt))
            return;
        RECT tipRect{};
        if (tip_ && tip_->Visible() && GetWindowRect(tip_->Hwnd(), &tipRect) && PtInRect(&tipRect, screenPt))
            return;
        Close();
        return;
    }
    if (PtInRect(&panelRect, screenPt)) {
        panelReenterUntil_ = GetTickCount64() + 300;
        return;
    }
    if (!IsPointInActivePopup(screenPt))
        Close();
}

void TrayPanel::HandleDeactivate(HWND activating)
{
    if (sessionMode_ != SessionMode::None)
        return;
    if (lastClick_ && GetTickCount64() - lastWhen_ <= GetDoubleClickTime()) {
        hoverSettle_ = false;
        SetTimer(surface_.Hwnd(), kSettleTimer, kSettleMs, nullptr);
        return;
    }
    if (const auto idx = IconIndex(hover_); idx && *idx < icons_.size() && !icons_[*idx].hostKey.empty()) {
        const TrayIcon& hovered = icons_[*idx];
        const DWORD hPid = hovered.pid ? hovered.pid : tray::RecordPid(hovered.recordId);
        HWND other = activating ? activating : GetForegroundWindow();
        if (IsHoverPopupWindow(other, hPid, hovered.exe)) {
            StartHoverSession(hovered, GetAncestor(other, GA_ROOT));
            return;
        }
        if (HWND found = FindVisibleHoverPopup(hPid, hovered.exe)) {
            StartHoverSession(hovered, found);
            return;
        }
        const RECT panelRect = surface_.Rect();
        POINT cur{};
        if ((!other || other == surface_.Hwnd()) && GetCursorPos(&cur) && PtInRect(&panelRect, cur)) {
            hoverSettle_ = true;
            SetTimer(surface_.Hwnd(), kSettleTimer, 50, nullptr);
            return;
        }
    }
    Close();
}

} // namespace atrium
