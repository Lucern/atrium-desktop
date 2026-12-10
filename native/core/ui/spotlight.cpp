#include "ui/spotlight.h"

#include "clock.h"
#include "localization.h"
#include "log.h"
#include "shell/keyboard_hook.h"
#include "shell/shell_icon.h"
#include "shell/shell_launch.h"
#include "shell/shell_taskbar.h"
#include "shell/system_search.h"

#include <imm.h>
#include <shlobj.h>
#include <windowsx.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <memory>

namespace atrium {

namespace {

// The field and the rows (DIP), after macOS's Spotlight.
constexpr float kW = 680, kFieldH = 56, kFieldText = 22, kGlyphX = 20, kTextX = 54;
constexpr float kRowH = 38, kHeaderH = 26, kListPad = 6, kMaxList = 440, kIcon = 24, kRowInset = 8;
constexpr float kFromTop = 0.2f; // of the work area, where the field sits
constexpr UINT kQueryDelayMs = 40; // the files are asked once the typing pauses this long
constexpr size_t kFilesMax = 60;
constexpr size_t kMaxApps = 7, kMaxSettings = 4, kMaxFolders = 4, kMaxFiles = 10;
constexpr size_t kScopedApps = 80, kScopedSettings = 60, kScopedFolders = 12, kScopedFiles = 48; // one kind asked for
constexpr float kScopeR = 15, kScopeStep = 36, kAnswerText = 17;
// The buttons at the field's end, after macOS's: apps, files, settings.
constexpr std::array<const wchar_t*, 3> kScopeGlyphs{L"\uF0E2", L"\uE8B7", L"\uE713"}; // AllApps, Folder, Settings
constexpr std::array<const wchar_t*, 3> kScopeHints{L"Search Apps", L"Search Files", L"Search Settings"};
constexpr size_t kMaxQuery = 200;

D2D1_COLOR_F Alpha(D2D1_COLOR_F c, float a) { return D2D1::ColorF(c.r, c.g, c.b, c.a * a); }

bool StartsWith(const std::wstring& name, const std::wstring& query)
{
    return !query.empty() && CompareStringEx(LOCALE_NAME_USER_DEFAULT, NORM_IGNORECASE, name.c_str(), int(std::min(name.size(), query.size())), query.c_str(),
                                             int(query.size()), nullptr, nullptr, 0) == CSTR_EQUAL;
}

// File Explorer's search for the same words: search-ms:query=<words>, its reserved characters escaped.
std::wstring ExplorerSearch(const std::wstring& query)
{
    std::wstring out = L"search-ms:query=";
    for (const wchar_t ch : query) {
        if (ch < 0x80 && !iswalnum(ch) && ch != L'-' && ch != L'_' && ch != L'.' && ch != L'~') {
            wchar_t esc[4];
            swprintf_s(esc, L"%%%02X", unsigned(ch));
            out += esc;
        } else {
            out += ch;
        }
    }
    return out;
}

// A folder as a person reads it: the shell's own name for the folders it knows (文档, 下载) and the
// profile left out, the middle of a deep path folded away: "文档 › Codex › … › refs".
std::wstring FriendlyFolder(const std::wstring& folder)
{
    static constexpr size_t kMaxFriendlyFolders = 256;
    static std::map<std::wstring, std::wstring> shown; // the shell's name for each folder asked (UI thread)
    auto name = [](const std::wstring& path) {
        if (const auto it = shown.find(path); it != shown.end())
            return it->second;
        if (shown.size() >= kMaxFriendlyFolders)
            shown.clear();
        SHFILEINFOW info{};
        std::wstring label = SHGetFileInfoW(path.c_str(), 0, &info, sizeof(info), SHGFI_DISPLAYNAME) && *info.szDisplayName ?
                                 info.szDisplayName :
                                 path.substr(path.find_last_of(L'\\') + 1);
        return shown.emplace(path, std::move(label)).first->second;
    };
    wchar_t profile[MAX_PATH] = {};
    DWORD n = MAX_PATH;
    std::wstring base;
    if (GetEnvironmentVariableW(L"USERPROFILE", profile, n) && folder.size() > wcslen(profile) && _wcsnicmp(folder.c_str(), profile, wcslen(profile)) == 0 &&
        folder[wcslen(profile)] == L'\\')
        base = profile;
    std::vector<std::wstring> parts;
    size_t at = base.empty() ? 0 : base.size() + 1;
    std::wstring sofar = base;
    while (at < folder.size()) {
        const size_t next = std::min(folder.find(L'\\', at), folder.size());
        sofar = sofar.empty() ? folder.substr(0, next) : sofar + L"\\" + folder.substr(at, next - at);
        parts.push_back(parts.empty() && !base.empty() ? name(sofar) : folder.substr(at, next - at));
        at = next + 1;
    }
    if (parts.size() > 4)
        parts.erase(parts.begin() + 2, parts.end() - 1), parts.insert(parts.end() - 1, L"…");
    std::wstring out;
    for (const std::wstring& p : parts)
        out += (out.empty() ? L"" : L" › ") + p;
    return out;
}

// A path's name and the folder it is in.
std::pair<std::wstring, std::wstring> SplitPath(const std::wstring& path)
{
    const size_t slash = path.find_last_of(L'\\');
    if (slash == std::wstring::npos)
        return {path, {}};
    return {path.substr(slash + 1), path.substr(0, slash == 2 ? 3 : slash)}; // "C:\\" keeps its slash
}

void Reveal(const std::wstring& path)
{
    PIDLIST_ABSOLUTE item = nullptr;
    if (SUCCEEDED(SHParseDisplayName(path.c_str(), nullptr, &item, 0, nullptr)) && item) {
        SHOpenFolderAndSelectItems(item, 0, nullptr, 0);
        CoTaskMemFree(item);
    }
}

} // namespace

Spotlight::Spotlight(HINSTANCE instance, AppCatalog& catalog) : surface_(instance, L"Atrium Spotlight", true), catalog_(catalog)
{
    surface_.SetMaterial(MaterialSurface::Spotlight);
    surface_.paint = [this](Canvas& c) { Paint(c); };
    surface_.message = [this](UINT m, WPARAM w, LPARAM l, LRESULT& r) { return Message(m, w, l, r); };
    surface_.onDismiss = [this] { Close(); };
    iconThread_ = std::thread([this] { IconWorker(); });
}

Spotlight::~Spotlight()
{
    if (mouseWatcherToken_ > 0)
        KeyboardHook::Instance().RemoveMouseDownWatcher(std::exchange(mouseWatcherToken_, 0));
    {
        std::lock_guard g(iconMu_);
        iconStop_ = true;
        iconJobs_.clear();
        iconResults_.clear();
        revealJobs_.clear();
    }
    iconCv_.notify_all();
    if (iconThread_.joinable())
        iconThread_.join();
}

void Spotlight::Toggle(RECT work, HWND previous)
{
    if (Visible() && !closing_)
        Close();
    else
        Open(work, previous);
}

void Spotlight::Open(RECT work, HWND previous)
{
    KillTimer(surface_.Hwnd(), kCloseTimer);
    closing_ = false;
    previous_ = previous;
    query_.clear();
    composition_.clear();
    scope_ = Scope::All;
    answers_.clear();
    apps_.clear();
    files_.clear();
    results_.clear();
    rows_.clear();
    sel_ = hover_ = -1;
    scroll_ = 0;
    fileQuery_ = 0;
    const float s = PopupScale(work);
    w_ = kW;
    maxH_ = kFieldH + 2 * kListPad + kMaxList;
    shownH_ = kFieldH;
    iconPx_ = int(std::lround(kIcon * s));
    const LONG cx = (work.left + work.right) / 2, halfW = std::lround(w_ * s / 2);
    const LONG top = work.top + LONG(float(work.bottom - work.top) * kFromTop);
    const RECT rect{cx - halfW, top, cx + halfW, top + std::lround(maxH_ * s)};
    surface_.SetRadius(std::max(radius_, 18.f));
    Publish();
    surface_.Show(rect, true, POINT{cx, top + std::lround(kFieldH * s / 2)});
    // From the shortcut the keys belong to the app in front: borrow its input to take them.
    if (const HWND fg = GetForegroundWindow(); fg != surface_.Hwnd()) {
        ForegroundAttach attach(fg);
        SetForegroundWindow(surface_.Hwnd());
        SetFocus(surface_.Hwnd());
    }
    opened_ = true;
    if (mouseWatcherToken_ <= 0)
        mouseWatcherToken_ = KeyboardHook::Instance().AddMouseDownWatcher(surface_.Hwnd(), kOutsideClickMsg);
    if (const UINT blink = GetCaretBlinkTime(); blink != INFINITE)
        SetTimer(surface_.Hwnd(), kCaretTimer, std::max(1u, blink), nullptr);
    lastPaint_ = ClockMs();
    PlaceIme();
    catalog_.Refresh();
    if (!fileSearch_) {
        fileSearch_ = std::make_unique<filesearch::FileSearch>(surface_.Hwnd(), kFilesMsg);
        fileSearch_->Start();
    }
}

void Spotlight::Close()
{
    if (!surface_.Visible() || closing_)
        return;
    closing_ = true;
    lastClosed_ = GetTickCount64();
    if (mouseWatcherToken_ > 0)
        KeyboardHook::Instance().RemoveMouseDownWatcher(std::exchange(mouseWatcherToken_, 0));
    KillTimer(surface_.Hwnd(), kCaretTimer);
    KillTimer(surface_.Hwnd(), kQueryTimer);
    composition_.clear();
    fileQuery_ = 0; // a late answer is dropped
    surface_.Hide(true);
    SetTimer(surface_.Hwnd(), kCloseTimer, 260, nullptr);
}

void Spotlight::Finish()
{
    KillTimer(surface_.Hwnd(), kCloseTimer);
    closing_ = false;
    catalog_.SetVisibleIcons(VisibleIconsOwner::Spotlight, {});
    if (previous_ && IsWindow(previous_)) {
        const HWND fg = GetForegroundWindow();
        if (!fg || fg == surface_.Hwnd())
            SetForegroundWindow(previous_);
    }
    previous_ = nullptr;
}

void Spotlight::Refresh()
{
    if (!Visible() || closing_)
        return;
    if (!query_.empty())
        Search(); // the catalog's matches again (a list that came late)
    surface_.Invalidate();
}

// ---- Searching ----

void Spotlight::SetQuery(std::wstring query)
{
    if (query.size() > kMaxQuery)
        query.resize(kMaxQuery);
    if (query == query_)
        return;
    query_ = std::move(query);
    scroll_ = 0;
    sel_ = -1;
    files_.clear();
    fileQuery_ = 0;
    Search();
    KillTimer(surface_.Hwnd(), kQueryTimer);
    if (fileSearch_ && !query_.empty())
        SetTimer(surface_.Hwnd(), kQueryTimer, kQueryDelayMs, nullptr);
    surface_.Invalidate();
    PlaceIme();
}

void Spotlight::Search()
{
    apps_.clear();
    answers_ = scope_ == Scope::All ? quick::Answers(query_) : std::vector<quick::Answer>{};
    // With nothing typed, the apps or the settings asked for are all listed, by name.
    const bool listAll = query_.empty() && (scope_ == Scope::Apps || scope_ == Scope::Settings);
    if (!query_.empty() || listAll) {
        const AppCatalog::PreparedQuery q = AppCatalog::PrepareQuery(query_);
        std::vector<CatalogApp> found;
        for (const CatalogApp& a : catalog_.StartApps())
            if (listAll ? a.searchOnly == (scope_ == Scope::Settings) : AppCatalog::MatchesPrepared(a, q))
                found.push_back(a);
        if (listAll)
            std::ranges::sort(found, [](const CatalogApp& a, const CatalogApp& b) {
                return CompareStringEx(LOCALE_NAME_USER_DEFAULT, LINGUISTIC_IGNORECASE, a.name.c_str(), -1, b.name.c_str(), -1, nullptr, nullptr, 0) ==
                       CSTR_LESS_THAN;
            });
        std::ranges::stable_partition(found, [&](const CatalogApp& a) { return StartsWith(a.name, query_); });
        DeduplicateSystemSearchResults(found);
        for (CatalogApp& a : found)
            apps_.push_back({a.searchOnly ? Kind::Setting : Kind::App, a.name, {}, std::move(a), {}});
    }
    BuildRows();
}

void Spotlight::AskFiles()
{
    if (fileSearch_ && !query_.empty() && Visible() && ((scope_ == Scope::All && answers_.empty()) || scope_ == Scope::Files))
        fileQuery_ = fileSearch_->Query(query_, scope_ == Scope::Files ? 2 * kFilesMax : kFilesMax);
}

void Spotlight::OnFiles(uint32_t id)
{
    std::vector<filesearch::Result> found;
    if (!fileSearch_ || id != fileQuery_ || !fileSearch_->Take(id, found))
        return;
    // In the index's order: the names as typed first, the places people keep things before the rest.
    files_.clear();
    for (filesearch::Result& f : found) {
        auto [name, folder] = SplitPath(f.path);
        files_.push_back({f.folder ? Kind::Folder : Kind::File, std::move(name), FriendlyFolder(folder), {}, std::move(f.path)});
    }
    BuildRows();
    surface_.Invalidate();
}

std::wstring Spotlight::RowKey(int row) const
{
    if (row < 0 || row >= int(rows_.size()) || rows_[size_t(row)].header)
        return {};
    const Result& r = results_[size_t(rows_[size_t(row)].result)];
    return r.path.empty() ? r.app.id : r.path;
}

void Spotlight::AddSection(const wchar_t* title, const std::vector<const Result*>& list, size_t max, const Result* top)
{
    bool headed = false;
    size_t n = 0;
    for (const Result* r : list) {
        if (r == top)
            continue;
        if (n++ >= max)
            break;
        if (!headed)
            rows_.push_back({true, Tr(title), -1}), headed = true;
        results_.push_back(*r);
        rows_.push_back({false, {}, int(results_.size()) - 1});
    }
}

void Spotlight::BuildRows()
{
    const std::wstring wasKey = RowKey(sel_);
    results_.clear();
    rows_.clear();
    sel_ = -1;
    if (query_.empty() && apps_.empty())
        return;
    std::vector<const Result*> apps, settings, folders, files;
    for (const Result& r : apps_)
        if ((r.kind == Kind::Setting ? Scope::Settings : Scope::Apps) == scope_ || scope_ == Scope::All)
            (r.kind == Kind::Setting ? settings : apps).push_back(&r);
    if ((scope_ == Scope::All && answers_.empty()) || scope_ == Scope::Files) // a sum or a conversion is not a name
        for (const Result& r : files_)
            (r.kind == Kind::Folder ? folders : files).push_back(&r);
    AddAnswers();
    const bool all = scope_ == Scope::All;
    const Result* top = all ? TopHit(apps, settings) : nullptr;
    if (top) {
        rows_.push_back({true, Tr(L"Top Hit"), -1});
        results_.push_back(*top);
        rows_.push_back({false, {}, int(results_.size()) - 1});
    }
    AddSection(L"Applications", apps, all ? kMaxApps : kScopedApps, top);
    AddSection(L"System Settings", settings, all ? kMaxSettings : kScopedSettings, top);
    AddSection(L"Folders", folders, all ? kMaxFolders : kScopedFolders, top);
    AddSection(L"Documents", files, all ? kMaxFiles : kScopedFiles, top);
    // The rows that carry the file search on: only under files asked for by name.
    const bool filesAsked = (all && answers_.empty()) || scope_ == Scope::Files;
    if (query_.empty() || !filesAsked) {
        SelectFirst(wasKey);
        return;
    }
    results_.push_back({Kind::ShowAll, Tr(L"Search in File Explorer"), {}, {}, {}});
    rows_.push_back({false, {}, int(results_.size()) - 1});
    // Only the user's folders were searched: where every drive's files are turned on.
    if (fileSearch_ && fileSearch_->GetStatus().source == filesearch::Source::UserFolders) {
        results_.push_back({Kind::Enhance, Tr(L"Turn on enhanced search in Settings to search every drive"), {}, {}, {}});
        rows_.push_back({false, {}, int(results_.size()) - 1});
    }
    SelectFirst(wasKey);
}

// The answer first, as the calculator's on macOS: what was typed worked out.
void Spotlight::AddAnswers()
{
    for (const quick::Answer& a : answers_) {
        if (rows_.empty())
            rows_.push_back({true, Tr(quick::Calculate(query_) ? L"Calculator" : L"Conversion"), -1});
        results_.push_back({Kind::Answer, a.value, a.formula, {}, {}});
        rows_.push_back({false, {}, int(results_.size()) - 1});
    }
}

// The top hit: the best app, else a setting or a file or folder named as typed (the index's best).
const Spotlight::Result* Spotlight::TopHit(const std::vector<const Result*>& apps, const std::vector<const Result*>& settings) const
{
    if (!apps.empty())
        return apps.front();
    if (!settings.empty() && StartsWith(settings.front()->title, query_))
        return settings.front();
    if (!answers_.empty())
        return nullptr; // no file was asked for
    const auto named = std::ranges::find_if(files_, [&](const Result& r) { return StartsWith(r.title, query_); });
    return named == files_.end() ? nullptr : &*named;
}

void Spotlight::SelectFirst(const std::wstring& wasKey)
{
    // The row that was picked stays picked; else the first result.
    for (int i = 0; i < int(rows_.size()) && !wasKey.empty() && sel_ < 0; ++i)
        if (RowKey(i) == wasKey)
            sel_ = i;
    for (int i = 0; i < int(rows_.size()) && sel_ < 0; ++i)
        if (!rows_[size_t(i)].header)
            sel_ = i;
}

// ---- Opening ----

void Spotlight::OpenRow(int row, bool reveal)
{
    if (row < 0 || row >= int(rows_.size()) || rows_[size_t(row)].header)
        return;
    const Result r = results_[size_t(rows_[size_t(row)].result)];
    previous_ = nullptr; // what opens takes the focus
    AllowSetForegroundWindow(ASFW_ANY);
    switch (r.kind) {
    case Kind::App:
    case Kind::Setting:
        if (const std::wstring where = LocationOf(r); reveal && !where.empty())
            QueueReveal(where);
        else if (!AppCatalog::Launch(r.app))
            Log(L"spotlight: could not open %s", r.app.name.c_str());
        break;
    case Kind::Folder:
    case Kind::File:
        if (fileSearch_)
            fileSearch_->NoteOpened(r.path); // what is opened often comes first next time
        if (reveal) {
            QueueReveal(r.path);
        } else {
            LaunchRequest req;
            req.target = r.path;
            req.verb = L"open";
            req.kind = r.kind == Kind::Folder ? LaunchTargetKind::Folder : LaunchTargetKind::Document;
            ShellLaunchAsync(std::move(req));
        }
        break;
    case Kind::Enhance:
        if (onEnhance)
            onEnhance();
        break;
    case Kind::Answer: CopyAnswer(r.title); break;
    case Kind::ShowAll: {
        // File Explorer's search, for the same words.
        LaunchRequest req;
        req.target = ExplorerSearch(query_);
        req.verb = L"open";
        req.kind = LaunchTargetKind::Uri;
        req.privilege = LaunchPrivilege::ShellDefault;
        ShellLaunchAsync(std::move(req));
        break;
    }
    }
    Close();
}

void Spotlight::CopyAnswer(const std::wstring& value)
{
    if (!OpenClipboard(surface_.Hwnd()))
        return;
    EmptyClipboard();
    const size_t bytes = (value.size() + 1) * sizeof(wchar_t);
    if (HGLOBAL mem = GlobalAlloc(GMEM_MOVEABLE, bytes)) {
        if (void* p = GlobalLock(mem)) {
            memcpy(p, value.c_str(), bytes);
            GlobalUnlock(mem);
            if (!SetClipboardData(CF_UNICODETEXT, mem))
                GlobalFree(mem);
        } else {
            GlobalFree(mem);
        }
    }
    CloseClipboard();
}

// ---- Scopes ----

void Spotlight::SetScope(Scope scope)
{
    scope_ = scope_ == scope ? Scope::All : scope;
    scroll_ = 0;
    sel_ = -1;
    files_.clear();
    fileQuery_ = 0;
    Search();
    KillTimer(surface_.Hwnd(), kQueryTimer);
    if (fileSearch_ && !query_.empty())
        SetTimer(surface_.Hwnd(), kQueryTimer, kQueryDelayMs, nullptr);
    surface_.Invalidate();
}

D2D1_RECT_F Spotlight::ScopeButton(int i) const
{
    const float cx = w_ - 20 - kScopeR - float(2 - i) * kScopeStep, cy = kFieldH / 2;
    return D2D1::RectF(cx - kScopeR, cy - kScopeR, cx + kScopeR, cy + kScopeR);
}

int Spotlight::ScopeAt(POINT pt) const
{
    const float s = surface_.Scale(), x = float(pt.x) / s, y = float(pt.y) / s;
    for (int i = 0; i < 3; ++i) {
        const D2D1_RECT_F b = ScopeButton(i);
        if (x >= b.left - 3 && x < b.right + 3 && y >= b.top - 3 && y < b.bottom + 3)
            return i;
    }
    return -1;
}

// The three round buttons, macOS's: a plate under the pointer, the one chosen filled with the accent.
void Spotlight::PaintScopes(Canvas& c, const Theme& t)
{
    for (int i = 0; i < 3; ++i) {
        const D2D1_RECT_F b = ScopeButton(i);
        const bool on = int(scope_) == i + 1;
        auto& f = scopeAnim_[i];
        const float hv = f.Step(i == scopeHover_ && !on, c.now);
        if (f.moving)
            c.Continue();
        const float cx = (b.left + b.right) / 2, cy = (b.top + b.bottom) / 2;
        if (on)
            c.Circle(cx, cy, kScopeR, t.accent);
        else
            c.Circle(cx, cy, kScopeR, Alpha(t.hover, 0.55f + 0.45f * hv));
        c.Glyph(kScopeGlyphs[size_t(i)], b, 14, on ? t.accentText : t.subtext);
    }
}

// ---- Layout ----

float Spotlight::ListTop() const { return kFieldH + kListPad; }

float Spotlight::TargetHeight() const
{
    if (rows_.empty())
        return kFieldH;
    float h = 0;
    for (const Row& r : rows_)
        h += r.header ? kHeaderH : kRowH;
    return kFieldH + 2 * kListPad + std::min(h, kMaxList);
}

void Spotlight::Publish()
{
    const D2D1_RECT_F glass = D2D1::RectF(0, 0, w_, shownH_);
    ShapeDip shape{glass, std::max(radius_, 18.f)};
    surface_.SetShapes({shape}, std::abs(shownH_ - TargetHeight()) > 0.5f);
    surface_.SetRegion(glass);
}

std::wstring Spotlight::LocationOf(const Result& r)
{
    if (r.kind == Kind::File || r.kind == Kind::Folder)
        return r.path;
    if (r.kind != Kind::App)
        return {};
    // An app: its program, else its shortcut (a packaged app's id is no path). Asked while painting: no disk.
    for (const std::wstring& p : {r.app.target, r.app.id})
        if (p.size() > 2 && p[1] == L':' && p[2] == L'\\')
            return p;
    return {};
}

D2D1_RECT_F Spotlight::RevealButton(float rowTop) const
{
    const float mid = rowTop + kRowH / 2, right = w_ - kRowInset - 6;
    return D2D1::RectF(right - 28, mid - 14, right, mid + 14);
}

bool Spotlight::OnReveal(POINT pt, int row) const
{
    if (row < 0 || row >= int(rows_.size()) || rows_[size_t(row)].header || LocationOf(results_[size_t(rows_[size_t(row)].result)]).empty())
        return false;
    float top = ListTop() - scroll_;
    for (int i = 0; i < row; ++i)
        top += rows_[size_t(i)].header ? kHeaderH : kRowH;
    const float s = surface_.Scale(), x = float(pt.x) / s, y = float(pt.y) / s;
    const D2D1_RECT_F b = RevealButton(top);
    return x >= b.left && x < b.right && y >= b.top && y < b.bottom;
}

int Spotlight::RowAt(POINT pt) const
{
    const float s = surface_.Scale(), x = float(pt.x) / s, y = float(pt.y) / s;
    if (x < 0 || x > w_ || y < ListTop() || y > shownH_ - kListPad)
        return -1;
    float top = ListTop() - scroll_;
    for (size_t i = 0; i < rows_.size(); ++i) {
        const float h = rows_[i].header ? kHeaderH : kRowH;
        if (y >= top && y < top + h)
            return rows_[i].header ? -1 : int(i);
        top += h;
    }
    return -1;
}

void Spotlight::Select(int row)
{
    if (row < 0 || row >= int(rows_.size()) || rows_[size_t(row)].header)
        return;
    sel_ = row;
    // Into view: the row (and its section's header above it, when that is the row before).
    float top = 0;
    for (int i = 0; i < row; ++i)
        top += rows_[size_t(i)].header ? kHeaderH : kRowH;
    const float view = std::min(kMaxList, TargetHeight() - kFieldH - 2 * kListPad);
    const float headerAbove = row > 0 && rows_[size_t(row - 1)].header ? kHeaderH : 0;
    if (top - headerAbove < scroll_)
        scroll_ = top - headerAbove;
    else if (top + kRowH > scroll_ + view)
        scroll_ = top + kRowH - view;
    surface_.Invalidate();
}

void Spotlight::Move(int delta)
{
    for (int i = sel_ + delta; i >= 0 && i < int(rows_.size()); i += delta)
        if (!rows_[size_t(i)].header) {
            Select(i);
            return;
        }
}

// ---- Painting ----

void Spotlight::Paint(Canvas& c)
{
    const Theme& t = c.theme;
    const float dt = float(std::clamp(c.now - lastPaint_, 0.0, 100.0));
    lastPaint_ = c.now;
    // The glass follows the results down and back up, quickly.
    const float target = TargetHeight();
    shownH_ = motion::Approach(shownH_, target, dt, 70);
    if (std::abs(shownH_ - target) < 0.5f)
        shownH_ = target;
    else
        c.Continue();
    Publish();
    if (c.panel)
        c.Fill(D2D1::RectF(0, 0, w_, shownH_), std::max(radius_, 18.f), t.panel);
    visibleIcons_.clear();
    PaintField(c, t);
    if (!rows_.empty() && shownH_ > kFieldH + 1) {
        c.Clip(D2D1::RectF(0, kFieldH, w_, shownH_));
        c.Line(16, kFieldH, w_ - 16, kFieldH, t.divider, 1);
        PaintRows(c, t);
        c.Unclip();
    }
    catalog_.SetVisibleIcons(VisibleIconsOwner::Spotlight, visibleIcons_);
}

void Spotlight::PaintField(Canvas& c, const Theme& t)
{
    const float mid = kFieldH / 2;
    c.Glyph(L"\uE721", D2D1::RectF(kGlyphX - 2, mid - 12, kGlyphX + 22, mid + 12), 19, t.subtext); // Search
    PaintScopes(c, t);
    const D2D1_RECT_F text = D2D1::RectF(kTextX, 0, ScopeButton(0).left - 12, kFieldH);
    const float maxW = text.right - text.left;
    const std::wstring shown = query_ + composition_;
    caretX_ = text.left + std::min(c.TextWidth(shown, kFieldText), maxW);
    if (shown.empty()) {
        c.Text(Tr(scope_ == Scope::All ? L"Spotlight Search" : kScopeHints[size_t(scope_) - 1]), text, kFieldText, Alpha(t.subtext, 0.85f));
    } else {
        c.Text(shown, text, kFieldText, t.text);
        if (!composition_.empty()) {
            const float x0 = text.left + std::min(c.TextWidth(query_, kFieldText), maxW);
            c.Line(x0, mid + 13, caretX_, mid + 13, t.text, 1);
        }
    }
    const UINT blink = GetCaretBlinkTime();
    if (blink == INFINITE || (ULONGLONG(c.now) / std::max(1u, blink)) % 2 == 0)
        c.Fill(D2D1::RectF(caretX_ + 1, mid - 13, caretX_ + 3, mid + 13), 1, t.accent);
}

void Spotlight::PaintRows(Canvas& c, const Theme& t)
{
    const float bottom = shownH_ - kListPad;
    float y = ListTop() - scroll_;
    for (size_t i = 0; i < rows_.size(); ++i) {
        const Row& row = rows_[i];
        const float h = row.header ? kHeaderH : kRowH;
        if (y + h < kFieldH || y > bottom) {
            y += h;
            continue;
        }
        if (row.header) {
            c.Text(row.text, D2D1::RectF(kRowInset + 12, y + 6, w_ - 20, y + h), 12, t.subtext, DWRITE_FONT_WEIGHT_SEMI_BOLD);
            y += h;
            continue;
        }
        const Result& r = results_[size_t(row.result)];
        const D2D1_RECT_F plate = D2D1::RectF(kRowInset, y + 1, w_ - kRowInset, y + h - 1);
        const bool picked = int(i) == sel_;
        auto& f = hoverAnim_[int(i)];
        const float hv = f.Step(int(i) == hover_ && !picked, c.now);
        if (f.moving)
            c.Continue();
        if (picked)
            c.Fill(plate, 9, t.accent);
        else if (hv > 0.001f)
            c.Fill(plate, 9, Alpha(t.hover, hv));
        const D2D1_COLOR_F ink = picked ? t.accentText : t.text;
        const D2D1_COLOR_F sub = picked ? Alpha(t.accentText, 0.75f) : t.subtext;
        const float iconL = kRowInset + 12;
        // A result somewhere on disk, under the pointer or picked: a button at its end that shows where it is.
        const bool reveal = (picked || int(i) == hover_) && !LocationOf(r).empty();
        PaintRowBody(c, t, r, D2D1::RectF(iconL, y, w_ - kRowInset - (reveal ? 44 : 14), y + h), ink, sub, picked);
        if (reveal) {
            const D2D1_RECT_F b = RevealButton(y);
            const bool on = revealHover_ && int(i) == hover_;
            c.Fill(b, 14, picked ? Alpha(t.accentText, on ? 0.32f : 0.18f) : Alpha(t.text, on ? 0.16f : 0.08f));
            c.Glyph(L"\uE8DA", b, 13, ink); // OpenFolderHorizontal
        }
        y += h;
    }
}

// A row's icon and its words in `at` (from the icon's left to the text's right).
void Spotlight::PaintRowBody(Canvas& c, const Theme& t, const Result& r, D2D1_RECT_F at, D2D1_COLOR_F ink, D2D1_COLOR_F sub, bool picked)
{
    const float mid = (at.top + at.bottom) / 2, iconL = at.left;
    const D2D1_RECT_F icon = D2D1::RectF(iconL, mid - kIcon / 2, iconL + kIcon, mid + kIcon / 2);
    if (r.kind == Kind::ShowAll || r.kind == Kind::Enhance || r.kind == Kind::Answer) // the magnifier; a drive; the calculator
        c.Glyph(r.kind == Kind::ShowAll ? L"\uE721" :
                r.kind == Kind::Enhance ? L"\uEDA2" :
                                          L"\uE8EF",
                icon, r.kind == Kind::Answer ? 18.f : 16.f, r.kind == Kind::Answer ? ink : sub);
    else
        PaintIcon(c, t, r, icon);
    const float textL = iconL + kIcon + 12, right = at.right;
    if (r.kind == Kind::Answer) {
        // The answer large, what it answers after it, and (picked) that Enter copies it.
        const float valueW = std::min(c.TextWidth(r.title, kAnswerText, DWRITE_FONT_WEIGHT_SEMI_BOLD), (right - textL) * 0.6f);
        c.Text(r.title, D2D1::RectF(textL, at.top, textL + valueW + 1, at.bottom), kAnswerText, ink, DWRITE_FONT_WEIGHT_SEMI_BOLD);
        c.Text(L"= " + r.detail, D2D1::RectF(textL + valueW + 10, at.top, right - 80, at.bottom), 12.5f, sub);
        if (picked)
            c.Text(Tr(L"Enter to copy"), D2D1::RectF(right - 120, at.top, right, at.bottom), 12, sub, DWRITE_FONT_WEIGHT_NORMAL, 2);
        return;
    }
    const float titleW = std::min(c.TextWidth(r.title, 14), (right - textL) * (r.detail.empty() ? 1.f : 0.55f));
    c.Text(r.title, D2D1::RectF(textL, at.top, textL + titleW + 1, at.bottom), r.kind == Kind::Enhance ? 12.5f : 14.f, r.kind == Kind::Enhance ? sub : ink);
    if (!r.detail.empty()) // the folder it is in, after a dash, as macOS writes it
        c.Text(L"— " + r.detail, D2D1::RectF(textL + titleW + 8, at.top, right, at.bottom), 12.5f, sub);
    else if (r.kind == Kind::Setting)
        c.Text(Tr(L"System Settings"), D2D1::RectF(textL + titleW + 8, at.top, right, at.bottom), 12.5f, sub, DWRITE_FONT_WEIGHT_NORMAL, 2);
}

void Spotlight::PaintIcon(Canvas& c, const Theme& t, const Result& r, D2D1_RECT_F at)
{
    if (r.kind == Kind::App || r.kind == Kind::Setting) {
        const std::wstring key = L"sp|" + r.app.id + L"|" + std::to_wstring(iconPx_);
        visibleIcons_.emplace_back(r.app.id, iconPx_);
        if (c.Cached(key))
            c.Image(key, IconImage{}, at);
        else if (IconImage image = catalog_.Icon(r.app.id, iconPx_); !image.Empty())
            c.Image(key, image, at);
        else
            c.Fill(at, 6, Alpha(t.hover, 1.4f));
        return;
    }
    const int px = std::max(16, iconPx_);
    const std::wstring key = L"spf|" + r.path + L"|" + std::to_wstring(px);
    if (c.Cached(key)) {
        c.Image(key, IconImage{}, at);
        return;
    }
    if (auto it = fileIcons_.find(r.path); it != fileIcons_.end()) {
        if (it->second.px == px) {
            if (!it->second.image.Empty()) {
                c.Image(key, it->second.image, at);
                return;
            }
            c.Glyph(r.kind == Kind::Folder ? L"\uE8B7" : L"\uE8A5", at, 17, t.subtext);
            return;
        }
        surface_.ForgetImage(L"spf|" + r.path + L"|" + std::to_wstring(it->second.px));
        fileIcons_.erase(it);
    }
    WantIcon(r.path);
    c.Glyph(r.kind == Kind::Folder ? L"\uE8B7" : L"\uE8A5", at, 17, t.subtext); // Folder, Document
}

// ---- File icons ----

void Spotlight::WantIcon(const std::wstring& path)
{
    const int px = std::max(16, iconPx_);
    if (const auto it = fileIcons_.find(path); it != fileIcons_.end() && it->second.px == px)
        return;
    if (fileIcons_.size() >= 400) { // a long session's: start again (evict before sentinel insert)
        for (const auto& [oldPath, entry] : fileIcons_)
            surface_.ForgetImage(L"spf|" + oldPath + L"|" + std::to_wstring(entry.px));
        fileIcons_.clear();
    }
    fileIcons_[path] = {{}, px}; // asked once
    {
        std::lock_guard g(iconMu_);
        iconJobs_.push_back({path, px});
    }
    iconCv_.notify_one();
}

void Spotlight::QueueReveal(std::wstring path)
{
    if (path.empty())
        return;
    {
        std::lock_guard g(iconMu_);
        if (iconStop_)
            return;
        revealJobs_.push_back(std::move(path));
    }
    iconCv_.notify_one();
}

void Spotlight::OnIconsReady()
{
    std::deque<IconRead> ready;
    {
        std::lock_guard g(iconMu_);
        ready.swap(iconResults_);
    }
    bool updated = false;
    for (IconRead& read : ready) {
        if (read.image.Empty())
            continue;
        if (const auto it = fileIcons_.find(read.path); it != fileIcons_.end() && it->second.px == read.px) {
            it->second.image = std::move(read.image);
            updated = true;
        }
    }
    if (updated)
        surface_.Invalidate();
}

void Spotlight::IconWorker()
{
    const HRESULT com = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    for (;;) {
        std::wstring revealPath;
        IconJob job;
        bool hasReveal = false;
        {
            std::unique_lock lock(iconMu_);
            iconCv_.wait(lock, [this] { return iconStop_ || !revealJobs_.empty() || !iconJobs_.empty(); });
            if (iconStop_)
                break;
            if (!revealJobs_.empty()) {
                revealPath = std::move(revealJobs_.front());
                revealJobs_.pop_front();
                hasReveal = true;
            } else {
                job = std::move(iconJobs_.front());
                iconJobs_.pop_front();
            }
        }
        if (hasReveal) {
            Reveal(revealPath);
            continue;
        }
        IconRead read{std::move(job.path), job.px, {}};
        LoadShellImage(read.path, std::max(16, read.px), read.image);
        bool postWake = false;
        {
            std::lock_guard lock(iconMu_);
            if (iconStop_)
                break;
            postWake = iconResults_.empty();
            iconResults_.push_back(std::move(read));
        }
        if (postWake)
            PostMessageW(surface_.Hwnd(), kIconMsg, 0, 0);
    }
    if (SUCCEEDED(com))
        CoUninitialize();
}

// ---- Input ----

bool Spotlight::Message(UINT m, WPARAM w, LPARAM l, LRESULT& result)
{
    const POINT pt{GET_X_LPARAM(l), GET_Y_LPARAM(l)};
    switch (m) {
    case kOutsideClickMsg:
        OutsideMouseDown(pt);
        result = 0;
        return true;
    case kIconMsg:
        OnIconsReady();
        result = 0;
        return true;
    case kFilesMsg:
        if (Visible() && !closing_)
            OnFiles(uint32_t(w));
        result = 0;
        return true;
    case WM_TIMER:
        if (w == kCaretTimer)
            surface_.Invalidate();
        else if (w == kQueryTimer) {
            KillTimer(surface_.Hwnd(), kQueryTimer);
            AskFiles();
        } else if (w == kCloseTimer)
            Finish();
        return w == kCaretTimer || w == kQueryTimer || w == kCloseTimer;
    case WM_ACTIVATE:
        if (LOWORD(w) == WA_INACTIVE)
            Close();
        return false;
    case WM_MOUSEMOVE: {
        if (!tracking_) {
            TRACKMOUSEEVENT tme{sizeof(tme), TME_LEAVE, surface_.Hwnd(), 0};
            tracking_ = TrackMouseEvent(&tme) != FALSE;
        }
        if (const int row = RowAt(pt); row != hover_ || OnReveal(pt, row) != revealHover_) {
            hover_ = row;
            revealHover_ = OnReveal(pt, row);
            surface_.Invalidate();
        }
        if (const int scope = ScopeAt(pt); scope != scopeHover_) {
            scopeHover_ = scope;
            surface_.Invalidate();
        }
        return true;
    }
    case WM_MOUSELEAVE:
        tracking_ = false;
        scopeHover_ = -1;
        revealHover_ = false;
        if (hover_ != -1) {
            hover_ = -1;
            surface_.Invalidate();
        }
        return true;
    case WM_LBUTTONDOWN:
        if (const int scope = ScopeAt(pt); scope >= 0)
            SetScope(Scope(scope + 1));
        else if (const int row = RowAt(pt); row >= 0) {
            sel_ = row;
            OpenRow(row, (GetKeyState(VK_CONTROL) & 0x8000) != 0 || OnReveal(pt, row)); // the button at its end: where it is
        }
        result = 0;
        return true;
    case WM_MOUSEWHEEL: {
        const float view = std::min(kMaxList, TargetHeight() - kFieldH - 2 * kListPad);
        float total = 0;
        for (const Row& r : rows_)
            total += r.header ? kHeaderH : kRowH;
        scroll_ = std::clamp(scroll_ - float(GET_WHEEL_DELTA_WPARAM(w)) / 120.f * kRowH * 2, 0.f, std::max(0.f, total - view));
        surface_.Invalidate();
        result = 0;
        return true;
    }
    case WM_KEYDOWN:
    case WM_SYSKEYDOWN:
        if (Key(w)) {
            result = 0;
            return true;
        }
        return false;
    case WM_CHAR:
        Type(wchar_t(w));
        result = 0;
        return true;
    default: return ImeMessage(m, w, l, result);
    }
}

bool Spotlight::Key(WPARAM key)
{
    const bool ctrl = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
    switch (key) {
    case VK_ESCAPE:
        if (!query_.empty())
            SetQuery({});
        else
            Close();
        return true;
    case VK_DOWN: Move(1); return true;
    case VK_UP: Move(-1); return true;
    case VK_RETURN: OpenRow(sel_, ctrl); return true;
    case VK_TAB: // the next scope, round to all again (Shift: back)
        SetScope((GetKeyState(VK_SHIFT) & 0x8000) ? Scope((int(scope_) + 3) % 4) : Scope((int(scope_) + 1) % 4));
        return true;
    case '1':
    case '2':
    case '3':
        if (!ctrl)
            return false;
        SetScope(Scope(int(key - '0')));
        return true;
    case VK_BACK:
        if (ctrl)
            SetQuery({});
        return ctrl;
    case 'V':
        if (ctrl && OpenClipboard(surface_.Hwnd())) {
            std::wstring text;
            if (HANDLE h = GetClipboardData(CF_UNICODETEXT))
                if (const auto* p = static_cast<const wchar_t*>(GlobalLock(h))) {
                    text = p;
                    GlobalUnlock(h);
                }
            CloseClipboard();
            text = text.substr(0, text.find_first_of(L"\r\n"));
            SetQuery(query_ + text);
            return true;
        }
        return false;
    default: return false;
    }
}

void Spotlight::Type(wchar_t ch)
{
    if (ch == 8) {
        if (!query_.empty()) {
            std::wstring q = query_;
            q.pop_back();
            if (!q.empty() && IS_HIGH_SURROGATE(q.back()))
                q.pop_back();
            SetQuery(std::move(q));
        }
    } else if (ch >= 32 && ch != 127) {
        SetQuery(query_ + ch);
    }
}

void Spotlight::OutsideMouseDown(POINT screen)
{
    if (!Visible() || closing_)
        return;
    const POINT p = surface_.ScreenToContent(screen);
    const float s = surface_.Scale(), x = float(p.x) / s, y = float(p.y) / s;
    if (x >= 0 && y >= 0 && x < w_ && y < shownH_)
        return;
    previous_ = nullptr; // the press puts the focus where it landed
    Close();
}

void Spotlight::PlaceIme()
{
    const HWND hwnd = surface_.Hwnd();
    if (HIMC imc = ImmGetContext(hwnd)) {
        RECT win{};
        GetWindowRect(hwnd, &win);
        const RECT content = surface_.Rect();
        const float s = surface_.Scale();
        const float x = caretX_ > 0 ? caretX_ : kTextX;
        const POINT pos{content.left - win.left + LONG(x * s), content.top - win.top + LONG((kFieldH - 8) * s)};
        COMPOSITIONFORM cf{};
        cf.dwStyle = CFS_POINT;
        cf.ptCurrentPos = pos;
        ImmSetCompositionWindow(imc, &cf);
        CANDIDATEFORM cand{0, CFS_CANDIDATEPOS, pos, {}};
        ImmSetCandidateWindow(imc, &cand);
        ImmReleaseContext(hwnd, imc);
    }
}

bool Spotlight::ImeMessage(UINT m, WPARAM w, LPARAM l, LRESULT& result)
{
    switch (m) {
    case WM_IME_SETCONTEXT: result = DefWindowProcW(surface_.Hwnd(), m, w, l & ~LPARAM(ISC_SHOWUICOMPOSITIONWINDOW)); return true;
    case WM_IME_STARTCOMPOSITION:
        PlaceIme();
        result = 0;
        return true;
    case WM_IME_COMPOSITION:
        if (l & GCS_COMPSTR) {
            if (HIMC imc = ImmGetContext(surface_.Hwnd())) {
                const LONG bytes = ImmGetCompositionStringW(imc, GCS_COMPSTR, nullptr, 0);
                composition_.assign(bytes > 0 ? size_t(bytes) / sizeof(wchar_t) : 0, L'\0');
                if (bytes > 0) {
                    const LONG got = ImmGetCompositionStringW(imc, GCS_COMPSTR, composition_.data(), DWORD(bytes));
                    composition_.resize(got > 0 ? size_t(got) / sizeof(wchar_t) : 0);
                }
                ImmReleaseContext(surface_.Hwnd(), imc);
            }
        } else if (l == 0 || (l & GCS_RESULTSTR)) {
            composition_.clear();
        }
        surface_.Invalidate();
        PlaceIme();
        if (l & GCS_RESULTSTR)
            return false; // DefWindowProcW posts WM_CHAR for the committed text
        result = 0;
        return true;
    case WM_IME_ENDCOMPOSITION:
        composition_.clear();
        surface_.Invalidate();
        result = 0;
        return true;
    default: return false;
    }
}

} // namespace atrium
