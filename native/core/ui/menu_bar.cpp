#include "ui/menu_bar.h"

#include "localization.h"
#include "log.h"
#include "posted.h"
#include "render/capture.h"
#include "render/ui_font.h"
#include "render/wifi_glyph.h"
#include "shell/displays.h"
#include "shell/games.h"
#include "shell/radios.h"
#include "shell/shell_icon.h"
#include "shell/shell_taskbar.h"
#include "shell/tray_model.h"
#include "ui/popup_theme.h"
#include "ui/widget_faces.h"

#include <dwmapi.h>
#include <windowsx.h>

#include <algorithm>
#include <cmath>
#include <iterator>

namespace atrium {

namespace {

// macOS's menu bar: 24 high, 13 text, titles 9 apart from their highlight's edge. Its symbols share one
// visual size (about the text's): kGlyphPx for font symbols, the Wi-Fi fan kFanR high, the battery
// kBatteryW wide; the kept apps' icons kAppPx, clear of the screen's edge.
constexpr float kHeight = 24, kTextPx = 13, kTitlePad = 9, kEdge = 10, kSlotW = 30, kPlateInset = 2.5f, kPlateR = 5;
constexpr float kGlyphPx = 14, kFanR = 10, kBatteryW = 24, kPercentPx = 12, kAppPx = 14;
constexpr float kTipFontPx = 12, kTipPadX = 10, kTipPadY = 5, kTipMinH = 24, kTipRadius = 7;
constexpr UINT_PTR kClockTimer = 0x4D31, kPointerTimer = 0x4D32, kTipTimer = 0x4D33, kRemoveRetryTimer = 0x4D34;
constexpr UINT kPointerMs = 50, kTipDelayMs = 350, kRemoveRetryMs = 1000;
constexpr ULONGLONG kLeaveMs = 450;
constexpr DWORD kRadioEveryMs = 20000; // Bluetooth turned on or off elsewhere shows within this

MenuBar* g_menuBar = nullptr; // the WinEvent callback's

UINT AppBarNotice()
{
    static const UINT kNotice = RegisterWindowMessageW(L"Atrium.MenuBar.AppBar");
    return kNotice;
}

UINT WeatherNotice()
{
    static const UINT kNotice = RegisterWindowMessageW(L"Atrium.MenuBar.Weather");
    return kNotice;
}

UINT IconsNotice() // wParam: iconGen_ they were read for, lParam: std::vector<IconImage>* (taken)
{
    static const UINT kNotice = RegisterWindowMessageW(L"Atrium.MenuBar.Icons");
    return kNotice;
}

UINT RadioNotice() // wParam: a Bluetooth radio is there, lParam: it is on
{
    static const UINT kNotice = RegisterWindowMessageW(L"Atrium.MenuBar.Radios");
    return kNotice;
}

// Windows' taskbar and Start in light mode (Settings > Personalization > Colors), as the system style follows.
bool SystemUsesLight()
{
    DWORD v = 1, size = sizeof(v);
    RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize", L"SystemUsesLightTheme", RRF_RT_REG_DWORD, nullptr,
                 &v, &size);
    return v != 0;
}

// SetWindowCompositionAttribute's accent (user32, no header): the acrylic blur behind the window.
struct AccentPolicy {
    int state;
    int flags;
    DWORD color; // AABBGGRR
    int animation;
};
struct CompositionData {
    DWORD attribute;
    PVOID data;
    SIZE_T size;
};
constexpr DWORD kAccentPolicy = 19;
constexpr int kAccentDisabled = 0, kAccentAcrylic = 4;

void SetAccent(HWND hwnd, int state, DWORD color)
{
    using Fn = BOOL(WINAPI*)(HWND, CompositionData*);
    static auto fn = reinterpret_cast<Fn>(GetProcAddress(GetModuleHandleW(L"user32.dll"), "SetWindowCompositionAttribute"));
    if (!fn)
        return;
    AccentPolicy accent{state, 2, color, 0};
    CompositionData data{kAccentPolicy, &accent, sizeof(accent)};
    fn(hwnd, &data);
}

D2D1_COLOR_F Rgba(uint32_t rgb, float a) { return D2D1::ColorF(rgb, a); }

std::wstring Degrees(float t) { return std::to_wstring(int(std::lround(t))) + L"°"; }

std::wstring Percent(const SystemStatus& s) { return s.batteryPercent < 0 ? std::wstring() : std::to_wstring(s.batteryPercent) + L"%"; }

bool AllowRaise(std::map<HWND, std::pair<int, ULONGLONG>>& raises, HWND target)
{
    const ULONGLONG now = GetTickCount64();
    for (auto it = raises.begin(); it != raises.end();)
        it = (now - it->second.second > 10000 || !IsWindow(it->first)) ? raises.erase(it) : std::next(it);
    auto& count = raises.try_emplace(target, 0, now).first->second;
    return ++count.first <= 4;
}

bool SameTraySlotBinding(const TrayIcon* a, const TrayIcon* b)
{
    if (!a || !b)
        return a == b;
    return a->hostKey == b->hostKey && a->recordId == b->recordId && a->pid == b->pid;
}

std::wstring TrimTipText(std::wstring_view s)
{
    const size_t first = s.find_first_not_of(L" \t\r\n");
    if (first == std::wstring_view::npos)
        return {};
    const size_t last = s.find_last_not_of(L" \t\r\n");
    return std::wstring(s.substr(first, last - first + 1));
}

} // namespace

MenuBar::MenuBar(HINSTANCE instance) : surface_(instance, L"Atrium Menu Bar", false, 0)
{
    g_menuBar = this;
    DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory), reinterpret_cast<IUnknown**>(dwrite_.put()));
    surface_.SetGlassless(true);
    surface_.SetRadius(0);
    surface_.paint = [this](Canvas& c) { Paint(c); };
    surface_.message = [this](UINT m, WPARAM w, LPARAM l, LRESULT& r) { return Message(m, w, l, r); };

    // Non-activatable (WS_EX_NOACTIVATE), click-through tooltip for kept-app / multi-instance hover.
    tooltip_ = std::make_unique<Surface>(instance, L"Atrium MenuBar Tooltip", false, 6.f, false, true);
    tooltip_->SetGlassless(true);
    tooltip_->SetRadius(kTipRadius);
    tooltip_->paint = [this](Canvas& c) {
        const bool light = Look() == MenuBarStyle::Light;
        const D2D1_RECT_F bounds = D2D1::RectF(0, 0, hoverTipSize_.width, hoverTipSize_.height);
        const D2D1_COLOR_F bg = light ? Rgba(0xF6F6F6, 0.96f) : Rgba(0x282626, 0.96f);
        const D2D1_COLOR_F border = light ? Rgba(0x000000, 0.14f) : Rgba(0xFFFFFF, 0.18f);
        const D2D1_COLOR_F ink = light ? Rgba(0x000000, 0.88f) : Rgba(0xFFFFFF, 0.94f);
        c.halo = false;
        c.Fill(bounds, kTipRadius, bg);
        c.Stroke(bounds, kTipRadius, border, 1.f);
        c.Text(hoverTipText_, D2D1::RectF(kTipPadX, kTipPadY, bounds.right - kTipPadX, bounds.bottom - kTipPadY), kTipFontPx, ink, DWRITE_FONT_WEIGHT_NORMAL, 0,
               true);
    };
}

