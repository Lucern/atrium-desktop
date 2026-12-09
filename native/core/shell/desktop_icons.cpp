#include "shell/desktop_icons.h"

#include "log.h"

#include <exdisp.h>
#include <objbase.h>
#include <servprov.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <winrt/base.h>

#include <algorithm>
#include <climits>
#include <cmath>

namespace atrium {

namespace {

constexpr DWORD kRecheckMs = 5000; // an icon dragged under the bar
constexpr DWORD kSettleMs = 700;   // after a file comes to the desktop: Explorer places its icon first

bool Overlaps(const RECT& a, const RECT& b) { return a.left < b.right && b.left < a.right && a.top < b.bottom && b.top < a.bottom; }

LONG FloorDiv(LONG a, LONG b) { return a >= 0 ? a / b : -((-a + b - 1) / b); }

// The desktop's folder view, through the shell's own window list.
winrt::com_ptr<IFolderView2> DesktopView(HWND& listView)
{
    listView = nullptr;
    winrt::com_ptr<IShellWindows> windows;
    if (FAILED(CoCreateInstance(CLSID_ShellWindows, nullptr, CLSCTX_LOCAL_SERVER, IID_PPV_ARGS(windows.put()))) || !windows)
        return nullptr;
    VARIANT empty{};
    VariantInit(&empty);
    long hwnd = 0;
    winrt::com_ptr<IDispatch> disp;
    if (windows->FindWindowSW(&empty, &empty, SWC_DESKTOP, &hwnd, SWFO_NEEDDISPATCH, disp.put()) != S_OK || !disp)
        return nullptr;
    auto provider = disp.try_as<IServiceProvider>();
    winrt::com_ptr<IShellBrowser> browser;
    if (!provider || FAILED(provider->QueryService(SID_STopLevelBrowser, IID_PPV_ARGS(browser.put()))) || !browser)
        return nullptr;
    winrt::com_ptr<IShellView> view;
    if (FAILED(browser->QueryActiveShellView(view.put())) || !view)
        return nullptr;
    HWND defView = nullptr;
    if (FAILED(view->GetWindow(&defView)) || !defView)
        return nullptr;
    listView = FindWindowExW(defView, nullptr, L"SysListView32", nullptr);
    return listView ? view.try_as<IFolderView2>() : nullptr;
}

struct ScopedChildPidl {
    PITEMID_CHILD pidl = nullptr;
    ScopedChildPidl() = default;
    explicit ScopedChildPidl(PITEMID_CHILD p) : pidl(p) {}
    ScopedChildPidl(ScopedChildPidl&& o) noexcept : pidl(std::exchange(o.pidl, nullptr)) {}
    ScopedChildPidl& operator=(ScopedChildPidl&&) = delete;
    ScopedChildPidl(const ScopedChildPidl&) = delete;
    ScopedChildPidl& operator=(const ScopedChildPidl&) = delete;
    ~ScopedChildPidl() { CoTaskMemFree(pidl); }
};

} // namespace

RECT BarFootprint(BarEdge edge, const RECT& monitor, float scale, double height, double margin, bool autoWidth, double width)
{
    const EdgeFrame frame{edge, monitor};
    const float along = frame.Along(), across = frame.Across();
    const float deep = std::min(across, float((height + 2 * std::max(0.0, margin)) * scale));
    const float wide = autoWidth ? along : std::min(along, float(width * scale));
    const float x = (along - wide) / 2;
    return frame.ToArea(RECT{LONG(std::floor(x)), LONG(std::floor(across - deep)), LONG(std::ceil(x + wide)), LONG(std::ceil(across))});
}

bool InferIconGrid(const std::vector<POINT>& icons, SIZE spacing, const RECT& area, IconGrid& grid)
{
    if (spacing.cx <= 0 || spacing.cy <= 0)
        return false;
    LONG minX = LONG_MAX, minY = LONG_MAX;
    for (const POINT& p : icons)
        if (p.x >= area.left && p.x < area.right && p.y >= area.top && p.y < area.bottom)
            minX = std::min(minX, p.x), minY = std::min(minY, p.y);
    if (minX == LONG_MAX)
        return false;
    grid.spacing = spacing;
    grid.area = area;
    grid.origin = {minX - FloorDiv(minX - area.left, spacing.cx) * spacing.cx, minY - FloorDiv(minY - area.top, spacing.cy) * spacing.cy};
    return true;
}

std::vector<std::pair<size_t, POINT>> AvoidingPlaces(const std::vector<POINT>& icons, const IconGrid& grid, const RECT& blocked)
{
    std::vector<std::pair<size_t, POINT>> moves;
    const LONG sx = grid.spacing.cx, sy = grid.spacing.cy;
    if (sx <= 0 || sy <= 0)
        return moves;
    const LONG cols = std::max<LONG>(0, (grid.area.right - grid.origin.x) / sx), rows = std::max<LONG>(0, (grid.area.bottom - grid.origin.y) / sy);
    const LONG cells = cols * rows;
    if (cells <= 0)
        return moves;
    auto cellRect = [&](LONG cell) {
        const LONG c = cell / rows, r = cell % rows;
        return RECT{grid.origin.x + c * sx, grid.origin.y + r * sy, grid.origin.x + (c + 1) * sx, grid.origin.y + (r + 1) * sy};
    };
    auto isBlocked = [&](LONG cell) { return Overlaps(cellRect(cell), blocked); };

    // The icons on the grid, in the desktop's order (column by column).
    std::vector<std::pair<LONG, size_t>> order;
    for (size_t i = 0; i < icons.size(); ++i) {
        const LONG c = LONG(std::lround(double(icons[i].x - grid.origin.x) / sx)), r = LONG(std::lround(double(icons[i].y - grid.origin.y) / sy));
        if (c >= 0 && c < cols && r >= 0 && r < rows)
            order.emplace_back(c * rows + r, i);
    }
    std::ranges::stable_sort(order, {}, &std::pair<LONG, size_t>::first);
    const auto first = std::ranges::find_if(order, [&](const auto& o) { return isBlocked(o.first); });
    if (first == order.end())
        return moves;
    LONG taken = -1;
    for (auto it = first; it != order.end(); ++it) {
        LONG cell = std::max(it->first, taken + 1);
        while (cell < cells && isBlocked(cell))
            ++cell;
        if (cell >= cells)
            return {}; // no room for them all: moving some would put two in a cell
        taken = cell;
        if (cell != it->first) {
            const RECT r = cellRect(cell);
            moves.emplace_back(it->second, POINT{r.left, r.top});
        }
    }
    return moves;
}

DesktopIconAvoider::DesktopIconAvoider() : wake_(CreateEventW(nullptr, FALSE, FALSE, nullptr))
{
    thread_ = std::thread([this] { Run(); });
}

DesktopIconAvoider::~DesktopIconAvoider()
{
    {
        std::lock_guard g(mu_);
        stop_ = true;
    }
    SetEvent(wake_);
    thread_.join();
    CloseHandle(wake_);
}

void DesktopIconAvoider::Set(std::vector<RECT> blocked)
{
    {
        std::lock_guard g(mu_);
        blocked_ = std::move(blocked);
    }
    SetEvent(wake_);
}

void DesktopIconAvoider::Run()
{
    const HRESULT co = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    // A file coming to the user's or the public desktop gets an icon (perhaps under the bar).
    std::vector<HANDLE> waits{wake_};
    for (const KNOWNFOLDERID& id : {FOLDERID_Desktop, FOLDERID_PublicDesktop}) {
        PWSTR path = nullptr;
        if (SUCCEEDED(SHGetKnownFolderPath(id, KF_FLAG_DEFAULT, nullptr, &path))) {
            const HANDLE h = FindFirstChangeNotificationW(path, FALSE, FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_DIR_NAME);
            if (h != INVALID_HANDLE_VALUE)
                waits.push_back(h);
        }
        CoTaskMemFree(path);
    }
    std::vector<RECT> blocked;
    for (;;) {
        const DWORD r = WaitForMultipleObjects(DWORD(waits.size()), waits.data(), FALSE, blocked.empty() ? INFINITE : kRecheckMs);
        if (r > WAIT_OBJECT_0 && r < WAIT_OBJECT_0 + waits.size()) {
            FindNextChangeNotification(waits[r - WAIT_OBJECT_0]);
            WaitForSingleObject(wake_, kSettleMs); // or less: a Set, the end, look now
        }
        {
            std::lock_guard g(mu_);
            if (stop_)
                break;
            blocked = blocked_;
        }
        if (!blocked.empty())
            Pass(blocked);
    }
    for (size_t i = 1; i < waits.size(); ++i)
        FindCloseChangeNotification(waits[i]);
    if (SUCCEEDED(co))
        CoUninitialize();
}

void DesktopIconAvoider::Pass(const std::vector<RECT>& blocked)
{
    HWND listView = nullptr;
    const auto view = DesktopView(listView);
    if (!view)
        return;
    DWORD flags = 0;
    if (SUCCEEDED(view->GetCurrentFolderFlags(&flags)) && (flags & FWF_AUTOARRANGE)) {
        if (!std::exchange(arrangeLogged_, true))
            Log(L"desktop icons: auto arrange is on, the desktop places them itself");
        return;
    }
    arrangeLogged_ = false;
    POINT spacing{};
    if (FAILED(view->GetSpacing(&spacing)) || spacing.x <= 0 || spacing.y <= 0)
        return;
    winrt::com_ptr<IEnumIDList> items;
    if (FAILED(view->Items(SVGIO_ALLVIEW, IID_PPV_ARGS(items.put()))) || !items)
        return;
    // The view's positions are its window's client coordinates.
    POINT client{};
    ClientToScreen(listView, &client);
    std::vector<ScopedChildPidl> pidls;
    std::vector<POINT> places;
    for (PITEMID_CHILD child = nullptr; items->Next(1, &child, nullptr) == S_OK; child = nullptr) {
        POINT p{};
        ScopedChildPidl owned(child);
        if (FAILED(view->GetItemPosition(child, &p)))
            continue;
        places.push_back({p.x + client.x, p.y + client.y});
        pidls.push_back(std::move(owned));
    }
    std::vector<PCUITEMID_CHILD> moved;
    std::vector<POINT> to;
    for (const RECT& strip : blocked) {
        MONITORINFO mi{sizeof(mi)};
        if (!GetMonitorInfoW(MonitorFromRect(&strip, MONITOR_DEFAULTTONEAREST), &mi))
            continue;
        IconGrid grid;
        if (!InferIconGrid(places, SIZE{spacing.x, spacing.y}, mi.rcWork, grid))
            continue;
        for (const auto& [i, place] : AvoidingPlaces(places, grid, strip)) {
            moved.push_back(pidls[i].pidl);
            to.push_back({place.x - client.x, place.y - client.y});
            places[i] = place;
        }
    }
    if (moved.empty())
        return;
    const HRESULT hr = view->SelectAndPositionItems(UINT(moved.size()), moved.data(), to.data(), SVSI_POSITIONITEM);
    if (movedLogged_ < 20) {
        ++movedLogged_;
        Log(L"desktop icons: %zu moved clear of the bar (0x%08X)", moved.size(), unsigned(hr));
    }
}

} // namespace atrium
