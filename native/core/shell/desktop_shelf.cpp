#include "shell/desktop_shelf.h"

#include "shell/shell_icon.h"

#include <objbase.h>
#include <shlobj.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cwctype>
#include <map>
#include <unordered_map>

namespace atrium {

namespace {

constexpr auto kLookMs = std::chrono::milliseconds(3000); // fallback when directory change watches fail
constexpr DWORD kDirSettleMs = 250;

std::mutex g_wakeMutex;
std::unordered_map<const DesktopShelf*, HANDLE> g_wakeEvents;

HANDLE AcquireShelfWake(const DesktopShelf* self)
{
    std::lock_guard g(g_wakeMutex);
    HANDLE& h = g_wakeEvents[self];
    if (!h)
        h = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    return h;
}

void SignalShelfWake(const DesktopShelf* self)
{
    std::lock_guard g(g_wakeMutex);
    if (const auto it = g_wakeEvents.find(self); it != g_wakeEvents.end() && it->second)
        SetEvent(it->second);
}

void ReleaseShelfWake(const DesktopShelf* self)
{
    HANDLE h = nullptr;
    {
        std::lock_guard g(g_wakeMutex);
        if (const auto it = g_wakeEvents.find(self); it != g_wakeEvents.end()) {
            h = it->second;
            g_wakeEvents.erase(it);
        }
    }
    if (h)
        CloseHandle(h);
}

DWORD WaitAndPumpSta(DWORD count, const HANDLE* handles, DWORD timeoutMs)
{
    auto pump = [] {
        MSG msg{};
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
    };
    pump();
    const ULONGLONG deadline = timeoutMs == INFINITE ? 0 : (GetTickCount64() + timeoutMs);
    for (;;) {
        DWORD waitMs = INFINITE;
        if (timeoutMs != INFINITE) {
            const ULONGLONG now = GetTickCount64();
            if (now >= deadline)
                return WAIT_TIMEOUT;
            waitMs = static_cast<DWORD>(deadline - now);
        }
        const DWORD r = MsgWaitForMultipleObjects(count, handles, FALSE, waitMs, QS_ALLINPUT);
        if (r != WAIT_OBJECT_0 + count)
            return r;
        pump();
    }
}

std::wstring Lower(std::wstring s)
{
    for (wchar_t& ch : s)
        ch = wchar_t(std::towlower(ch));
    return s;
}

std::wstring KnownFolder(REFKNOWNFOLDERID id)
{
    PWSTR path = nullptr;
    std::wstring out;
    if (SUCCEEDED(SHGetKnownFolderPath(id, KF_FLAG_DEFAULT, nullptr, &path)) && path)
        out = path;
    CoTaskMemFree(path);
    return out;
}

// The desktop's entries (both folders by default), by name as Explorer would show them: no hidden or
// system files (desktop.ini), earlier entries taking precedence for the same name.
std::vector<ShelfItem> EnumerateDirs(const std::vector<std::wstring>& dirs)
{
    std::vector<ShelfItem> out;
    std::map<std::wstring, bool> seen;
    for (const std::wstring& dir : dirs) {
        if (dir.empty())
            continue;
        WIN32_FIND_DATAW fd{};
        HANDLE h = FindFirstFileExW((dir + L"\\*").c_str(), FindExInfoBasic, &fd, FindExSearchNameMatch, nullptr, FIND_FIRST_EX_LARGE_FETCH);
        if (h == INVALID_HANDLE_VALUE)
            continue;
        do {
            const std::wstring name = fd.cFileName;
            if (name == L"." || name == L".." || (fd.dwFileAttributes & (FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM)))
                continue;
            const bool folder = (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
            ShelfItem it;
            it.path = dir + L"\\" + name;
            it.kind = ShelfKindOf(name, folder);
            it.name = name;
            const std::wstring lower = Lower(name);
            if (!folder && (lower.ends_with(L".lnk") || lower.ends_with(L".url")))
                it.name = name.substr(0, name.size() - 4);
            it.modified = (int64_t(fd.ftLastWriteTime.dwHighDateTime) << 32) | fd.ftLastWriteTime.dwLowDateTime;
            if (seen.emplace(Lower(it.name) + (folder ? L"/" : L""), true).second)
                out.push_back(std::move(it));
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
    std::ranges::sort(out, [](const ShelfItem& a, const ShelfItem& b) {
        return CompareStringEx(LOCALE_NAME_USER_DEFAULT, NORM_IGNORECASE | SORT_DIGITSASNUMBERS, a.name.c_str(), -1, b.name.c_str(), -1, nullptr, nullptr, 0) ==
               CSTR_LESS_THAN;
    });
    return out;
}

// The pins after the desktop's own, once each: an app by its AppsFolder name, a file while it is there.
void AppendPins(std::vector<ShelfItem>& out, const std::vector<ShelfPin>& pins)
{
    std::map<std::wstring, bool> seen;
    for (const ShelfItem& it : out)
        seen[Lower(it.path)] = true;
    for (const ShelfPin& pin : pins) {
        if (!seen.emplace(Lower(pin.path), true).second)
            continue;
        ShelfItem it;
        it.path = pin.path;
        it.pinned = true;
        const size_t slash = pin.path.find_last_of(L"\\/");
        const std::wstring file = slash == std::wstring::npos ? pin.path : pin.path.substr(slash + 1);
        if (Lower(pin.path).starts_with(L"shell:")) {
            it.kind = ShelfKind::App;
        } else {
            WIN32_FILE_ATTRIBUTE_DATA fa{};
            if (!GetFileAttributesExW(pin.path.c_str(), GetFileExInfoStandard, &fa))
                continue; // gone: shown again if it comes back
            const bool folder = (fa.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
            it.kind = ShelfKindOf(file, folder);
            it.modified = (int64_t(fa.ftLastWriteTime.dwHighDateTime) << 32) | fa.ftLastWriteTime.dwLowDateTime;
        }
        it.name = pin.name;
        if (it.name.empty()) {
            it.name = file;
            if (const std::wstring lower = Lower(file); lower.ends_with(L".lnk") || lower.ends_with(L".url"))
                it.name = file.substr(0, file.size() - 4);
        }
        out.push_back(std::move(it));
    }
}

bool SameEntries(const std::vector<ShelfItem>& a, const std::vector<ShelfItem>& b)
{
    return std::ranges::equal(a, b, [](const ShelfItem& x, const ShelfItem& y) { return x.path == y.path && x.modified == y.modified; });
}

} // namespace

ShelfKind ShelfKindOf(const std::wstring& name, bool folder)
{
    if (folder)
        return ShelfKind::Folder;
    const std::wstring lower = Lower(name);
    const size_t dot = lower.find_last_of(L'.');
    const std::wstring ext = dot == std::wstring::npos ? L"" : lower.substr(dot + 1);
    static constexpr std::array<const wchar_t*, 6> kApps{L"lnk", L"url", L"exe", L"appref-ms", L"website", L"msc"};
    static constexpr std::array<const wchar_t*, 14> kPictures{L"jpg",  L"jpeg", L"png",  L"gif", L"bmp", L"webp", L"heic",
                                                              L"heif", L"tif",  L"tiff", L"svg", L"ico", L"raw",  L"avif"};
    static constexpr std::array<const wchar_t*, 9> kArchives{L"zip", L"rar", L"7z", L"tar", L"gz", L"bz2", L"xz", L"iso", L"cab"};
    static constexpr std::array<const wchar_t*, 22> kDocuments{L"doc", L"docx",  L"xls",     L"xlsx", L"ppt",  L"pptx", L"pdf", L"txt",
                                                               L"md",  L"rtf",   L"csv",     L"wps",  L"et",   L"dps",  L"odt", L"ods",
                                                               L"odp", L"pages", L"numbers", L"key",  L"epub", L"xmind"};
    auto in = [&](const auto& list) { return std::ranges::any_of(list, [&](const wchar_t* e) { return ext == e; }); };
    if (in(kApps))
        return ShelfKind::App;
    if (in(kPictures))
        return ShelfKind::Picture;
    if (in(kArchives))
        return ShelfKind::Archive;
    if (in(kDocuments))
        return ShelfKind::Document;
    return ShelfKind::Other;
}

DesktopShelf::DesktopShelf(HWND notify, UINT msg, std::function<std::vector<std::wstring>()> dirsProvider)
    : notify_(notify),
      msg_(msg),
      dirsProvider_(std::move(dirsProvider))
{
    AcquireShelfWake(this);
    thread_ = std::thread([this] { Run(); });
}

DesktopShelf::~DesktopShelf()
{
    {
        std::lock_guard g(mu_);
        stop_ = true;
    }
    SignalShelfWake(this);
    if (thread_.joinable())
        thread_.join();
    ReleaseShelfWake(this);
}

void DesktopShelf::SetActive(bool on, int px)
{
    {
        std::lock_guard g(mu_);
        if (active_ == on && px_ == px)
            return;
        active_ = on;
        if (px_ != px) {
            px_ = px;
            items_.clear(); // the icons again, at the new size
            read_ = false;
        }
    }
    SignalShelfWake(this);
}

void DesktopShelf::SetPins(std::vector<ShelfPin> pins)
{
    {
        std::lock_guard g(mu_);
        if (pins == pins_)
            return;
        pins_ = std::move(pins);
        pinsChanged_ = true;
    }
    SignalShelfWake(this);
}

std::vector<ShelfItem> DesktopShelf::Latest() const
{
    std::lock_guard g(mu_);
    return items_;
}

bool DesktopShelf::Read() const
{
    std::lock_guard g(mu_);
    return read_;
}

// Each item's icon, read here (the ones of an unchanged item kept from the last reading), shown as they come.
void DesktopShelf::ReadIcons(std::vector<ShelfItem>& now, int px, std::map<std::wstring, std::shared_ptr<const IconImage>>& icons)
{
    auto key = [px](const ShelfItem& it) { return it.path + L"|" + std::to_wstring(it.modified) + L"|" + std::to_wstring(px); };
    for (ShelfItem& it : now)
        if (auto found = icons.find(key(it)); found != icons.end())
            it.icon = found->second;
    {
        std::lock_guard g(mu_);
        items_ = now; // the names first: the widget lays itself out
        read_ = true;
    }
    PostMessageW(notify_, msg_, 0, 0);
    std::map<std::wstring, std::shared_ptr<const IconImage>> kept;
    for (size_t i = 0; i < now.size(); ++i) {
        ShelfItem& it = now[i];
        const bool missing = !it.icon;
        if (missing) {
            IconImage image;
            if (LoadShellImage(it.path, px, image, it.kind == ShelfKind::Picture))
                it.icon = std::make_shared<const IconImage>(std::move(image));
        }
        if (it.icon)
            kept[key(it)] = it.icon;
        {
            std::lock_guard g(mu_);
            if (stop_ || px_ != px)
                return;
            if (i < items_.size() && items_[i].path == it.path)
                items_[i].icon = it.icon;
        }
        if (missing && (i % 6 == 5 || i + 1 == now.size()))
            PostMessageW(notify_, msg_, 0, 0);
    }
    icons = std::move(kept);
}

namespace {

std::vector<std::wstring> DefaultDesktopDirs() { return {KnownFolder(FOLDERID_Desktop), KnownFolder(FOLDERID_PublicDesktop)}; }

} // namespace

void CloseShelfDirWatches(std::map<std::wstring, HANDLE>& dirWatches, const ShelfWatchOps& ops)
{
    const auto closeFn = ops.close ? ops.close : [](HANDLE h) { return FindCloseChangeNotification(h); };
    for (const auto& [dir, h] : dirWatches)
        closeFn(h);
    dirWatches.clear();
}

bool SyncShelfDirWatches(std::map<std::wstring, HANDLE>& dirWatches, const std::vector<std::wstring>& rawTargets, bool anyEmpty, const ShelfWatchOps& ops)
{
    const auto closeFn = ops.close ? ops.close : [](HANDLE h) { return FindCloseChangeNotification(h); };
    std::vector<std::wstring> targets;
    for (const std::wstring& dir : rawTargets) {
        if (dir.empty()) {
            anyEmpty = true;
            continue;
        }
        if (std::ranges::find(targets, dir) == targets.end())
            targets.push_back(dir);
    }
    for (auto it = dirWatches.begin(); it != dirWatches.end();) {
        if (std::ranges::find(targets, it->first) == targets.end()) {
            closeFn(it->second);
            it = dirWatches.erase(it);
        } else {
            ++it;
        }
    }
    constexpr DWORD kFilter = FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_DIR_NAME | FILE_NOTIFY_CHANGE_LAST_WRITE | FILE_NOTIFY_CHANGE_SIZE;
    for (const std::wstring& dir : targets) {
        if (dirWatches.contains(dir))
            continue;
        const HANDLE h = FindFirstChangeNotificationW(dir.c_str(), FALSE, kFilter);
        if (h != INVALID_HANDLE_VALUE)
            dirWatches.emplace(dir, h);
    }
    return !anyEmpty && !targets.empty() && std::ranges::all_of(targets, [&](const std::wstring& d) { return dirWatches.contains(d); });
}

void DrainShelfDirWatches(std::map<std::wstring, HANDLE>& dirWatches, const std::function<bool()>& shouldStop, const ShelfWatchOps& ops)
{
    const auto rearmFn = ops.rearm ? ops.rearm : [](HANDLE h) { return FindNextChangeNotification(h); };
    const auto closeFn = ops.close ? ops.close : [](HANDLE h) { return FindCloseChangeNotification(h); };
    for (auto it = dirWatches.begin(); it != dirWatches.end();) {
        bool erased = false;
        while (WaitForSingleObject(it->second, 0) == WAIT_OBJECT_0) {
            if (shouldStop && shouldStop())
                return;
            if (!rearmFn(it->second)) {
                closeFn(it->second);
                it = dirWatches.erase(it);
                erased = true;
                break;
            }
        }
        if (!erased)
            ++it;
    }
}

DWORD ShelfWaitTimeoutMs(bool allWatched, bool hasPins, size_t watchCount)
{
    return (!allWatched || hasPins || watchCount == 0) ? static_cast<DWORD>(kLookMs.count()) : INFINITE;
}

void DesktopShelf::Run()
{
    const HRESULT com = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    const HANDLE wakeEvent = AcquireShelfWake(this);
    std::map<std::wstring, std::shared_ptr<const IconImage>> icons; // by path, time and size: read once
    std::map<std::wstring, HANDLE> dirWatches;
    auto shouldStop = [this] {
        std::lock_guard g(mu_);
        return stop_;
    };
    for (;;) {
        int px = 0;
        bool active = false;
        std::vector<ShelfPin> pins;
        {
            std::lock_guard lock(mu_);
            if (stop_)
                break;
            active = active_;
            px = px_;
            pins = pins_;
            pinsChanged_ = false;
        }
        if (!active) {
            CloseShelfDirWatches(dirWatches);
            if (!wakeEvent || WaitAndPumpSta(1, &wakeEvent, INFINITE) == WAIT_FAILED)
                break;
            continue;
        }
        const std::vector<std::wstring> dirs = dirsProvider_ ? dirsProvider_() : DefaultDesktopDirs();
        const bool allDesktopsWatched = SyncShelfDirWatches(dirWatches, dirs);
        std::vector<ShelfItem> now = EnumerateDirs(dirs);
        AppendPins(now, pins);
        bool changed = false;
        {
            std::lock_guard g(mu_);
            if (stop_)
                break;
            changed = !read_ || !SameEntries(now, items_);
        }
        if (changed)
            ReadIcons(now, px, icons);
        {
            std::lock_guard g(mu_);
            if (stop_)
                break;
            if (!active_ || pinsChanged_)
                continue;
        }
        std::vector<HANDLE> waits;
        waits.reserve(1 + dirWatches.size());
        if (wakeEvent)
            waits.push_back(wakeEvent);
        for (const auto& [dir, dh] : dirWatches)
            waits.push_back(dh);
        if (waits.empty())
            break;
        const DWORD timeoutMs = ShelfWaitTimeoutMs(allDesktopsWatched, !pins.empty(), dirWatches.size());
        const DWORD r = WaitAndPumpSta(static_cast<DWORD>(waits.size()), waits.data(), timeoutMs);
        if (r == WAIT_FAILED)
            break;
        const size_t watchOffset = wakeEvent ? 1u : 0u;
        if (r >= WAIT_OBJECT_0 + watchOffset && r < WAIT_OBJECT_0 + waits.size()) {
            if (wakeEvent)
                WaitAndPumpSta(1, &wakeEvent, kDirSettleMs);
            DrainShelfDirWatches(dirWatches, shouldStop);
        }
    }
    CloseShelfDirWatches(dirWatches);
    if (SUCCEEDED(com))
        CoUninitialize();
}

} // namespace atrium