MenuBar::~MenuBar()
{
    HideHoverTip();
    tooltip_.reset();
    StopRadios();
    if (iconThread_.joinable())
        iconThread_.join();
    weatherSource_.reset();
    UnhookEvents();
    UpdateAppBar(false);
    if (g_menuBar == this)
        g_menuBar = nullptr;
}

void MenuBar::UnhookEvents()
{
    for (HWINEVENTHOOK& h : hooks_) {
        if (h) {
            UnhookWinEvent(h);
            h = nullptr;
        }
    }
}

void MenuBar::Apply(bool on, MenuBarStyle style, const std::vector<std::wstring>& items, const std::vector<PinnedApp>& apps)
{
    const bool appsChanged = apps != apps_;
    const bool changed = style != style_ || items != shownItems_ || appsChanged;
    style_ = style;
    if (style_ == MenuBarStyle::System)
        systemLight_ = SystemUsesLight();
    shownItems_ = items;
    if (appsChanged) {
        apps_ = apps;
        appIds_.clear();
        for (const PinnedApp& app : apps_)
            appIds_.push_back(appIdentity ? appIdentity(app) : std::pair<std::wstring, std::wstring>{});
        appIcons_.assign(apps_.size(), IconImage{});
        ++iconGen_;
        LoadAppIcons();
        SyncAppSlots();
    }
    if (on == on_) {
        if (!on_ && (appBar_ || appBarRemovePending_))
            UpdateAppBar(false);
        if (on && changed) {
            UpdateSources();
            ApplyBackdrop();
            Layout();
            surface_.Invalidate();
        }
        return;
    }
    on_ = on;
    if (on) {
        KillTimer(surface_.Hwnd(), kRemoveRetryTimer);
        appBarRemovePending_ = false;
        appBarRemoveRetries_ = 0;
        // A full-screen app coming to the front: the bar steps aside (UpdateShown).
        const DWORD evs[] = {EVENT_SYSTEM_FOREGROUND, EVENT_SYSTEM_MOVESIZEEND};
        for (int i = 0; i < 2; ++i)
            hooks_[i] = SetWinEventHook(evs[i], evs[i], nullptr, &MenuBar::ForegroundEvent, 0, 0, WINEVENT_OUTOFCONTEXT);
        clock_ = Clock();
        UpdateSources();
        Place();
        SetTimer(surface_.Hwnd(), kClockTimer, 1000, nullptr);
        Log(L"menubar: on (%s%s)", style_ == MenuBarStyle::System ? L"system, " : L"",
            Look() == MenuBarStyle::Dark        ? L"dark" :
            Look() == MenuBarStyle::Transparent ? L"transparent" :
                                                  L"light");
        return;
    }
    UnhookEvents();
    KillTimer(surface_.Hwnd(), kClockTimer);
    KillTimer(surface_.Hwnd(), kPointerTimer);
    HideHoverTip();
    if (onTrayHover)
        onTrayHover(nullptr, {});
    steppedAside_ = revealed_ = false;
    edgeDwell_.Reset();
    leftAt_ = 0;
    hover_ = pressed_ = -1;
    tracking_ = false;
    raises_.clear();
    UpdateSources();
    UpdateAppBar(false);
    surface_.Hide(false);
    shown_ = false;
    Log(L"menubar: off");
}

void MenuBar::SetMusic(std::shared_ptr<MusicFeed> feed, bool shown, std::wstring tip)
{
    const bool relayout = shown != musicShown_;
    musicFeed_ = std::move(feed);
    musicShown_ = shown;
    musicTip_ = std::move(tip);
    if (!on_)
        return;
    if (relayout)
        Layout();
    UpdateHoverTip();
    surface_.Invalidate();
}

void MenuBar::WakeMusic()
{
    if (on_ && musicShown_ && Shows(L"nowplaying"))
        surface_.Invalidate();
}

bool MenuBar::Shows(const wchar_t* id) const { return std::ranges::find(shownItems_, id) != shownItems_.end(); }

// The forecast is fetched, and the radios read, only while the bar shows their entries.
void MenuBar::UpdateSources()
{
    const bool weather = on_ && Shows(L"weather");
    if (weather && !weatherSource_) {
        weatherSource_ = std::make_unique<WeatherSource>(surface_.Hwnd(), WeatherNotice());
        weatherSource_->SetLocation(weatherLocation_);
        weather_ = weatherSource_->Latest(); // the last one kept, until the first fetch
        weatherSource_->SetActive(true);
    } else if (!weather && weatherSource_) {
        weatherSource_.reset();
    }
    const bool radios = on_ && Shows(L"bluetooth");
    if (radios && !radioThread_.joinable()) {
        radioQuit_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        radioThread_ = std::thread([hwnd = surface_.Hwnd(), quit = radioQuit_] {
            winrt::init_apartment(winrt::apartment_type::multi_threaded);
            do {
                const RadioState r = QueryRadios();
                PostMessageW(hwnd, RadioNotice(), r.btPresent, r.btOn);
            } while (WaitForSingleObject(quit, kRadioEveryMs) == WAIT_TIMEOUT);
            winrt::uninit_apartment();
        });
    } else if (!radios) {
        StopRadios();
    }
}

// Read off the UI thread (the shell blocks), at the size the bar shows them on its display.
void MenuBar::LoadAppIcons()
{
    if (apps_.empty())
        return;
    if (iconThread_.joinable())
        iconThread_.join();
    std::vector<std::wstring> names;
    names.reserve(apps_.size());
    for (const PinnedApp& app : apps_)
        names.push_back(!app.path.empty() ? app.path : L"shell:AppsFolder\\" + app.aumid);
    const int px = std::max(16, int(std::lround(16 * PopupScale(rect_.right > rect_.left ? rect_ : RECT{0, 0, 1, 1}))));
    iconThread_ = std::thread([hwnd = surface_.Hwnd(), gen = iconGen_, names = std::move(names), px] {
        winrt::init_apartment(winrt::apartment_type::single_threaded);
        auto icons = std::make_unique<std::vector<IconImage>>(names.size());
        for (size_t i = 0; i < names.size(); ++i)
            LoadShellImage(names[i], px, (*icons)[i]);
        PostOwned(hwnd, IconsNotice(), gen, std::move(icons)); // the bar has them now
        winrt::uninit_apartment();
    });
}

void MenuBar::StopRadios()
{
    if (!radioThread_.joinable())
        return;
    SetEvent(radioQuit_);
    radioThread_.join();
    CloseHandle(radioQuit_);
    radioQuit_ = nullptr;
}

void MenuBar::RefreshDisplays()
{
    if (on_)
        Place();
    else if (appBar_ || appBarRemovePending_)
        UpdateAppBar(false);
}

void MenuBar::OnTaskbarCreated()
{
    if (!on_) {
        if (appBar_ || appBarRemovePending_)
            UpdateAppBar(false);
        return;
    }
    appBarNeedsReRegister_ = true;
    Place(true);
}

void MenuBar::SetStatus(const SystemStatus& status)
{
    if (status == status_)
        return;
    status_ = status;
    if (on_) {
        Layout();
        surface_.Invalidate();
    }
}

void MenuBar::SetIme(const std::wstring& glyph)
{
    if (glyph == ime_)
        return;
    ime_ = glyph;
    if (on_) {
        Layout();
        surface_.Invalidate();
    }
}

void MenuBar::WeatherChanged()
{
    if (weatherSource_)
        weather_ = weatherSource_->Latest();
    if (onWeatherChanged)
        onWeatherChanged(weather_);
    if (on_) {
        Layout();
        surface_.Invalidate();
    }
}

void MenuBar::SetWeatherLocation(const WeatherLocationOverride& location)
{
    if (location == weatherLocation_)
        return;
    weatherLocation_ = location;
    if (weatherSource_) {
        weatherSource_->SetLocation(weatherLocation_);
        weather_ = weatherSource_->Latest();
        if (on_) {
            Layout();
            surface_.Invalidate();
        }
    }
}

void MenuBar::ReloadLanguage()
{
    if (weatherSource_)
        weatherSource_->Refresh();
    if (!on_)
        return;
    clock_ = Clock();
    Layout();
    surface_.Invalidate();
}

RECT MenuBar::EntryRect(const std::wstring& key) const
{
    for (const Item& it : items_)
        if (it.key == key)
            return RECT{rect_.left + LONG(std::lround(it.left * scale_)), rect_.top, rect_.left + LONG(std::lround(it.right * scale_)), rect_.bottom};
    return RECT{};
}

void CALLBACK MenuBar::ForegroundEvent(HWINEVENTHOOK, DWORD, HWND, LONG idObject, LONG, DWORD, DWORD)
{
    if (g_menuBar && idObject == OBJID_WINDOW && g_menuBar->on_) {
        g_menuBar->UpdateShown();
        g_menuBar->GuardStacking();
    }
}

void MenuBar::Place(bool reRegister)
{
    if (!on_)
        return;
    HMONITOR monitor = MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO mi{sizeof(mi)};
    if (!GetMonitorInfoW(monitor, &mi))
        return;
    monitor_ = monitor;
    scale_ = PopupScale(mi.rcMonitor);
    rect_ = RECT{mi.rcMonitor.left, mi.rcMonitor.top, mi.rcMonitor.right, mi.rcMonitor.top + LONG(std::lround(kHeight * scale_))};
    UpdateAppBar(true, reRegister);
    Layout();
    shown_ = false; // placed anew: UpdateShown shows it there
    UpdateShown();
}

void MenuBar::UpdateShown()
{
    if (!on_ || !monitor_) {
        steppedAside_ = revealed_ = false;
        edgeDwell_.Reset();
        leftAt_ = 0;
        KillTimer(surface_.Hwnd(), kPointerTimer);
    } else {
        const bool fs = FullScreenInFront(monitor_);
        if (fs != steppedAside_) {
            steppedAside_ = fs;
            if (steppedAside_) {
                SetTimer(surface_.Hwnd(), kPointerTimer, kPointerMs, nullptr);
            } else {
                KillTimer(surface_.Hwnd(), kPointerTimer);
                revealed_ = false;
                edgeDwell_.Reset();
                leftAt_ = 0;
            }
        }
        if (steppedAside_ && revealed_ && BlocksEdgeReveal(monitor_)) {
            revealed_ = false;
            leftAt_ = 0;
        }
    }
    const bool want = on_ && monitor_ && (!steppedAside_ || revealed_);
    const HWND hwnd = surface_.Hwnd();
    const bool osVisible = hwnd && IsWindowVisible(hwnd) && !IsIconic(hwnd);
    if (want == shown_ && want == surface_.Visible() && (!want || osVisible))
        return;
    shown_ = want;
    if (!want) {
        HideHoverTip();
        if (onTrayHover)
            onTrayHover(nullptr, {});
        hover_ = pressed_ = -1;
        tracking_ = false;
        surface_.Hide(false);
        Log(L"menubar: steps aside (a full-screen app)");
        return;
    }
    const bool wasVisible = surface_.Visible();
    const CoverScan scan = ScanCoverAbove(!wasVisible || !osVisible);
    if (wasVisible && osVisible) {
        surface_.Move(rect_, true);
        if ((revealed_ || (GetWindowLongPtrW(hwnd, GWL_EXSTYLE) & WS_EX_TOPMOST) == 0) && !scan.protectedAbove)
            surface_.RaiseTopmost();
    } else {
        if (wasVisible && !osVisible)
            ShowWindow(hwnd, SW_SHOWNOACTIVATE);
        if (scan.lowestProtected)
            SetWindowPos(hwnd, scan.lowestProtected, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
        if (wasVisible) {
            surface_.Move(rect_, scan.protectedAbove);
            if (!scan.protectedAbove)
                surface_.RaiseTopmost();
        } else {
            surface_.Show(rect_, false, POINT{(rect_.left + rect_.right) / 2, rect_.top}, false, !scan.protectedAbove);
        }
    }
    ApplyBackdrop();
    surface_.Invalidate();
}

void MenuBar::WatchPointer()
{
    if (!on_ || !monitor_ || !steppedAside_) {
        edgeDwell_.Reset();
        KillTimer(surface_.Hwnd(), kPointerTimer);
        return;
    }
    POINT p{};
    if (!GetCursorPos(&p))
        return;
    const int summonPx = EdgeSummonThicknessPx(RemoteVisible(), scale_);
    const ULONGLONG now = GetTickCount64();
    if (!revealed_) {
        MONITORINFO mi{sizeof(mi)};
        const bool inZone = GetMonitorInfoW(monitor_, &mi) && p.x >= mi.rcMonitor.left && p.x < mi.rcMonitor.right && p.y >= mi.rcMonitor.top &&
                            p.y < mi.rcMonitor.top + summonPx;
        if (!inZone) {
            edgeDwell_.Reset();
            return;
        }
        bool requireDwell = false;
        if (!AllowsMouseEdgeSummon(monitor_, &requireDwell)) {
            edgeDwell_.Reset();
            return;
        }
        const EdgeSummonVerdict verdict = requireDwell ? EdgeSummonVerdict::Dwell : EdgeSummonVerdict::Immediate;
        if (!EdgeDwellSatisfied(verdict, edgeDwell_, now))
            return;
        edgeDwell_.Reset();
        revealed_ = true;
        leftAt_ = 0;
        UpdateShown();
        return;
    }
    edgeDwell_.Reset();
    if (BlocksEdgeReveal(monitor_)) {
        revealed_ = false;
        leftAt_ = 0;
        UpdateShown();
        return;
    }
    RECT zone = rect_;
    zone.bottom += LONG(std::lround(8.f * scale_));
    if (PtInRect(&zone, p) || (keepShown && keepShown())) {
        leftAt_ = 0;
        return;
    }
    if (!leftAt_)
        leftAt_ = now;
    else if (now - leftAt_ >= kLeaveMs) {
        revealed_ = false;
        leftAt_ = 0;
        UpdateShown();
    }
}

MenuBar::CoverScan MenuBar::ScanCoverAbove(bool scanAll) const
{
    CoverScan scan;
    if (!monitor_ || GameInFront(monitor_)) {
        scan.protectedAbove = monitor_ != nullptr;
        return scan;
    }
    const DWORD selfPid = GetCurrentProcessId();
    const HWND fg = GetForegroundWindow();
    const HWND selfHwnd = surface_.Hwnd();
    for (HWND w = GetTopWindow(nullptr); w; w = GetWindow(w, GW_HWNDNEXT)) {
        if (!scanAll && w == selfHwnd)
            break;
        if (w == selfHwnd || !IsWindowVisible(w) || IsIconic(w))
            continue;
        DWORD pid = 0;
        GetWindowThreadProcessId(w, &pid);
        if (pid == selfPid || IsCloakedWindow(w))
            continue;
        const LONG_PTR ex = GetWindowLongPtrW(w, GWL_EXSTYLE);
        if (IsClickThroughLayered(ex))
            continue;
        wchar_t cls[96] = {};
        GetClassNameW(w, cls, 96);
        // #370-3a: Progman/WorkerW (e.g. raised during Show Desktop Win+D) never cover MenuBar as
        // protected overlays; MenuBar must raise above the desktop.
        if (wcscmp(cls, L"Progman") == 0 || wcscmp(cls, L"WorkerW") == 0) {
            if (!scanAll && !scan.cover)
                scan.cover = w;
            continue;
        }
        if (scanAll && !(ex & WS_EX_TOPMOST))
            continue;
        RECT r{}, overlap{};
        if (!GetWindowRect(w, &r) || !IntersectRect(&overlap, &r, &rect_))
            continue;
        const bool coversMon = CoversMonitor(w, r);
        const LONG_PTR style = GetWindowLongPtrW(w, GWL_STYLE);
        const bool allowlistedTopmost = revealed_ && (ex & WS_EX_TOPMOST) && coversMon && IsEdgeSummonAllowlistedWindow(w);
        const bool isProtected = ((ex & WS_EX_TOPMOST) && coversMon && !allowlistedTopmost) || IsGameWindow(w) || IsRemoteDesktopConnectionBarClass(cls) ||
                                 ShouldIgnoreTopmostOverlayWindow(cls, style, ex, fg && w == fg, fg && GetWindow(w, GW_OWNER) == fg, coversMon);
        if (isProtected) {
            scan.protectedAbove = true;
            scan.lowestProtected = w;
        } else if (!scan.cover) {
            scan.cover = w;
        }
    }
    return scan;
}

void MenuBar::GuardStacking()
{
    if (!on_ || !shown_ || !surface_.Visible() || !monitor_)
        return;
    const HWND hwnd = surface_.Hwnd();
    if (!IsWindowVisible(hwnd) || IsIconic(hwnd))
        ShowWindow(hwnd, SW_SHOWNOACTIVATE);
    const CoverScan scan = ScanCoverAbove(false);
    const bool lostTopmost = (GetWindowLongPtrW(hwnd, GWL_EXSTYLE) & WS_EX_TOPMOST) == 0;
    if (!scan.protectedAbove && (scan.cover || lostTopmost)) {
        if (!scan.cover || AllowRaise(raises_, scan.cover))
            surface_.RaiseTopmost();
    }
}

// The strip at the top of the screen is the bar's: maximized windows end below it.
void MenuBar::UpdateAppBar(bool on, bool reRegister)
{
    APPBARDATA abd{sizeof(abd)};
    abd.hWnd = surface_.Hwnd();
    if (!abd.hWnd)
        return;
    UINT_PTR out = 0;
    HWND currentTray = ShellTaskbar();
    DWORD currentPid = 0;
    if (currentTray)
        GetWindowThreadProcessId(currentTray, &currentPid);
    if (!on) {
        if (appBar_ || appBarRemovePending_ || appBarEverAttempted_) {
            const bool removed = TryAppBarMessage(ABM_REMOVE, abd, out);
            if (ConfirmMenuBarAppBarRemoval(removed, out, currentTray, currentPid, appBarShellTray_, appBarShellPid_)) {
                appBar_ = false;
                appBarRemovePending_ = false;
                appBarNeedsReRegister_ = false;
                appBarEverAttempted_ = false;
                appBarRemoveRetries_ = 0;
                appBarShellTray_ = nullptr;
                appBarShellPid_ = 0;
                KillTimer(surface_.Hwnd(), kRemoveRetryTimer);
            } else {
                ++appBarRemoveRetries_;
                if (appBar_ || appBarRemoveRetries_ < kMaxRemoveRetries) {
                    appBarRemovePending_ = true;
                    SetTimer(surface_.Hwnd(), kRemoveRetryTimer, kRemoveRetryMs, nullptr);
                } else {
                    appBarRemovePending_ = false;
                    appBarEverAttempted_ = false;
                    appBarRemoveRetries_ = 0;
                    KillTimer(surface_.Hwnd(), kRemoveRetryTimer);
                }
            }
        } else {
            appBarNeedsReRegister_ = false;
            appBarRemoveRetries_ = 0;
            appBarShellTray_ = nullptr;
            appBarShellPid_ = 0;
            KillTimer(surface_.Hwnd(), kRemoveRetryTimer);
        }
        return;
    }
    if (!on_)
        return;
    KillTimer(surface_.Hwnd(), kRemoveRetryTimer);
    appBarRemovePending_ = false;
    appBarRemoveRetries_ = 0;
    const bool sameConfirmedShell =
        appBar_ && appBarShellTray_ != nullptr && currentTray == appBarShellTray_ && currentPid != 0 && currentPid == appBarShellPid_;
    if (!sameConfirmedShell || reRegister || appBarNeedsReRegister_) {
        abd.uCallbackMessage = AppBarNotice();
        appBarEverAttempted_ = true;
        if (!TryAppBarMessage(ABM_NEW, abd, out)) {
            appBarNeedsReRegister_ = true;
            return;
        }
        if (out == 0 && !sameConfirmedShell && currentTray != nullptr) {
            UINT_PTR removeOut = 0;
            TryAppBarMessage(ABM_REMOVE, abd, removeOut);
            abd.uCallbackMessage = AppBarNotice();
            out = 0;
            if (!TryAppBarMessage(ABM_NEW, abd, out)) {
                appBarNeedsReRegister_ = true;
                return;
            }
        }
        if (out != 0) {
            appBar_ = true;
            appBarNeedsReRegister_ = false;
            appBarShellTray_ = currentTray;
            appBarShellPid_ = currentPid;
        } else if (sameConfirmedShell) {
            appBarNeedsReRegister_ = false;
        } else {
            appBar_ = false;
            appBarShellTray_ = nullptr;
            appBarShellPid_ = 0;
            appBarNeedsReRegister_ = true;
            return;
        }
    }
    const LONG h = rect_.bottom - rect_.top;
    abd.uEdge = ABE_TOP;
    abd.rc = rect_;
    if (!TryAppBarMessage(ABM_QUERYPOS, abd, out)) {
        appBarNeedsReRegister_ = true;
        return;
    }
    abd.rc.bottom = abd.rc.top + h;
    if (!TryAppBarMessage(ABM_SETPOS, abd, out)) {
        appBarNeedsReRegister_ = true;
        return;
    }
    if (!EqualRect(&abd.rc, &rect_))
        Log(L"menubar: app bar granted (%ld,%ld,%ld,%ld), wanted (%ld,%ld,%ld,%ld)", abd.rc.left, abd.rc.top, abd.rc.right, abd.rc.bottom, rect_.left,
            rect_.top, rect_.right, rect_.bottom);
}

// Light and dark: the system's acrylic, tinted as macOS's bar; transparent: nothing behind the ink, but
// an invisible piece of the bar's glass, through which its render thread measures what is behind it
// region by region (WM_GLASS_INK), as for the popups: the ink follows it.
void MenuBar::ApplyBackdrop()
{
    const MenuBarStyle look = Look();
    const bool transparent = look == MenuBarStyle::Transparent;
    surface_.SetGlassless(!transparent);
    if (transparent) {
        ShapeDip measure{D2D1::RectF(0, 0, float(rect_.right - rect_.left) / scale_, kHeight), 0};
        measure.fade = 1;
        surface_.SetShapes({measure});
    }
    switch (look) {
    case MenuBarStyle::Light:
    case MenuBarStyle::System: SetAccent(surface_.Hwnd(), kAccentAcrylic, 0x80F0F0F0); break;
    case MenuBarStyle::Dark: SetAccent(surface_.Hwnd(), kAccentAcrylic, 0x70201E1E); break;
    case MenuBarStyle::Transparent: SetAccent(surface_.Hwnd(), kAccentDisabled, 0); break;
    }
}

float MenuBar::TextWidth(const std::wstring& s, bool bold) const
{
    if (!dwrite_ || s.empty())
        return 0;
    return MeasureUiText(dwrite_.get(), s, kTextPx * scale_, bold ? DWRITE_FONT_WEIGHT_SEMI_BOLD : DWRITE_FONT_WEIGHT_NORMAL) / scale_;
}

std::wstring MenuBar::Clock() const
{
    SYSTEMTIME st{};
    GetLocalTime(&st);
    wchar_t date[64]{}, time[32]{};
    if (LanguageIsEnglish()) {
        GetDateFormatEx(L"en-US", 0, &st, L"ddd MMM d", date, int(std::size(date)), nullptr);
        // English words, but the user's own clock: 24-hour when their short time format is.
        wchar_t pattern[80]{};
        const bool hours24 =
            GetLocaleInfoEx(LOCALE_NAME_USER_DEFAULT, LOCALE_SSHORTTIME, pattern, int(std::size(pattern))) > 0 && wcschr(pattern, L'H') != nullptr;
        GetTimeFormatEx(L"en-US", TIME_NOSECONDS, &st, hours24 ? L"HH:mm" : nullptr, time, int(std::size(time)));
    } else {
        GetDateFormatEx(L"zh-CN", 0, &st, L"M月d日 ddd", date, int(std::size(date)), nullptr);
        GetTimeFormatEx(L"zh-CN", 0, &st, L"HH:mm", time, int(std::size(time)));
    }
    return std::wstring(date) + L"  " + time;
}

// The titles from the left, the entries from the right (DIP).
void MenuBar::Layout()
{
    items_.clear();
    const float w = float(rect_.right - rect_.left) / scale_;
    float x = kEdge;
    auto title = [&](const wchar_t* id, const std::wstring& text, bool bold) {
        if (!Shows(id))
            return;
        const float tw = std::ceil(TextWidth(text, bold)) + 2 * kTitlePad;
        items_.push_back({std::wstring(L"#") + id, x, x + tw});
        x += tw;
    };
    title(L"atrium", L"Atrium", true);
    title(L"settings", Tr(L"Settings"), false);
    title(L"files", Tr(L"Files"), false);
    // The entries from the right end leftwards: the reverse of kMenuBarItems' order, then the kept apps.
    float r = w - kEdge;
    auto entry = [&](const wchar_t* id, float width) {
        if (!Shows(id))
            return;
        items_.push_back({std::wstring(L"#") + id, r - width, r});
        r -= width;
    };
    entry(L"clock", std::ceil(TextWidth(clock_, false)) + 2 * kTitlePad);
    if (musicShown_)
        entry(L"nowplaying", kSlotW);
    entry(L"control", kSlotW);
    entry(L"spotlight", kSlotW);
    entry(L"network", kSlotW);
    if (status_.battery) // the charge, then the symbol
        entry(L"battery", kBatteryW + 5 + std::ceil(TextWidth(Percent(status_), false) * kPercentPx / kTextPx) + 2 * kTitlePad - 4);
    if (btPresent_)
        entry(L"bluetooth", kSlotW);
    if (weather_.ok)
        entry(L"weather", 18 + 4 + std::ceil(TextWidth(Degrees(weather_.temp), false)) + 2 * kTitlePad);
    if (!ime_.empty())
        entry(L"ime", std::max(kSlotW, std::ceil(TextWidth(ime_, false)) + 2 * kTitlePad));
    entry(L"tray", kSlotW);
    for (size_t i = appSlots_.size(); i-- > 0;) {
        items_.push_back({L"#app:" + std::to_wstring(i), r - kSlotW, r});
        r -= kSlotW;
    }
}

int MenuBar::ItemAt(POINT px) const
{
    const float x = float(px.x) / scale_, y = float(px.y) / scale_;
    if (y < 0 || y > kHeight)
        return -1;
    for (size_t i = 0; i < items_.size(); ++i)
        if (x >= items_[i].left && x < items_[i].right)
            return items_[i].key == L"#battery" ? -1 : int(i); // the charge is only shown
    return -1;
}

void MenuBar::Paint(Canvas& c)
{
    // Transparent: the glass's measure decides the ink, region by region (its theme's ink and wash, which
    // Canvas switches where what is behind needs the other). Light and dark: the look decides it.
    const MenuBarStyle look = Look();
    const bool adaptive = look == MenuBarStyle::Transparent && !c.panel;
    const bool light = look == MenuBarStyle::Light;
    if (!adaptive) {
        c.ink.dark.clear();
        c.theme = Theme::For(light);
        c.inkDark = light ? 1.f : 0.f;
    }
    c.halo = look == MenuBarStyle::Transparent;
    const D2D1_COLOR_F ink = adaptive ? c.theme.text : light ? Rgba(0x000000, 0.86f) : Rgba(0xFFFFFF, 0.94f);
    // The plate under the pointer (pressed: deeper): a light wash of the ink's opposite (white over light ink).
    D2D1_COLOR_F plate = adaptive ? c.theme.hover : light ? Rgba(0x000000, 0.14f) : Rgba(0xFFFFFF, 0.40f);
    if (adaptive)
        plate.a = std::min(1.f, plate.a * 2.f);
    if (musicShown_ && musicFeed_ && Shows(L"nowplaying")) { // the bars move while the music plays
        const double dt = musicMs_ > 0 ? c.now - musicMs_ : 0;
        musicMs_ = c.now;
        if (musicBars_.Step(musicFeed_->EffectivePeak(), musicFeed_->playing.load(std::memory_order_relaxed),
                            musicFeed_->intensity.load(std::memory_order_relaxed), dt))
            c.Continue();
        else
            musicMs_ = 0; // settled: the next frame starts afresh (WakeMusic)
    }
    const float w = float(rect_.right - rect_.left) / scale_;
    if (look != MenuBarStyle::Transparent) // a hairline under the bar, as macOS draws it
        c.Fill(D2D1::RectF(0, kHeight - 0.5f, w, kHeight), 0, light ? Rgba(0x000000, 0.08f) : Rgba(0x000000, 0.35f));
    for (size_t i = 0; i < items_.size(); ++i) {
        const Item& it = items_[i];
        const float hot = int(i) == pressed_ ? 1.f : int(i) == hover_ ? 0.6f : 0.f;
        if (hot > 0) { // grey under the pointer, deeper while pressed
            D2D1_COLOR_F p = plate;
            p.a *= hot;
            c.Fill(D2D1::RectF(it.left, kPlateInset, it.right, kHeight - kPlateInset), kPlateR, p);
        }
        PaintEntry(c, it, ink);
    }
}

bool MenuBar::SyncAppSlots()
{
    std::vector<AppSlot> next;
    next.reserve(apps_.size());
    for (size_t i = 0; i < apps_.size(); ++i) {
        std::vector<std::shared_ptr<const TrayIcon>> icons;
        if (i < appIds_.size() && trayIconsFor)
            icons = trayIconsFor(appIds_[i].first, appIds_[i].second);
        else if (i < appIds_.size() && trayIconFor) {
            if (auto one = trayIconFor(appIds_[i].first, appIds_[i].second))
                icons.push_back(std::move(one));
        }
        if (icons.empty()) {
            next.push_back({i, nullptr});
        } else {
            for (auto& icon : icons)
                next.push_back({i, std::move(icon)});
        }
    }
    const bool changed = next.size() != appSlots_.size() || !std::equal(next.begin(), next.end(), appSlots_.begin(), [](const AppSlot& a, const AppSlot& b) {
                             return a.appIndex == b.appIndex && SameTraySlotBinding(a.tray.get(), b.tray.get());
                         });
    appSlots_ = std::move(next);
    return changed;
}

std::shared_ptr<const TrayIcon> MenuBar::TrayForSlot(size_t slot) const { return slot < appSlots_.size() ? appSlots_[slot].tray : nullptr; }

void MenuBar::TrayChanged()
{
    if (apps_.empty())
        return;
    const bool slotsChanged = SyncAppSlots();
    if (!on_)
        return;
    if (slotsChanged) {
        hover_ = pressed_ = -1;
        Layout();
        if (onTrayHover)
            onTrayHover(nullptr, {});
    }
    UpdateHoverTip();
    surface_.Invalidate();
}

// A kept app: its tray icon as the tray panel draws it (the picture it sends, a one-shade glyph in the
// ink the bar needs there, the red dot pulsing while it waits for attention); else its app's icon.
void MenuBar::PaintApp(Canvas& c, size_t slot, float cx, float mid)
{
    const D2D1_RECT_F ir = D2D1::RectF(cx - kAppPx / 2, mid - kAppPx / 2, cx + kAppPx / 2, mid + kAppPx / 2);
    const std::shared_ptr<const TrayIcon> tray = TrayForSlot(slot);
    if (tray && tray->image) {
        const float dark = c.DarkAt(ir), inked = !tray->inked ? 0.f : tray->inkedOnLight ? dark : 1 - dark;
        wchar_t key[64];
        if (inked < 0.999f)
            swprintf_s(key, L"menubar-tray|%llu|normal", tray->imageVersion), c.Image(key, *tray->image, ir, 1 - inked);
        if (inked > 0.001f)
            swprintf_s(key, L"menubar-tray|%llu|inked", tray->imageVersion), c.Image(key, *tray->inked, ir, inked);
        if (trayAttention && trayAttention(*tray)) {
            const float pulse = 0.72f + 0.28f * float(std::sin(c.now * 0.006));
            c.Fill(D2D1::RectF(ir.right - 3, ir.top - 2, ir.right + 3, ir.top + 4), 3, D2D1::ColorF(0.96f, 0.22f, 0.25f, pulse));
            c.Continue();
        }
        return;
    }
    const size_t appIdx = slot < appSlots_.size() ? appSlots_[slot].appIndex : slot;
    if (appIdx < appIcons_.size() && !appIcons_[appIdx].Empty())
        c.Image(L"menubar-app|" + std::to_wstring(iconGen_) + L"|" + std::to_wstring(appIdx), appIcons_[appIdx], ir);
}

std::wstring MenuBar::HoverTipTextFor(size_t itemIndex) const
{
    if (itemIndex < items_.size() && items_[itemIndex].key == L"#nowplaying")
        return TrimTipText(musicTip_); // the track, as on the bar
    if (itemIndex >= items_.size() || !items_[itemIndex].key.starts_with(L"#app:"))
        return {};
    const size_t slot = std::stoul(items_[itemIndex].key.substr(5));
    if (const auto tray = TrayForSlot(slot)) {
        if (const std::wstring tip = TrimTipText(tray->tip); !tip.empty())
            return tip;
    }
    const size_t appIdx = slot < appSlots_.size() ? appSlots_[slot].appIndex : slot;
    return appIdx < apps_.size() ? TrimTipText(apps_[appIdx].name) : std::wstring{};
}

void MenuBar::ArmHoverTip()
{
    KillTimer(surface_.Hwnd(), kTipTimer);
    if (!on_ || !shown_ || hover_ < 0 || HoverTipTextFor(size_t(hover_)).empty()) {
        HideHoverTip();
        return;
    }
    if (tooltip_ && tooltip_->Visible()) {
        ShowHoverTip();
        return;
    }
    SetTimer(surface_.Hwnd(), kTipTimer, kTipDelayMs, nullptr);
}

void MenuBar::ShowHoverTip()
{
    if (!tooltip_ || !on_ || !shown_ || hover_ < 0 || size_t(hover_) >= items_.size()) {
        HideHoverTip();
        return;
    }
    const std::wstring text = HoverTipTextFor(size_t(hover_));
    if (text.empty()) {
        HideHoverTip();
        return;
    }
    hoverTipText_ = text;
    hoverTipItem_ = hover_;
    const float wDip =
        dwrite_ ?
            std::clamp(std::ceil(MeasureUiText(dwrite_.get(), text, kTipFontPx * scale_, DWRITE_FONT_WEIGHT_NORMAL) / scale_) + 2 * kTipPadX, 40.f, 340.f) :
            120.f;
    const float hDip = std::max(kTipMinH, std::ceil(kTipFontPx * 1.4f) + 2 * kTipPadY);
    hoverTipSize_ = D2D1::SizeF(wDip, hDip);
    const RECT anchor = EntryRect(items_[size_t(hover_)].key);
    const int tipW = std::max(1, int(std::lround(wDip * scale_)));
    const int tipH = std::max(1, int(std::lround(hDip * scale_)));
    const int cx = (anchor.left + anchor.right) / 2;
    const int gap = std::max(4, int(std::lround(4 * scale_)));
    int left = std::clamp(cx - tipW / 2, int(rect_.left + 4), std::max(int(rect_.left + 4), int(rect_.right - tipW - 4)));
    int top = rect_.bottom + gap;
    tooltip_->Show(RECT{left, top, left + tipW, top + tipH}, false, POINT{cx, anchor.bottom}, false, true);
    tooltip_->Invalidate();
}

void MenuBar::HideHoverTip()
{
    KillTimer(surface_.Hwnd(), kTipTimer);
    hoverTipItem_ = -1;
    hoverTipText_.clear();
    if (tooltip_ && tooltip_->Visible())
        tooltip_->Hide(false);
}

void MenuBar::UpdateHoverTip()
{
    if (hoverTipItem_ < 0 || !tooltip_ || !tooltip_->Visible())
        return;
    if (hover_ < 0 || HoverTipTextFor(size_t(hover_)).empty()) {
        HideHoverTip();
        return;
    }
    ShowHoverTip();
}

void MenuBar::PaintEntry(Canvas& c, const Item& it, D2D1_COLOR_F ink)
{
    const float mid = kHeight / 2, cx = (it.left + it.right) / 2;
    const D2D1_RECT_F all = D2D1::RectF(it.left, 0, it.right, kHeight), glyph = D2D1::RectF(cx - 9, mid - 9, cx + 9, mid + 9);
    D2D1_COLOR_F faint = ink;
    faint.a *= 0.45f;
    if (it.key.starts_with(L"#app:"))
        PaintApp(c, std::stoul(it.key.substr(5)), cx, mid);
    else if (it.key == L"#atrium") // where macOS has its apple: the name, in bold
        c.Text(L"Atrium", all, kTextPx, ink, DWRITE_FONT_WEIGHT_SEMI_BOLD, 1);
    else if (it.key == L"#settings")
        c.Text(Tr(L"Settings"), all, kTextPx, ink, DWRITE_FONT_WEIGHT_NORMAL, 1);
    else if (it.key == L"#files")
        c.Text(Tr(L"Files"), all, kTextPx, ink, DWRITE_FONT_WEIGHT_NORMAL, 1);
    else if (it.key == L"#clock")
        c.Text(clock_, all, kTextPx, ink, DWRITE_FONT_WEIGHT_NORMAL, 1);
    else if (it.key == L"#ime")
        c.ImeGlyph(ime_, all, kTextPx, ink, DWRITE_FONT_WEIGHT_MEDIUM);
    else if (it.key == L"#bluetooth")
        c.Glyph(L"\uE702", glyph, kGlyphPx, btOn_ ? ink : faint);
    else if (it.key == L"#weather") {
        const float l = it.left + kTitlePad;
        PaintWeatherSymbol(c, weather_.code, weather_.day, l + 9, mid, 16, ink);
        c.Text(Degrees(weather_.temp), D2D1::RectF(l + 22, 0, it.right, kHeight), kTextPx, ink);
    } else if (it.key == L"#network") {
        if (status_.airplane)
            c.Glyph(L"\uE709", glyph, kGlyphPx, ink);
        else if (status_.connected && !status_.wifi)
            c.Glyph(L"\uE839", glyph, kGlyphPx, ink);
        else {
            c.WifiFan(cx, mid, kFanR, status_.connected ? WifiSteps(status_.signal) : 0, ink);
        }
    } else if (it.key == L"#battery") {
        // As macOS with its percentage shown: "68%", then the symbol.
        const float right = it.right - kTitlePad + 2;
        c.Battery(D2D1::RectF(right - kBatteryW, mid - kBatteryW / 4, right, mid + kBatteryW / 4), status_.batteryPercent, status_.charging, ink);
        c.Text(Percent(status_), D2D1::RectF(it.left, 0, right - kBatteryW - 5, kHeight), kPercentPx, ink, DWRITE_FONT_WEIGHT_MEDIUM, 2);
    } else if (it.key == L"#tray") { // the bar's tray entry, pointing down to its panel
        c.Glyph(L"\uE70D", glyph, kGlyphPx - 2, ink);
    } else if (it.key == L"#nowplaying") { // the bar's five bars (BarExtrasPainter::DrawMusic), in the menu bar's ink
        const float side = 16, bar = side * 0.11f, gap = side * 0.0925f;
        float x = cx - (float(MusicBars::kCount) * bar + float(MusicBars::kCount - 1) * gap) / 2;
        for (size_t i = 0; i < MusicBars::kCount; ++i, x += bar + gap) {
            const float h = std::max(bar, side * musicBars_.Height(i));
            c.Fill(D2D1::RectF(x, mid - h / 2, x + bar, mid + h / 2), bar / 2, ink);
        }
    } else if (it.key == L"#spotlight") { // a magnifier, as macOS's
        c.Glyph(L"\uE721", glyph, kGlyphPx - 1, ink);
    } else if (it.key == L"#control") { // the control centre's two switches: light outlines, as macOS's
        const float l = cx - 7, r = cx + 7;
        c.Stroke(D2D1::RectF(l, mid - 5.6f, r, mid - 0.9f), 2.35f, ink, 1.1f);
        c.Stroke(D2D1::RectF(l, mid + 0.9f, r, mid + 5.6f), 2.35f, ink, 1.1f);
        c.Circle(l + 2.35f, mid - 3.25f, 1.5f, ink);
        c.Circle(r - 2.35f, mid + 3.25f, 1.5f, ink);
    }
}

bool MenuBar::Message(UINT m, WPARAM w, LPARAM l, LRESULT& result)
{
    if (m == AppBarNotice() && AppBarNotice()) {
        if (w == ABN_POSCHANGED) {
            switch (DecideMenuBarPosChanged(on_, appBar_)) {
            case MenuBarPosChangedAction::RemoveAppBar:
                appBarRemovePending_ = true;
                appBarRemoveRetries_ = 0;
                UpdateAppBar(false);
                break;
            case MenuBarPosChangedAction::RePlace:
                Place();
                GuardStacking();
                break;
            case MenuBarPosChangedAction::Ignore: break;
            }
        } else if (w == ABN_FULLSCREENAPP) {
            fullScreen_ = l != 0;
            UpdateShown();
        }
        return true;
    }
    if (m == WM_SYSCOMMAND && (w & 0xFFF0) == SC_MINIMIZE) {
        result = 0;
        return true;
    }
    // Windows' light or dark mode changed: the system style turns with it.
    if (m == WM_SETTINGCHANGE && style_ == MenuBarStyle::System && l && wcscmp(reinterpret_cast<const wchar_t*>(l), L"ImmersiveColorSet") == 0) {
        if (const bool light = SystemUsesLight(); light != systemLight_) {
            systemLight_ = light;
            if (on_)
                ApplyBackdrop(), surface_.Invalidate();
        }
        return false;
    }
    if (m == WeatherNotice() && WeatherNotice()) {
        WeatherChanged();
        return true;
    }
    if (m == IconsNotice() && IconsNotice()) {
        const std::unique_ptr<std::vector<IconImage>> icons = TakePosted<std::vector<IconImage>>(l);
        if (w == iconGen_ && icons->size() == apps_.size()) {
            appIcons_ = std::move(*icons);
            if (on_)
                surface_.Invalidate();
        }
        return true;
    }
    if (m == RadioNotice() && RadioNotice()) {
        if (btPresent_ != (w != 0) || btOn_ != (l != 0)) {
            btPresent_ = w != 0, btOn_ = l != 0;
            if (on_) {
                Layout();
                surface_.Invalidate();
            }
        }
        return true;
    }
    switch (m) {
    case WM_TIMER: return TimerMessage(w);
    case WM_DISPLAYCHANGE:
    case WM_DPICHANGED:
        RefreshDisplays(); // off, it holds no room: a display change at logon must not reserve one
        result = 0;
        return true;
    default: return MouseMessage(m, POINT{GET_X_LPARAM(l), GET_Y_LPARAM(l)});
    }
}

bool MenuBar::TimerMessage(WPARAM w)
{
    if (w == kClockTimer) {
        if (!on_)
            return true;
        HWND tray = ShellTaskbar();
        DWORD pid = 0;
        if (tray)
            GetWindowThreadProcessId(tray, &pid);
        const bool shellChanged = appBar_ && tray && (tray != appBarShellTray_ || pid != appBarShellPid_);
        if (monitor_ && (appBarNeedsReRegister_ || shellChanged))
            UpdateAppBar(true, true);
        if (std::wstring now = Clock(); now != clock_) {
            clock_ = std::move(now);
            Layout();
            surface_.Invalidate();
        }
        UpdateShown();
        GuardStacking();
        return true;
    }
    if (w == kPointerTimer) {
        if (on_)
            WatchPointer();
        return true;
    }
    if (w == kTipTimer) {
        KillTimer(surface_.Hwnd(), kTipTimer);
        ShowHoverTip();
        return true;
    }
    if (w == kRemoveRetryTimer) {
        if (!on_ && (appBar_ || appBarRemovePending_))
            UpdateAppBar(false);
        else
            KillTimer(surface_.Hwnd(), kRemoveRetryTimer);
        return true;
    }
    return false;
}

bool MenuBar::MouseMessage(UINT m, POINT pt)
{
    switch (m) {
    case WM_MOUSEMOVE: {
        if (!tracking_) {
            TRACKMOUSEEVENT tme{sizeof(tme), TME_LEAVE, surface_.Hwnd(), 0};
            tracking_ = TrackMouseEvent(&tme) != FALSE;
        }
        if (const int i = ItemAt(pt); i != hover_) {
            hover_ = i;
            surface_.Invalidate();
            ArmHoverTip();
            if (onTrayHover) {
                if (i >= 0 && items_[size_t(i)].key.starts_with(L"#app:")) {
                    const size_t slot = std::stoul(items_[size_t(i)].key.substr(5));
                    if (const auto tray = TrayForSlot(slot))
                        onTrayHover(tray.get(), EntryRect(items_[size_t(i)].key));
                    else
                        onTrayHover(nullptr, {});
                } else {
                    onTrayHover(nullptr, {});
                }
            }
        }
        return true;
    }
    case WM_MOUSELEAVE:
        tracking_ = false;
        HideHoverTip();
        if (onTrayHover)
            onTrayHover(nullptr, {});
        if (pressed_ >= 0 || hover_ >= 0)
            pressed_ = hover_ = -1, surface_.Invalidate();
        return true;
    case WM_LBUTTONDOWN: {
        HideHoverTip();
        const int i = ItemAt(pt);
        if (i >= 0) {
            pressed_ = i;
            surface_.Invalidate();
        }
        return true;
    }
    case WM_LBUTTONUP: {
        const int i = ItemAt(pt);
        const bool same = i >= 0 && i == pressed_;
        pressed_ = -1;
        surface_.Invalidate();
        if (same)
            Press(i);
        return true;
    }
    case WM_RBUTTONDOWN: HideHoverTip(); return true;
    case WM_RBUTTONUP: { // a kept app's tray icon: its own menu, as in the tray
        const int i = ItemAt(pt);
        if (i >= 0 && items_[size_t(i)].key.starts_with(L"#app:"))
            if (const auto tray = TrayForSlot(std::stoul(items_[size_t(i)].key.substr(5))); tray && onTrayClick)
                onTrayClick(*tray, EntryRect(items_[size_t(i)].key), true);
        return true;
    }
    default: return false;
    }
}

// A right-hand entry: its panel opens below it.
void MenuBar::Press(int index)
{
    const std::wstring key = items_[size_t(index)].key;
    const RECT anchor = EntryRect(key);
    if (key.starts_with(L"#app:")) { // its tray icon's click when it has one, as in the tray; else the app
        const size_t slot = std::stoul(key.substr(5));
        if (const auto tray = TrayForSlot(slot); tray && onTrayClick) {
            onTrayClick(*tray, anchor, false);
            return;
        }
        const size_t appIdx = slot < appSlots_.size() ? appSlots_[slot].appIndex : slot;
        if (appIdx < apps_.size() && onApp)
            onApp(apps_[appIdx]);
    } else if (key == L"#atrium" && onAtrium)
        onAtrium();
    else if (key == L"#settings" && onSettings)
        onSettings();
    else if (key == L"#files" && onFiles)
        onFiles();
    else if (key == L"#clock" && onClock)
        onClock(anchor, rect_);
    else if (key == L"#network" && onWifi)
        onWifi(anchor, rect_);
    else if (key == L"#bluetooth" && onBluetooth)
        onBluetooth(anchor, rect_);
    else if (key == L"#control" && onControl)
        onControl(anchor, rect_);
    else if (key == L"#tray" && onTray)
        onTray(anchor, rect_);
    else if (key == L"#nowplaying" && onNowPlaying)
        onNowPlaying(anchor, rect_);
    else if (key == L"#spotlight" && onSpotlight)
        onSpotlight();
    else if (key == L"#weather" && onWeather)
        onWeather(anchor, rect_);
    else if (key == L"#ime" && onIme)
        onIme();
}

} // namespace atrium
