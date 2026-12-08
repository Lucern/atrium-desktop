#include "query.h"

#include "pinyin_table.h"
#include "query_filters.h"
#include "query_pool.h"

#include <windows.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <unordered_map>

namespace atrium::index {

namespace {

constexpr int32_t kScoreExactName = 40000;
constexpr int32_t kScoreExactStem = 36000;
constexpr int32_t kScorePrefix = 28000;
constexpr int32_t kScoreWordStart = 20000;
constexpr int32_t kScoreSubstring = 10000;
constexpr int32_t kScoreTypoExactName = 18000;
constexpr int32_t kScoreTypoExactStem = 16000;
constexpr int32_t kScoreTypoPrefix = 12000;
constexpr size_t kTypoFallbackTriggerMaxHits = 5;
constexpr size_t kMinTypoNeedleLen = 4;
constexpr int32_t kBoostUserFolderPrimary = 6000;
constexpr int32_t kBoostUserFolderGeneral = 1500;
constexpr int32_t kPenaltyNoisePath = 25000;
constexpr int32_t kPenaltyModerateNoisePath = 12000;
constexpr int32_t kPenaltyBuildExt = 18000;
constexpr int32_t kPenaltyNoiseExt = 18000;
constexpr int32_t kPenaltyHiddenSystem = 500;

constexpr uint16_t kDirFlagReachable = 1u << 0;
constexpr uint16_t kDirFlagNoise = 1u << 1;
constexpr uint16_t kDirFlagBlocked = 1u << 2;
constexpr uint16_t kDirFlagUserPrimary = 1u << 3;
constexpr uint16_t kDirFlagUserGeneral = 1u << 4;
constexpr uint16_t kDirFlagIsRoot = 1u << 5;
constexpr uint16_t kDirFlagIsProfilesRoot = 1u << 6;
constexpr uint16_t kDirFlagIsUserProfile = 1u << 7;
constexpr uint16_t kDirFlagModerateNoise = 1u << 8;
constexpr uint16_t kDirFlagAllowLnk = 1u << 9;

constexpr size_t kParallelThreshold = 32768;
constexpr size_t kDirCacheSlots = 4096;

constexpr std::array<std::wstring_view, 6> kBoostedSubfolders = {
    L"desktop", L"documents", L"downloads", L"pictures", L"music", L"videos",
};

constexpr std::array<std::string_view, 6> kBoostedSubfoldersUtf8 = {
    "desktop", "documents", "downloads", "pictures", "music", "videos",
};

constexpr std::array<std::wstring_view, 23> kNoiseSegments = {
    L"\\$recycle.bin",
    L"\\windows\\winsxs",
    L"\\windows\\installer",
    L"\\windows\\prefetch",
    L"\\windows\\servicing",
    L"\\windows\\softwaredistribution",
    L"\\windows\\system32\\driverstore",
    L"\\program files\\windowsapps",
    L"\\programdata\\microsoft\\search",
    L"\\appdata\\local\\temp",
    L"\\appdata\\local\\crashdumps",
    L"\\appdata\\roaming\\microsoft\\windows\\recent",
    L"\\node_modules",
    L"\\.git",
    L"\\pnpm-store",
    L"\\.pnpm-store",
    L"\\site-packages",
    L"\\__pycache__",
    L"\\.venv",
    L"\\venv",
    L"\\xwechat_files",
    L"\\.doubao",
    L"\\.workbuddy",
};

constexpr std::array<std::string_view, 12> kSingleSegmentNoiseFoldersUtf8 = {
    "$recycle.bin", "node_modules", ".git", "pnpm-store",    ".pnpm-store", "site-packages",
    "__pycache__",  ".venv",        "venv", "xwechat_files", ".doubao",     ".workbuddy",
};

constexpr std::array<std::string_view, 12> kMultiSegmentNoiseLeafFoldersUtf8 = {
    "winsxs", "installer", "prefetch", "servicing", "softwaredistribution", "driverstore", "windowsapps", "temp", "crashdumps", "recent", "aha", "search",
};

uint64_t CurrentUtcFileTime()
{
    FILETIME ft{};
    GetSystemTimeAsFileTime(&ft);
    return (static_cast<uint64_t>(ft.dwHighDateTime) << 32) | ft.dwLowDateTime;
}

std::wstring TrimTrailingSlashFolded(std::wstring_view path)
{
    std::wstring folded = FoldString(path);
    while (!folded.empty() && (folded.back() == L'\\' || folded.back() == L'/'))
        folded.pop_back();
    return folded;
}

bool ContainsPathSegment(std::wstring_view foldedPath, std::wstring_view segment)
{
    size_t pos = foldedPath.find(segment);
    while (pos != std::wstring_view::npos) {
        const size_t end = pos + segment.size();
        if (end == foldedPath.size() || foldedPath[end] == L'\\')
            return true;
        pos = foldedPath.find(segment, pos + 1);
    }
    return false;
}

bool IsUnderPrefix(std::wstring_view foldedPath, std::wstring_view foldedPrefix)
{
    if (foldedPrefix.empty() || !foldedPath.starts_with(foldedPrefix))
        return false;
    return foldedPath.size() == foldedPrefix.size() || foldedPath[foldedPrefix.size()] == L'\\';
}

bool IsWordStartBoundary(std::wstring_view origName, size_t pos)
{
    if (pos == 0 || pos >= origName.size())
        return false;
    const wchar_t prev = origName[pos - 1];
    if (prev == L' ' || prev == L'.' || prev == L'_' || prev == L'-')
        return true;
    const wchar_t cur = origName[pos];
    if (prev >= L'a' && prev <= L'z' && cur >= L'A' && cur <= L'Z')
        return true;
    if (prev >= L'A' && prev <= L'Z' && cur >= L'A' && cur <= L'Z' && pos + 1 < origName.size()) {
        const wchar_t next = origName[pos + 1];
        if (next >= L'a' && next <= L'z')
            return true;
    }
    return false;
}

bool IsWordStartBoundaryAscii(std::string_view origName, size_t pos)
{
    if (pos == 0 || pos >= origName.size())
        return false;
    const char prev = origName[pos - 1];
    if (prev == ' ' || prev == '.' || prev == '_' || prev == '-')
        return true;
    const char cur = origName[pos];
    if (prev >= 'a' && prev <= 'z' && cur >= 'A' && cur <= 'Z')
        return true;
    if (prev >= 'A' && prev <= 'Z' && cur >= 'A' && cur <= 'Z' && pos + 1 < origName.size()) {
        const char next = origName[pos + 1];
        if (next >= 'a' && next <= 'z')
            return true;
    }
    return false;
}

bool MatchWildcardAscii(std::string_view foldedPattern, std::string_view foldedText)
{
    size_t p = 0;
    size_t t = 0;
    size_t starP = std::string_view::npos;
    size_t starT = 0;

    while (t < foldedText.size()) {
        if (p < foldedPattern.size() && (foldedPattern[p] == '?' || foldedPattern[p] == foldedText[t])) {
            ++p;
            ++t;
        } else if (p < foldedPattern.size() && foldedPattern[p] == '*') {
            starP = p++;
            starT = t;
        } else if (starP != std::string_view::npos) {
            p = starP + 1;
            t = ++starT;
        } else {
            return false;
        }
    }
    while (p < foldedPattern.size() && foldedPattern[p] == '*')
        ++p;
    return p == foldedPattern.size();
}

std::vector<std::wstring> TokenizeRawQuery(std::wstring_view raw)
{
    std::vector<std::wstring> tokens;
    size_t i = 0;
    while (i < raw.size()) {
        while (i < raw.size() && (raw[i] == L' ' || raw[i] == L'\t' || raw[i] == L'\r' || raw[i] == L'\n'))
            ++i;
        if (i >= raw.size())
            break;
        std::wstring token;
        bool inQuotes = false;
        while (i < raw.size()) {
            const wchar_t c = raw[i];
            if (c == L'"') {
                inQuotes = !inQuotes;
                ++i;
                continue;
            }
            if (!inQuotes && (c == L' ' || c == L'\t' || c == L'\r' || c == L'\n'))
                break;
            token.push_back(c);
            ++i;
        }
        if (!token.empty())
            tokens.push_back(std::move(token));
    }
    return tokens;
}

void ParseExtTerm(std::wstring_view body, bool negated, ParsedQuery& out)
{
    QueryTerm term;
    term.negated = negated;
    term.isExt = true;
    size_t start = 0;
    while (start <= body.size()) {
        const size_t sep = body.find(L';', start);
        std::wstring_view part = (sep == std::wstring_view::npos) ? body.substr(start) : body.substr(start, sep - start);
        while (!part.empty() && part.front() == L'.')
            part.remove_prefix(1);
        if (!part.empty()) {
            std::wstring folded = FoldString(part);
            std::string utf8 = EncodeUtf8(folded);
            term.extensions.push_back(std::move(folded));
            term.extensionsUtf8.push_back(std::move(utf8));
        }
        if (sep == std::wstring_view::npos)
            break;
        start = sep + 1;
    }
    if (!term.extensions.empty())
        out.terms.push_back(std::move(term));
}

void AddTextTerm(std::wstring_view body, bool negated, ParsedQuery& out, TermKindScope kindScope = TermKindScope::Any)
{
    if (body.empty())
        return;
    QueryTerm term;
    term.folded = FoldString(body);
    term.foldedUtf8 = EncodeUtf8(term.folded);
    term.isAscii = IsAsciiWide(term.folded);
    term.negated = negated;
    term.kindScope = kindScope;
    term.matchPath = term.folded.find(L'\\') != std::wstring::npos;
    term.hasWildcard = term.folded.find_first_of(L"*?") != std::wstring::npos;

    // Lower simple "*.<literal>" globs directly to the O(1) extension fast path.
    if (!term.matchPath && kindScope != TermKindScope::FoldersOnly && term.folded.size() >= 3 && term.folded[0] == L'*' && term.folded[1] == L'.') {
        const std::wstring_view ext = std::wstring_view(term.folded).substr(2);
        const std::string extUtf8 = EncodeUtf8(ext);
        if (extUtf8.size() <= 255 && ext.find_first_of(L"*?.") == std::wstring_view::npos) {
            term.isExt = true;
            term.hasWildcard = false;
            term.extensions.emplace_back(ext);
            term.extensionsUtf8.push_back(extUtf8);
            term.folded.clear();
            term.foldedUtf8.clear();
            out.terms.push_back(std::move(term));
            return;
        }
    }

    if (term.matchPath)
        out.hasPathTerms = true;
    term.allowPinyin = !negated && !term.matchPath && !term.hasWildcard && !term.isExt && IsPinyinSearchTerm(term.folded);
    out.terms.push_back(std::move(term));
}

bool MatchesExtensionListUtf8(const FileRecord& rec, std::string_view foldedName, const std::vector<std::string>& extsUtf8)
{
    if ((rec.flags & kFlagFolder) != 0 || rec.extLen == 0 || rec.extLen >= foldedName.size())
        return false;
    const std::string_view fileExt = foldedName.substr(foldedName.size() - rec.extLen);
    return std::ranges::any_of(extsUtf8, [fileExt](const std::string& wanted) { return fileExt == wanted; });
}

bool QueryRequestsBuildExt(const ParsedQuery& query)
{
    for (const QueryTerm& t : query.terms) {
        if (t.negated)
            continue;
        if (t.isExt) {
            for (const std::string& ext : t.extensionsUtf8) {
                if (IsBuildIntermediateExtensionUtf8(ext))
                    return true;
            }
        } else if (!t.matchPath) {
            const size_t dot = t.foldedUtf8.rfind('.');
            if (dot != std::string::npos && dot + 1 < t.foldedUtf8.size()) {
                if (IsBuildIntermediateExtensionUtf8(std::string_view(t.foldedUtf8).substr(dot + 1)))
                    return true;
            }
        }
    }
    return false;
}

bool HasAnyDotSegment(std::wstring_view foldedDir)
{
    size_t pos = foldedDir.find(L'\\');
    while (pos != std::wstring_view::npos && pos + 1 < foldedDir.size()) {
        if (foldedDir[pos + 1] == L'.')
            return true;
        pos = foldedDir.find(L'\\', pos + 1);
    }
    return false;
}

bool ContainsFeishuAha(std::wstring_view foldedPath) { return ContainsPathSegment(foldedPath, L"\\feishu") && ContainsPathSegment(foldedPath, L"\\aha"); }

bool QueryRequestsExtension(const ParsedQuery& query, std::string_view extFolded)
{
    for (const QueryTerm& t : query.terms) {
        if (t.negated)
            continue;
        if (t.isExt) {
            if (std::ranges::any_of(t.extensionsUtf8, [extFolded](const std::string& ext) { return ext == extFolded; }))
                return true;
        } else if (!t.matchPath) {
            const size_t dot = t.foldedUtf8.rfind('.');
            if (dot != std::string::npos && dot + 1 < t.foldedUtf8.size() && std::string_view(t.foldedUtf8).substr(dot + 1) == extFolded)
                return true;
        }
    }
    return false;
}

struct PreparedContext {
    std::wstring foldedUserProfile;
    std::wstring foldedProfilesRoot;
    std::array<std::wstring, 6> boostedRoots;
    std::vector<ResolvedDateFilter> resolvedDateFilters;
    const FrecencySnapshot* frecency = nullptr;
    uint64_t nowFileTime = 0;
    size_t maxResults = 200;
    QuerySortMode sortMode = QuerySortMode::Relevance;
    bool enforcePrivacy = true;
    bool isBroadQuery = false;
    bool exemptBuildPenalty = false;
    bool exemptPfPenalty = false;
    bool exemptMuiPenalty = false;
    bool exemptLnkPenalty = false;
};

PreparedContext PrepareContext(const QueryContext& ctx, const ParsedQuery& query)
{
    PreparedContext prep;
    prep.foldedUserProfile = TrimTrailingSlashFolded(ctx.userProfileDir);
    prep.foldedProfilesRoot = TrimTrailingSlashFolded(ctx.profilesRootDir);
    if (prep.foldedProfilesRoot.empty() && !prep.foldedUserProfile.empty()) {
        const size_t slash = prep.foldedUserProfile.rfind(L'\\');
        if (slash != std::wstring::npos && slash > 2)
            prep.foldedProfilesRoot = prep.foldedUserProfile.substr(0, slash);
    }
    if (!prep.foldedUserProfile.empty()) {
        for (size_t i = 0; i < kBoostedSubfolders.size(); ++i)
            prep.boostedRoots[i] = prep.foldedUserProfile + L"\\" + std::wstring(kBoostedSubfolders[i]);
    }
    prep.frecency = (ctx.frecency && !ctx.frecency->Empty()) ? ctx.frecency.get() : nullptr;
    prep.nowFileTime = ctx.nowFileTime != 0 ? ctx.nowFileTime : CurrentUtcFileTime();
    prep.resolvedDateFilters = ResolveDateFilters(query.dateFilters, prep.nowFileTime);
    prep.maxResults = std::clamp<size_t>(ctx.maxResults, 1, 1024);
    prep.sortMode = ctx.sortMode;
    prep.enforcePrivacy = ctx.enforcePrivacy;
    prep.isBroadQuery = IsBroadQuery(query);
    prep.exemptBuildPenalty = QueryRequestsBuildExt(query);
    prep.exemptPfPenalty = QueryRequestsExtension(query, "pf");
    prep.exemptMuiPenalty = QueryRequestsExtension(query, "mui");
    prep.exemptLnkPenalty = QueryRequestsExtension(query, "lnk");
    return prep;
}

uint16_t ClassifyFoldedDirPath(std::wstring_view foldedDir, const PreparedContext& ctx)
{
    uint16_t flags = kDirFlagReachable;
    if (IsNoisePath(foldedDir))
        flags |= kDirFlagNoise;
    if (ctx.enforcePrivacy && IsPathBlockedForPrivacy(foldedDir, ctx.foldedUserProfile, ctx.foldedProfilesRoot))
        flags |= kDirFlagBlocked;
    if (!ctx.foldedProfilesRoot.empty() && foldedDir == ctx.foldedProfilesRoot)
        flags |= kDirFlagIsProfilesRoot;

    const bool isStartMenu = ContainsPathSegment(foldedDir, L"\\start menu");
    const bool isDesktop = ContainsPathSegment(foldedDir, L"\\desktop");
    const bool isAppData = ContainsPathSegment(foldedDir, L"\\appdata");
    const bool hasDotSeg = HasAnyDotSegment(foldedDir);
    const bool isExternalAppCache = ContainsPathSegment(foldedDir, L"\\userdata\\roaming") || ContainsPathSegment(foldedDir, L"\\userdata\\local");

    if ((flags & kDirFlagNoise) == 0 && (isStartMenu || isDesktop))
        flags |= kDirFlagAllowLnk;

    if (hasDotSeg || isExternalAppCache || (isAppData && !isStartMenu)) {
        flags |= kDirFlagModerateNoise;
        flags &= static_cast<uint16_t>(~kDirFlagAllowLnk);
    }

    if (!ctx.foldedUserProfile.empty()) {
        if (foldedDir == ctx.foldedUserProfile) {
            flags |= kDirFlagIsUserProfile | kDirFlagUserGeneral;
        } else if (IsUnderPrefix(foldedDir, ctx.foldedUserProfile) && (flags & (kDirFlagNoise | kDirFlagModerateNoise)) == 0 && !isStartMenu) {
            flags |= kDirFlagUserGeneral;
            for (const std::wstring& boosted : ctx.boostedRoots) {
                if (IsUnderPrefix(foldedDir, boosted)) {
                    flags |= kDirFlagUserPrimary;
                    break;
                }
            }
        }
    }
    return flags;
}

uint16_t RefineFlagsForChild(const VolumeStore& store, uint32_t parentIndex, uint16_t dirFlags, std::string_view foldedChildName, bool childAscii,
                             bool isFolder, const PreparedContext& ctx, std::wstring& scratchOrig, std::wstring& scratchFolded)
{
    uint16_t flags = dirFlags;
    if (ctx.enforcePrivacy) {
        if ((dirFlags & kDirFlagIsRoot) != 0 && foldedChildName == "system volume information")
            flags |= kDirFlagBlocked;
        if ((dirFlags & kDirFlagIsProfilesRoot) != 0) {
            scratchFolded.assign(ctx.foldedProfilesRoot);
            scratchFolded.push_back(L'\\');
            AppendUtf8AsWide(foldedChildName, childAscii, scratchFolded);
            if (IsPathBlockedForPrivacy(scratchFolded, ctx.foldedUserProfile, ctx.foldedProfilesRoot))
                flags |= kDirFlagBlocked;
        }
    }
    if (!isFolder)
        return flags;

    if (std::ranges::any_of(kSingleSegmentNoiseFoldersUtf8, [foldedChildName](std::string_view seg) { return foldedChildName == seg; })) {
        flags |= kDirFlagNoise;
        flags &= static_cast<uint16_t>(~(kDirFlagUserPrimary | kDirFlagUserGeneral | kDirFlagAllowLnk));
    } else if ((flags & kDirFlagNoise) == 0 &&
               std::ranges::any_of(kMultiSegmentNoiseLeafFoldersUtf8, [foldedChildName](std::string_view seg) { return foldedChildName == seg; })) {
        if (store.BuildDirectoryPathByIndexInto(parentIndex, scratchOrig)) {
            scratchFolded.resize(scratchOrig.size());
            for (size_t i = 0; i < scratchOrig.size(); ++i)
                scratchFolded[i] = FoldChar(scratchOrig[i]);
            scratchFolded.push_back(L'\\');
            AppendUtf8AsWide(foldedChildName, childAscii, scratchFolded);
            if (IsNoisePath(scratchFolded)) {
                flags |= kDirFlagNoise;
                flags &= static_cast<uint16_t>(~(kDirFlagUserPrimary | kDirFlagUserGeneral | kDirFlagAllowLnk));
            }
        }
    }

    if ((!foldedChildName.empty() && foldedChildName.front() == '.') || ((dirFlags & kDirFlagIsUserProfile) != 0 && foldedChildName == "appdata")) {
        flags |= kDirFlagModerateNoise;
        flags &= static_cast<uint16_t>(~(kDirFlagUserPrimary | kDirFlagUserGeneral | kDirFlagAllowLnk));
    } else if ((dirFlags & kDirFlagIsUserProfile) != 0) {
        if (std::ranges::any_of(kBoostedSubfoldersUtf8, [foldedChildName](std::string_view sub) { return foldedChildName == sub; }))
            flags |= kDirFlagUserPrimary;
    }
    return flags;
}

struct DirCacheEntry {
    uint32_t parentIndex = kInvalidRecordIndex;
    uint32_t epoch = 0;
    uint32_t pathLen = 0;
    uint16_t flags = 0;
};

struct RawCandidate {
    uint32_t volumeIndex = 0;
    uint32_t recordIndex = 0;
    uint64_t lastWrite = 0;
    uint32_t pathLen = 0;
    int32_t score = 0;
    bool userPrimary = false;
};

enum class CandidateOrder : uint8_t { Relevance, BroadUserPrimary, NewestFirst };

bool CandidateBetter(const RawCandidate& a, const RawCandidate& b)
{
    if (a.score != b.score)
        return a.score > b.score;
    if (a.lastWrite != b.lastWrite)
        return a.lastWrite > b.lastWrite;
    if (a.pathLen != b.pathLen)
        return a.pathLen < b.pathLen;
    if (a.volumeIndex != b.volumeIndex)
        return a.volumeIndex < b.volumeIndex;
    return a.recordIndex < b.recordIndex;
}

bool CandidateBetterBroad(const RawCandidate& a, const RawCandidate& b)
{
    if (a.userPrimary != b.userPrimary)
        return a.userPrimary;
    return CandidateBetter(a, b);
}

bool CandidateBetterNewest(const RawCandidate& a, const RawCandidate& b)
{
    if (a.lastWrite != b.lastWrite)
        return a.lastWrite > b.lastWrite;
    return CandidateBetter(a, b);
}

CandidateOrder ResolveCandidateOrder(const PreparedContext& ctx)
{
    if (ctx.sortMode == QuerySortMode::NewestFirst)
        return CandidateOrder::NewestFirst;
    return ctx.isBroadQuery ? CandidateOrder::BroadUserPrimary : CandidateOrder::Relevance;
}

auto CandidateComparator(CandidateOrder order)
{
    if (order == CandidateOrder::NewestFirst)
        return CandidateBetterNewest;
    return order == CandidateOrder::BroadUserPrimary ? CandidateBetterBroad : CandidateBetter;
}

bool HitBetter(const SearchHit& a, const SearchHit& b)
{
    if (a.score != b.score)
        return a.score > b.score;
    if (a.lastWrite != b.lastWrite)
        return a.lastWrite > b.lastWrite;
    if (a.path.size() != b.path.size())
        return a.path.size() < b.path.size();
    return CompareStringOrdinal(a.path.data(), static_cast<int>(a.path.size()), b.path.data(), static_cast<int>(b.path.size()), TRUE) == CSTR_LESS_THAN;
}

bool HitBetterNewest(const SearchHit& a, const SearchHit& b)
{
    if (a.lastWrite != b.lastWrite)
        return a.lastWrite > b.lastWrite;
    return HitBetter(a, b);
}

uint64_t RecordLastWrite(const VolumeStore& store, const FileRecord& rec, uint32_t idx)
{
    if ((rec.flags & kFlagHasMetadata) != 0) {
        FileMetadata meta{};
        if (store.GetMetadataAt(idx, meta))
            return meta.lastWrite;
    }
    return store.MtimeFileTimeAt(idx);
}

struct ThreadScanState {
    uint32_t cachedVolumeIndex = 0xFFFFFFFFu;
    uint32_t dirCacheEpoch = 1;
    std::array<DirCacheEntry, kDirCacheSlots> dirCache{};
    std::unordered_map<uint32_t, std::string> dirPathUtf8Map;
    std::wstring scratchOrig;
    std::wstring scratchFolded;
    std::wstring scratchWideName;
    std::string scratchFoldedPathUtf8;
    std::vector<RawCandidate> heap;
    uint64_t totalMatches = 0;

    void AdvanceEpoch()
    {
        if (++dirCacheEpoch == 0) {
            dirCache.fill({});
            dirCacheEpoch = 1;
        }
        if (!dirPathUtf8Map.empty())
            dirPathUtf8Map.clear();
    }

    void ResetForQuery()
    {
        cachedVolumeIndex = 0xFFFFFFFFu;
        heap.clear();
        totalMatches = 0;
        AdvanceEpoch();
    }

    void SwitchVolume(uint32_t volumeIndex)
    {
        if (cachedVolumeIndex != volumeIndex) {
            cachedVolumeIndex = volumeIndex;
            AdvanceEpoch();
        }
    }
};

DirCacheEntry LookupDirInfo(const VolumeStore& store, uint32_t parentIndex, const PreparedContext& ctx, ThreadScanState& state)
{
    if (parentIndex == kInvalidRecordIndex)
        return DirCacheEntry{};
    const size_t slot = static_cast<size_t>((parentIndex ^ (parentIndex >> 12u)) & (kDirCacheSlots - 1u));
    DirCacheEntry& cached = state.dirCache[slot];
    if (cached.epoch == state.dirCacheEpoch && cached.parentIndex == parentIndex)
        return cached;

    DirCacheEntry entry{};
    entry.parentIndex = parentIndex;
    entry.epoch = state.dirCacheEpoch;
    if (store.BuildDirectoryPathByIndexInto(parentIndex, state.scratchOrig)) {
        entry.pathLen = static_cast<uint32_t>(state.scratchOrig.size());
        state.scratchFolded.resize(state.scratchOrig.size());
        for (size_t i = 0; i < state.scratchOrig.size(); ++i)
            state.scratchFolded[i] = FoldChar(state.scratchOrig[i]);
        entry.flags = ClassifyFoldedDirPath(state.scratchFolded, ctx);
        if (parentIndex == kRootParentIndex)
            entry.flags |= kDirFlagIsRoot;
    }
    cached = entry;
    return entry;
}

int32_t ScoreNameMatchUtf8(const VolumeStore& store, const FileRecord& rec, std::string_view foldedName, std::string_view foldedNeedle)
{
    if (foldedNeedle.empty())
        return kScoreSubstring;
    size_t pos = foldedName.find(foldedNeedle);
    if (pos == std::string_view::npos)
        return 0;
    if (pos == 0) {
        if (foldedName.size() == foldedNeedle.size())
            return kScoreExactName;
        if (foldedName[foldedNeedle.size()] == '.' && foldedName.rfind('.') == foldedNeedle.size())
            return kScoreExactStem;
        return kScorePrefix;
    }

    const bool isAscii = (rec.flags & kFlagAscii) != 0;
    const bool foldedSame = (rec.flags & kFlagFoldedSame) != 0;
    const std::string_view origName = foldedSame ? foldedName : store.OrigNameOf(rec);
    const bool sameSize = (origName.size() == foldedName.size());
    while (pos != std::string_view::npos) {
        if (isAscii || sameSize) {
            if (IsWordStartBoundaryAscii(origName, pos))
                return kScoreWordStart;
        } else {
            const char prev = foldedName[pos - 1];
            if (prev == ' ' || prev == '.' || prev == '_' || prev == '-')
                return kScoreWordStart;
        }
        pos = foldedName.find(foldedNeedle, pos + 1);
    }
    return kScoreSubstring;
}

bool MatchTermWildcardUtf8(const QueryTerm& term, std::string_view foldedName, bool nameAscii, std::wstring& scratchWide)
{
    if (term.isAscii && nameAscii)
        return MatchWildcardAscii(term.foldedUtf8, foldedName);
    scratchWide.clear();
    AppendUtf8AsWide(foldedName, nameAscii, scratchWide);
    return MatchWildcardFolded(term.folded, scratchWide);
}

bool EvaluateNonPathTerms(const VolumeStore& store, const FileRecord& rec, std::string_view foldedName, const ParsedQuery& query, ThreadScanState& state,
                          int32_t& nameTierScoreOut)
{
    int64_t positiveSum = 0;
    int32_t positiveCount = 0;
    const bool isFolder = (rec.flags & kFlagFolder) != 0;
    const bool nameAscii = (rec.flags & kFlagAscii) != 0;

    for (const QueryTerm& term : query.terms) {
        if (term.matchPath)
            continue;
        if ((term.kindScope == TermKindScope::FoldersOnly && !isFolder) || (term.kindScope == TermKindScope::FilesOnly && isFolder))
            continue;
        if (term.isExt) {
            if (MatchesExtensionListUtf8(rec, foldedName, term.extensionsUtf8) == term.negated)
                return false;
            continue;
        }
        if (term.hasWildcard) {
            if (MatchTermWildcardUtf8(term, foldedName, nameAscii, state.scratchWideName) == term.negated)
                return false;
            if (!term.negated) {
                positiveSum += kScoreSubstring;
                ++positiveCount;
            }
            continue;
        }
        if (term.negated) {
            if (foldedName.find(term.foldedUtf8) != std::string_view::npos)
                return false;
            continue;
        }
        int32_t tier = ScoreNameMatchUtf8(store, rec, foldedName, term.foldedUtf8);
        if (tier == 0 && term.allowPinyin && (rec.flags & kFlagHasCjk) != 0) {
            state.scratchWideName.clear();
            AppendUtf8AsWide(foldedName, false, state.scratchWideName);
            tier = ScorePinyinMatch(state.scratchWideName, term.folded);
        }
        if (tier == 0)
            return false;
        positiveSum += tier;
        ++positiveCount;
    }

    nameTierScoreOut = positiveCount > 0 ? static_cast<int32_t>(positiveSum / positiveCount) : kScoreSubstring;
    return true;
}

bool EvaluatePathTerms(const VolumeStore& store, const FileRecord& rec, std::string_view foldedName, const ParsedQuery& query, ThreadScanState& state)
{
    auto it = state.dirPathUtf8Map.find(rec.parentIndex);
    if (it == state.dirPathUtf8Map.end()) {
        std::string foldedDir;
        if (!store.BuildFoldedDirectoryPathUtf8ByIndexInto(rec.parentIndex, foldedDir))
            return false;
        if (state.dirPathUtf8Map.size() >= 65536)
            state.dirPathUtf8Map.clear();
        it = state.dirPathUtf8Map.emplace(rec.parentIndex, std::move(foldedDir)).first;
    }

    state.scratchFoldedPathUtf8.assign(it->second);
    state.scratchFoldedPathUtf8.push_back('\\');
    state.scratchFoldedPathUtf8.append(foldedName);
    const bool isFolder = (rec.flags & kFlagFolder) != 0;
    const bool pathAscii = (rec.flags & kFlagAscii) != 0 && IsAsciiUtf8(it->second);

    return std::ranges::all_of(query.terms, [&state, isFolder, pathAscii](const QueryTerm& term) {
        if (!term.matchPath)
            return true;
        if ((term.kindScope == TermKindScope::FoldersOnly && !isFolder) || (term.kindScope == TermKindScope::FilesOnly && isFolder))
            return true;
        const bool matched = term.hasWildcard ? MatchTermWildcardUtf8(term, state.scratchFoldedPathUtf8, pathAscii, state.scratchWideName) :
                                                (state.scratchFoldedPathUtf8.find(term.foldedUtf8) != std::string::npos);
        return matched != term.negated;
    });
}

int32_t ComputeRecordFrecencyBonus(const VolumeStore& store, const FileRecord& rec, std::string_view foldedName, const PreparedContext& ctx,
                                   ThreadScanState& state)
{
    if (ctx.frecency == nullptr || !ctx.frecency->MightMatchLeaf(foldedName))
        return 0;
    auto it = state.dirPathUtf8Map.find(rec.parentIndex);
    if (it == state.dirPathUtf8Map.end()) {
        std::string foldedDir;
        if (!store.BuildFoldedDirectoryPathUtf8ByIndexInto(rec.parentIndex, foldedDir))
            return 0;
        if (state.dirPathUtf8Map.size() >= 65536)
            state.dirPathUtf8Map.clear();
        it = state.dirPathUtf8Map.emplace(rec.parentIndex, std::move(foldedDir)).first;
    }
    state.scratchFoldedPathUtf8.assign(it->second);
    state.scratchFoldedPathUtf8.push_back('\\');
    state.scratchFoldedPathUtf8.append(foldedName);
    return ctx.frecency->BonusForFoldedPath(state.scratchFoldedPathUtf8, ctx.nowFileTime);
}

int32_t ComputeRecordScore(const FileRecord& rec, std::string_view foldedName, uint64_t lastWrite, int32_t nameTierScore, uint16_t pathFlags,
                           uint32_t fullPathLen, const PreparedContext& ctx)
{
    int32_t score = nameTierScore;
    if ((pathFlags & kDirFlagNoise) != 0)
        score -= kPenaltyNoisePath;
    else if ((pathFlags & kDirFlagModerateNoise) != 0)
        score -= kPenaltyModerateNoisePath;
    else if ((pathFlags & kDirFlagUserPrimary) != 0)
        score += kBoostUserFolderPrimary;
    else if ((pathFlags & kDirFlagUserGeneral) != 0)
        score += kBoostUserFolderGeneral;

    if (!ctx.exemptBuildPenalty && (rec.flags & kFlagBuildExt) != 0)
        score -= kPenaltyBuildExt;
    if ((rec.flags & kFlagFolder) == 0 && rec.extLen > 0 && rec.extLen < foldedName.size()) {
        if (rec.extLen == 2 && !ctx.exemptPfPenalty && foldedName.substr(foldedName.size() - 2) == "pf") {
            score -= kPenaltyNoiseExt;
        } else if (rec.extLen == 3) {
            const std::string_view ext = foldedName.substr(foldedName.size() - 3);
            if ((!ctx.exemptMuiPenalty && ext == "mui") || (!ctx.exemptLnkPenalty && (pathFlags & kDirFlagAllowLnk) == 0 && ext == "lnk"))
                score -= kPenaltyNoiseExt;
        }
    }
    if ((rec.flags & (kFlagHidden | kFlagSystem)) != 0)
        score -= kPenaltyHiddenSystem;

    score += ComputeRecencyBonus(lastWrite, ctx.nowFileTime);
    score -= static_cast<int32_t>(std::min<uint32_t>(fullPathLen, 500u) * 4u);
    return score;
}

void PushBoundedCandidate(std::vector<RawCandidate>& heap, const RawCandidate& cand, size_t keepLimit, CandidateOrder order)
{
    const auto better = CandidateComparator(order);
    if (heap.size() < keepLimit) {
        heap.push_back(cand);
        std::ranges::push_heap(heap, better);
        return;
    }
    if (better(cand, heap.front())) {
        std::ranges::pop_heap(heap, better);
        heap.back() = cand;
        std::ranges::push_heap(heap, better);
    }
}

void ScanStoreRange(const VolumeStore& store, uint32_t volumeIndex, size_t begin, size_t end, const ParsedQuery& query, const PreparedContext& ctx,
                    size_t keepLimit, ThreadScanState& state)
{
    state.SwitchVolume(volumeIndex);
    const auto& records = store.Records();
    const bool hasSizeFilters = !query.sizeFilters.empty();
    const bool hasDateFilters = !ctx.resolvedDateFilters.empty();
    const CandidateOrder order = ResolveCandidateOrder(ctx);

    for (size_t i = begin; i < end; ++i) {
        const FileRecord& rec = records[i];
        const bool isFolder = (rec.flags & kFlagFolder) != 0;
        if ((isFolder && !query.allowFolders) || (!isFolder && !query.allowFiles))
            continue;
        if (hasSizeFilters && !MatchesSizeFilters(store, static_cast<uint32_t>(i), isFolder, query.sizeFilters))
            continue;
        uint64_t lastWrite = 0;
        if (hasDateFilters) {
            lastWrite = RecordLastWrite(store, rec, static_cast<uint32_t>(i));
            if (!MatchesDateFilters(lastWrite, ctx.resolvedDateFilters))
                continue;
        }

        const std::string_view foldedName = store.FoldedNameOf(rec);
        int32_t nameTierScore = kScoreSubstring;
        if (!EvaluateNonPathTerms(store, rec, foldedName, query, state, nameTierScore))
            continue;

        const DirCacheEntry dirInfo = LookupDirInfo(store, rec.parentIndex, ctx, state);
        if ((dirInfo.flags & kDirFlagReachable) == 0)
            continue;

        const uint16_t finalFlags = RefineFlagsForChild(store, rec.parentIndex, dirInfo.flags, foldedName, (rec.flags & kFlagAscii) != 0, isFolder, ctx,
                                                        state.scratchOrig, state.scratchFolded);
        if (ctx.enforcePrivacy && (finalFlags & kDirFlagBlocked) != 0)
            continue;

        if (query.hasPathTerms && !EvaluatePathTerms(store, rec, foldedName, query, state))
            continue;

        ++state.totalMatches;
        if (!hasDateFilters)
            lastWrite = RecordLastWrite(store, rec, static_cast<uint32_t>(i));
        const uint32_t fullPathLen = dirInfo.pathLen + 1u + rec.nameLen;
        int32_t score = ComputeRecordScore(rec, foldedName, lastWrite, nameTierScore, finalFlags, fullPathLen, ctx);
        score += ComputeRecordFrecencyBonus(store, rec, foldedName, ctx, state);
        const bool isUserPrimary = (finalFlags & kDirFlagUserPrimary) != 0 && (finalFlags & (kDirFlagNoise | kDirFlagModerateNoise)) == 0;
        PushBoundedCandidate(state.heap, RawCandidate{volumeIndex, static_cast<uint32_t>(i), lastWrite, fullPathLen, score, isUserPrimary}, keepLimit, order);
    }
}

bool PassesTypoPrefix3FilterWide(std::wstring_view name, std::wstring_view foldedNeedle)
{
    const wchar_t n0 = FoldChar(name[0]);
    const wchar_t n1 = FoldChar(name[1]);
    const wchar_t n2 = FoldChar(name[2]);
    const wchar_t q0 = foldedNeedle[0];
    const wchar_t q1 = foldedNeedle[1];
    const wchar_t q2 = foldedNeedle[2];
    if (n0 == q0)
        return n1 == q1 || n1 == q2 || n2 == q1 || n2 == q2;
    return (n1 == q1 && n2 == q2) || (n0 == q1 && n1 == q2) || (n1 == q0 && n2 == q1) || (n0 == q1 && n1 == q0 && n2 == q2);
}

bool IsDamerauDistLe1Ascii(std::string_view a, std::string_view b)
{
    const size_t n = a.size();
    const size_t m = b.size();
    if (n > m + 1 || m > n + 1)
        return false;
    size_t i = 0;
    const size_t minLen = std::min(n, m);
    while (i < minLen && a[i] == b[i])
        ++i;
    if (i == minLen)
        return true;
    if (n == m) {
        if (i + 1 < n && a[i] == b[i + 1] && a[i + 1] == b[i])
            return a.substr(i + 2) == b.substr(i + 2);
        return a.substr(i + 1) == b.substr(i + 1);
    }
    if (n == m + 1)
        return a.substr(i + 1) == b.substr(i);
    return a.substr(i) == b.substr(i + 1);
}

bool IsTypoPrefixBoundaryOkAscii(std::string_view foldedName, std::string_view origName, size_t endPos, size_t matchedTail)
{
    if (matchedTail >= 1 || endPos >= foldedName.size())
        return true;
    const char c = foldedName[endPos];
    return c == '.' || c == '-' || c == '_' || c == ' ' || IsWordStartBoundaryAscii(origName, endPos);
}

bool IsDamerauPrefixDistLe1Ascii(std::string_view foldedName, std::string_view origName, std::string_view needle)
{
    const size_t m = needle.size();
    if (m < 5 || foldedName.size() + 1 < m)
        return false;
    size_t i = 0;
    const size_t minLen = std::min(foldedName.size(), m);
    while (i < minLen && foldedName[i] == needle[i])
        ++i;
    if (i == m)
        return true;

    if (i + 1 < foldedName.size() && i + 1 < m && foldedName[i] == needle[i + 1] && foldedName[i + 1] == needle[i]) {
        if (foldedName.substr(i + 2).starts_with(needle.substr(i + 2)))
            return true;
    }
    if (i < foldedName.size()) {
        const std::string_view tail = needle.substr(i + 1);
        if (foldedName.substr(i + 1).starts_with(tail) && IsTypoPrefixBoundaryOkAscii(foldedName, origName, i + 1 + tail.size(), tail.size()))
            return true;
    }
    if (i < foldedName.size()) {
        const std::string_view tail = needle.substr(i);
        if (foldedName.substr(i + 1).starts_with(tail) && IsTypoPrefixBoundaryOkAscii(foldedName, origName, i + 1 + tail.size(), tail.size()))
            return true;
    }
    const std::string_view tail = needle.substr(i + 1);
    return foldedName.substr(i).starts_with(tail) && IsTypoPrefixBoundaryOkAscii(foldedName, origName, i + tail.size(), tail.size());
}

bool IsTypoPrefixBoundaryOkWide(std::wstring_view name, size_t endPos, size_t matchedTail)
{
    if (matchedTail >= 1 || endPos >= name.size())
        return true;
    const wchar_t c = name[endPos];
    return c == L'.' || c == L'-' || c == L'_' || c == L' ' || IsWordStartBoundary(name, endPos);
}

bool IsDamerauPrefixDistLe1Wide(std::wstring_view name, std::wstring_view needle)
{
    const size_t m = needle.size();
    if (m < 5 || name.size() + 1 < m)
        return false;
    size_t i = 0;
    const size_t minLen = std::min(name.size(), m);
    while (i < minLen && FoldChar(name[i]) == needle[i])
        ++i;
    if (i == m)
        return true;

    if (i + 1 < name.size() && i + 1 < m && FoldChar(name[i]) == needle[i + 1] && FoldChar(name[i + 1]) == needle[i]) {
        if (StartsWithFolded(name.substr(i + 2), needle.substr(i + 2)))
            return true;
    }
    if (i < name.size()) {
        const std::wstring_view tail = needle.substr(i + 1);
        if (StartsWithFolded(name.substr(i + 1), tail) && IsTypoPrefixBoundaryOkWide(name, i + 1 + tail.size(), tail.size()))
            return true;
    }
    if (i < name.size()) {
        const std::wstring_view tail = needle.substr(i);
        if (StartsWithFolded(name.substr(i + 1), tail) && IsTypoPrefixBoundaryOkWide(name, i + 1 + tail.size(), tail.size()))
            return true;
    }
    const std::wstring_view tail = needle.substr(i + 1);
    return StartsWithFolded(name.substr(i), tail) && IsTypoPrefixBoundaryOkWide(name, i + tail.size(), tail.size());
}

int32_t ScoreTypoNameMatchUtf8(const VolumeStore& store, const FileRecord& rec, std::string_view foldedName, const QueryTerm& term, std::wstring& scratchWide)
{
    if (term.isAscii && (rec.flags & kFlagAscii) != 0) {
        const std::string_view needle = term.foldedUtf8;
        if (needle.size() < kMinTypoNeedleLen || foldedName.size() + 1 < needle.size())
            return 0;
        const char n0 = foldedName[0];
        const char n1 = foldedName[1];
        const char n2 = foldedName[2];
        const char q0 = needle[0];
        const char q1 = needle[1];
        const char q2 = needle[2];
        const bool prefixOk = (n0 == q0) ? (n1 == q1 || n1 == q2 || n2 == q1 || n2 == q2) :
                                           ((n1 == q1 && n2 == q2) || (n0 == q1 && n1 == q2) || (n1 == q0 && n2 == q1) || (n0 == q1 && n1 == q0 && n2 == q2));
        if (!prefixOk)
            return 0;
        if (IsDamerauDistLe1Ascii(foldedName, needle))
            return kScoreTypoExactName;
        if ((rec.flags & kFlagFolder) == 0 && rec.extLen > 0 && static_cast<size_t>(rec.extLen) + 1 < foldedName.size()) {
            const std::string_view stem = foldedName.substr(0, foldedName.size() - rec.extLen - 1);
            if (IsDamerauDistLe1Ascii(stem, needle))
                return kScoreTypoExactStem;
        }
        const std::string_view origName = (rec.flags & kFlagFoldedSame) != 0 ? foldedName : store.OrigNameOf(rec);
        if (IsDamerauPrefixDistLe1Ascii(foldedName, origName, needle))
            return kScoreTypoPrefix;
        return 0;
    }

    if (term.folded.size() < kMinTypoNeedleLen)
        return 0;
    scratchWide.clear();
    AppendUtf8AsWide(store.OrigNameOf(rec), (rec.flags & kFlagAscii) != 0, scratchWide);
    if (scratchWide.size() + 1 < term.folded.size() || !PassesTypoPrefix3FilterWide(scratchWide, term.folded))
        return 0;
    if (IsDamerauDistanceAtMostOne(scratchWide, term.folded))
        return kScoreTypoExactName;
    if ((rec.flags & kFlagFolder) == 0) {
        const size_t dot = scratchWide.rfind(L'.');
        if (dot != std::wstring::npos && dot > 0) {
            if (IsDamerauDistanceAtMostOne(std::wstring_view(scratchWide).substr(0, dot), term.folded))
                return kScoreTypoExactStem;
        }
    }
    if (IsDamerauPrefixDistLe1Wide(scratchWide, term.folded))
        return kScoreTypoPrefix;
    return 0;
}

struct TypoScanPlan {
    size_t minRequiredNameBytes = 0;
    uint32_t requiredExtLenMask = 0;
    const QueryTerm* primaryTypoTerm = nullptr;
    char q0 = 0;
    char q1 = 0;
    char q2 = 0;
    bool asciiPrimary = false;
    bool allowExactFallback = false;
};

uint32_t ExtensionTermLenMask(const std::vector<std::string>& extensionsUtf8)
{
    uint32_t mask = 0;
    for (const std::string& ext : extensionsUtf8) {
        if (ext.empty() || ext.size() > 31)
            return 0;
        mask |= (1u << static_cast<uint32_t>(ext.size()));
    }
    return mask;
}

bool BuildTypoScanPlan(const ParsedQuery& query, TypoScanPlan& out)
{
    out = {};
    size_t positiveTextTerms = 0;
    uint32_t extMask = 0xFFFFFFFFu;
    bool hasExtRestriction = false;

    for (const QueryTerm& term : query.terms) {
        if (term.negated || term.matchPath)
            continue;
        if (term.isExt) {
            const uint32_t termMask = ExtensionTermLenMask(term.extensionsUtf8);
            if (termMask != 0) {
                extMask &= termMask;
                hasExtRestriction = true;
            }
            continue;
        }
        if (term.hasWildcard)
            continue;
        ++positiveTextTerms;
        if (term.folded.size() >= kMinTypoNeedleLen) {
            if (term.isAscii)
                out.minRequiredNameBytes = std::max(out.minRequiredNameBytes, term.foldedUtf8.size() - 1);
            if (out.primaryTypoTerm == nullptr || term.folded.size() > out.primaryTypoTerm->folded.size())
                out.primaryTypoTerm = &term;
        }
    }

    if (out.primaryTypoTerm == nullptr)
        return false;
    out.requiredExtLenMask = hasExtRestriction ? extMask : 0u;
    out.allowExactFallback = positiveTextTerms > 1;
    out.asciiPrimary = out.primaryTypoTerm->isAscii && out.primaryTypoTerm->foldedUtf8.size() >= 3;
    if (out.asciiPrimary) {
        out.q0 = out.primaryTypoTerm->foldedUtf8[0];
        out.q1 = out.primaryTypoTerm->foldedUtf8[1];
        out.q2 = out.primaryTypoTerm->foldedUtf8[2];
    }
    return true;
}

bool PassesHoistedTypoPrefilterAscii(std::string_view foldedName, const TypoScanPlan& plan)
{
    const char n0 = foldedName[0];
    const char n1 = foldedName[1];
    if (n0 != plan.q0 && n0 != plan.q1 && n1 != plan.q0 && n1 != plan.q1)
        return false;
    const char n2 = foldedName[2];
    if (n0 == plan.q0)
        return n1 == plan.q1 || n1 == plan.q2 || n2 == plan.q1 || n2 == plan.q2;
    return (n1 == plan.q1 && n2 == plan.q2) || (n0 == plan.q1 && n1 == plan.q2) || (n1 == plan.q0 && n2 == plan.q1) ||
           (n0 == plan.q1 && n1 == plan.q0 && n2 == plan.q2);
}

bool TermAppliesToKind(TermKindScope scope, bool isFolder)
{
    return (scope != TermKindScope::FoldersOnly || isFolder) && (scope != TermKindScope::FilesOnly || !isFolder);
}

bool MatchesAllExtTerms(const FileRecord& rec, std::string_view foldedName, const ParsedQuery& query, bool isFolder)
{
    return std::ranges::all_of(query.terms, [&rec, foldedName, isFolder](const QueryTerm& term) {
        if (term.matchPath || !term.isExt || !TermAppliesToKind(term.kindScope, isFolder))
            return true;
        return MatchesExtensionListUtf8(rec, foldedName, term.extensionsUtf8) != term.negated;
    });
}

int32_t ScorePositiveTermTypo(const VolumeStore& store, const FileRecord& rec, std::string_view foldedName, const QueryTerm& term, bool allowExactFallback,
                              ThreadScanState& state)
{
    int32_t tier = ScoreTypoNameMatchUtf8(store, rec, foldedName, term, state.scratchWideName);
    if (tier != 0 || (!allowExactFallback && term.folded.size() >= kMinTypoNeedleLen))
        return tier;
    tier = ScoreNameMatchUtf8(store, rec, foldedName, term.foldedUtf8);
    if (tier == 0 && term.allowPinyin && (rec.flags & kFlagHasCjk) != 0) {
        state.scratchWideName.clear();
        AppendUtf8AsWide(foldedName, false, state.scratchWideName);
        tier = ScorePinyinMatch(state.scratchWideName, term.folded);
    }
    return tier;
}

bool EvaluateNonPathTermsTypo(const VolumeStore& store, const FileRecord& rec, std::string_view foldedName, const ParsedQuery& query, bool allowExactFallback,
                              ThreadScanState& state, int32_t& nameTierScoreOut)
{
    const bool isFolder = (rec.flags & kFlagFolder) != 0;
    if (!MatchesAllExtTerms(rec, foldedName, query, isFolder))
        return false;

    const bool nameAscii = (rec.flags & kFlagAscii) != 0;
    int64_t positiveSum = 0;
    int32_t positiveCount = 0;
    for (const QueryTerm& term : query.terms) {
        if (term.matchPath || term.isExt || !TermAppliesToKind(term.kindScope, isFolder))
            continue;
        if (term.hasWildcard) {
            if (MatchTermWildcardUtf8(term, foldedName, nameAscii, state.scratchWideName) == term.negated)
                return false;
            if (!term.negated) {
                positiveSum += kScoreSubstring;
                ++positiveCount;
            }
            continue;
        }
        if (term.negated) {
            if (foldedName.find(term.foldedUtf8) != std::string_view::npos)
                return false;
            continue;
        }
        const int32_t tier = ScorePositiveTermTypo(store, rec, foldedName, term, allowExactFallback, state);
        if (tier == 0)
            return false;
        positiveSum += tier;
        ++positiveCount;
    }

    nameTierScoreOut = positiveCount > 0 ? static_cast<int32_t>(positiveSum / positiveCount) : kScoreSubstring;
    return true;
}

void ScanStoreRangeTypo(const VolumeStore& store, uint32_t volumeIndex, size_t begin, size_t end, const ParsedQuery& query, const PreparedContext& ctx,
                        size_t keepLimit, const TypoScanPlan& plan, const std::vector<uint64_t>& excludeKeys, ThreadScanState& state)
{
    state.SwitchVolume(volumeIndex);
    const auto& records = store.Records();
    const uint32_t extLenMask = plan.requiredExtLenMask;
    const size_t minBytes = plan.minRequiredNameBytes;
    const bool singleAsciiFast = !plan.allowExactFallback && plan.asciiPrimary;
    const bool hasSizeFilters = !query.sizeFilters.empty();
    const bool hasDateFilters = !ctx.resolvedDateFilters.empty();
    const CandidateOrder order = ResolveCandidateOrder(ctx);

    for (size_t i = begin; i < end; ++i) {
        const FileRecord& rec = records[i];
        if (rec.nameLen < minBytes)
            continue;
        const bool isFolder = (rec.flags & kFlagFolder) != 0;
        if ((isFolder && !query.allowFolders) || (!isFolder && !query.allowFiles))
            continue;
        if (extLenMask != 0 && (isFolder || rec.extLen == 0 || rec.extLen > 31 || ((extLenMask & (1u << rec.extLen)) == 0)))
            continue;
        if (hasSizeFilters && !MatchesSizeFilters(store, static_cast<uint32_t>(i), isFolder, query.sizeFilters))
            continue;
        uint64_t lastWrite = 0;
        if (hasDateFilters) {
            lastWrite = RecordLastWrite(store, rec, static_cast<uint32_t>(i));
            if (!MatchesDateFilters(lastWrite, ctx.resolvedDateFilters))
                continue;
        }

        const std::string_view foldedName = store.FoldedNameOf(rec);
        if (singleAsciiFast && (rec.flags & kFlagAscii) != 0 && !PassesHoistedTypoPrefilterAscii(foldedName, plan))
            continue;

        int32_t nameTierScore = kScoreSubstring;
        if (!EvaluateNonPathTermsTypo(store, rec, foldedName, query, plan.allowExactFallback, state, nameTierScore))
            continue;

        const uint64_t key = (static_cast<uint64_t>(volumeIndex) << 32u) | static_cast<uint32_t>(i);
        if (std::ranges::find(excludeKeys, key) != excludeKeys.end())
            continue;

        const DirCacheEntry dirInfo = LookupDirInfo(store, rec.parentIndex, ctx, state);
        if ((dirInfo.flags & kDirFlagReachable) == 0)
            continue;

        const uint16_t finalFlags = RefineFlagsForChild(store, rec.parentIndex, dirInfo.flags, foldedName, (rec.flags & kFlagAscii) != 0, isFolder, ctx,
                                                        state.scratchOrig, state.scratchFolded);
        if (ctx.enforcePrivacy && (finalFlags & kDirFlagBlocked) != 0)
            continue;

        if (query.hasPathTerms && !EvaluatePathTerms(store, rec, foldedName, query, state))
            continue;

        ++state.totalMatches;
        if (!hasDateFilters)
            lastWrite = RecordLastWrite(store, rec, static_cast<uint32_t>(i));
        const uint32_t fullPathLen = dirInfo.pathLen + 1u + rec.nameLen;
        int32_t score = ComputeRecordScore(rec, foldedName, lastWrite, nameTierScore, finalFlags, fullPathLen, ctx);
        score += ComputeRecordFrecencyBonus(store, rec, foldedName, ctx, state);
        const bool isUserPrimary = (finalFlags & kDirFlagUserPrimary) != 0 && (finalFlags & (kDirFlagNoise | kDirFlagModerateNoise)) == 0;
        PushBoundedCandidate(state.heap, RawCandidate{volumeIndex, static_cast<uint32_t>(i), lastWrite, fullPathLen, score, isUserPrimary}, keepLimit, order);
    }
}

struct WorkSlice {
    uint32_t volumeIndex = 0;
    size_t begin = 0;
    size_t end = 0;
};

std::vector<WorkSlice> BuildWorkSlices(const std::vector<const VolumeStore*>& stores, size_t numThreads)
{
    std::vector<WorkSlice> slices;
    for (uint32_t v = 0; v < static_cast<uint32_t>(stores.size()); ++v) {
        if (!stores[v] || stores[v]->Empty())
            continue;
        const size_t n = stores[v]->Size();
        const size_t chunks = std::min(numThreads, (n + 8191) / 8192);
        const size_t step = (n + chunks - 1) / chunks;
        for (size_t start = 0; start < n; start += step)
            slices.push_back(WorkSlice{v, start, std::min(n, start + step)});
    }
    return slices;
}

void MergeThreadStates(std::vector<ThreadScanState>& states, size_t activeThreads, size_t keepLimit, CandidateOrder order, std::vector<RawCandidate>& merged,
                       uint64_t& totalMatchesInOut)
{
    for (size_t t = 0; t < activeThreads; ++t) {
        totalMatchesInOut += states[t].totalMatches;
        for (const RawCandidate& c : states[t].heap)
            PushBoundedCandidate(merged, c, keepLimit, order);
    }
}

void PrepareTypoPassState(std::vector<ThreadScanState>& states, size_t activeThreads, const std::vector<RawCandidate>& merged,
                          std::vector<uint64_t>& excludeKeysOut)
{
    excludeKeysOut.reserve(merged.size());
    for (const RawCandidate& c : merged)
        excludeKeysOut.push_back((static_cast<uint64_t>(c.volumeIndex) << 32u) | c.recordIndex);
    for (size_t t = 0; t < activeThreads; ++t) {
        states[t].heap.clear();
        states[t].totalMatches = 0;
    }
}

std::vector<ThreadScanState>& SharedParallelScanStates(size_t needed)
{
    static std::vector<ThreadScanState> states;
    if (states.size() < needed)
        states.resize(needed);
    return states;
}

void RunScanPasses(const std::vector<const VolumeStore*>& stores, const std::vector<WorkSlice>& slices, size_t activeThreads, const ParsedQuery& query,
                   const PreparedContext& prep, size_t keepLimit, std::vector<RawCandidate>& merged, uint64_t& totalMatchesOut)
{
    TypoScanPlan typoPlan;
    const bool canTypo = BuildTypoScanPlan(query, typoPlan);
    const CandidateOrder order = ResolveCandidateOrder(prep);

    if (activeThreads <= 1) {
        thread_local ThreadScanState singleState;
        singleState.ResetForQuery();
        for (const WorkSlice& s : slices)
            ScanStoreRange(*stores[s.volumeIndex], s.volumeIndex, s.begin, s.end, query, prep, keepLimit, singleState);
        totalMatchesOut += singleState.totalMatches;
        for (const RawCandidate& c : singleState.heap)
            PushBoundedCandidate(merged, c, keepLimit, order);
        if (canTypo && totalMatchesOut < kTypoFallbackTriggerMaxHits) {
            std::vector<uint64_t> excludeKeys;
            excludeKeys.reserve(merged.size());
            for (const RawCandidate& c : merged)
                excludeKeys.push_back((static_cast<uint64_t>(c.volumeIndex) << 32u) | c.recordIndex);
            singleState.heap.clear();
            singleState.totalMatches = 0;
            for (const WorkSlice& s : slices)
                ScanStoreRangeTypo(*stores[s.volumeIndex], s.volumeIndex, s.begin, s.end, query, prep, keepLimit, typoPlan, excludeKeys, singleState);
            totalMatchesOut += singleState.totalMatches;
            for (const RawCandidate& c : singleState.heap)
                PushBoundedCandidate(merged, c, keepLimit, order);
        }
        return;
    }

    QueryWorkerPool& pool = QueryWorkerPool::Instance();
    const auto sessionLock = pool.AcquireSession();
    const size_t threads = std::min(activeThreads, pool.MaxThreads());
    std::vector<ThreadScanState>& states = SharedParallelScanStates(threads);
    for (size_t t = 0; t < threads; ++t)
        states[t].ResetForQuery();

    pool.ParallelRunLocked(threads, [&](size_t t) {
        for (size_t idx = t; idx < slices.size(); idx += threads) {
            const WorkSlice& s = slices[idx];
            ScanStoreRange(*stores[s.volumeIndex], s.volumeIndex, s.begin, s.end, query, prep, keepLimit, states[t]);
        }
    });
    MergeThreadStates(states, threads, keepLimit, order, merged, totalMatchesOut);

    if (canTypo && totalMatchesOut < kTypoFallbackTriggerMaxHits) {
        std::vector<uint64_t> excludeKeys;
        PrepareTypoPassState(states, threads, merged, excludeKeys);
        pool.ParallelRunLocked(threads, [&](size_t t) {
            for (size_t idx = t; idx < slices.size(); idx += threads) {
                const WorkSlice& s = slices[idx];
                ScanStoreRangeTypo(*stores[s.volumeIndex], s.volumeIndex, s.begin, s.end, query, prep, keepLimit, typoPlan, excludeKeys, states[t]);
            }
        });
        MergeThreadStates(states, threads, keepLimit, order, merged, totalMatchesOut);
    }
}

void ApplyKindDirective(std::wstring_view body, bool negated, bool isFolderDirective, ParsedQuery& out)
{
    if (body.empty()) {
        if (isFolderDirective) {
            if (negated)
                out.allowFolders = false;
            else
                out.allowFiles = false;
        } else {
            if (negated)
                out.allowFiles = false;
            else
                out.allowFolders = false;
        }
        return;
    }
    if (negated) {
        AddTextTerm(body, true, out, isFolderDirective ? TermKindScope::FoldersOnly : TermKindScope::FilesOnly);
        return;
    }
    if (isFolderDirective)
        out.allowFiles = false;
    else
        out.allowFolders = false;
    AddTextTerm(body, false, out);
}

} // namespace

ParsedQuery ParseQuery(std::wstring_view raw)
{
    ParsedQuery out;
    const std::vector<std::wstring> tokens = TokenizeRawQuery(raw);
    for (const std::wstring& token : tokens) {
        std::wstring_view view(token);
        bool negated = false;
        if (!view.empty() && view.front() == L'!') {
            negated = true;
            view.remove_prefix(1);
        }
        if (view.empty())
            continue;

        if (StartsWithFolded(view, L"folder:")) {
            ApplyKindDirective(view.substr(7), negated, true, out);
            continue;
        }
        if (StartsWithFolded(view, L"file:")) {
            ApplyKindDirective(view.substr(5), negated, false, out);
            continue;
        }
        if (StartsWithFolded(view, L"ext:")) {
            ParseExtTerm(view.substr(4), negated, out);
            continue;
        }
        if (StartsWithFolded(view, L"size:")) {
            SizeFilter sf{};
            if (ParseSizeFilter(view.substr(5), negated, sf)) {
                out.sizeFilters.push_back(sf);
                continue;
            }
        }
        if (StartsWithFolded(view, L"dm:")) {
            DateFilter df{};
            if (ParseDateFilter(view.substr(3), negated, df)) {
                out.dateFilters.push_back(df);
                continue;
            }
        }
        AddTextTerm(view, negated, out);
    }

    out.empty = out.terms.empty() && out.sizeFilters.empty() && out.dateFilters.empty() && out.allowFiles && out.allowFolders;
    return out;
}

bool IsBroadQuery(const ParsedQuery& query)
{
    if (query.empty)
        return false;
    return std::ranges::none_of(query.terms, [](const QueryTerm& t) { return !t.negated && !t.isExt && !t.hasWildcard; });
}

size_t RecommendedCandidatePool(const ParsedQuery& query, size_t maxResults)
{
    const size_t clamped = std::clamp<size_t>(maxResults, 1, 512);
    if (IsBroadQuery(query))
        return std::clamp<size_t>(std::max<size_t>(clamped * 4, 400), clamped, 512);
    return std::clamp<size_t>(std::max<size_t>(clamped * 2, 100), clamped, 256);
}

bool MatchWildcardFolded(std::wstring_view foldedPattern, std::wstring_view origText)
{
    size_t p = 0;
    size_t t = 0;
    size_t starP = std::wstring_view::npos;
    size_t starT = 0;

    while (t < origText.size()) {
        if (p < foldedPattern.size() && (foldedPattern[p] == L'?' || foldedPattern[p] == FoldChar(origText[t]))) {
            ++p;
            ++t;
        } else if (p < foldedPattern.size() && foldedPattern[p] == L'*') {
            starP = p++;
            starT = t;
        } else if (starP != std::wstring_view::npos) {
            p = starP + 1;
            t = ++starT;
        } else {
            return false;
        }
    }
    while (p < foldedPattern.size() && foldedPattern[p] == L'*')
        ++p;
    return p == foldedPattern.size();
}

int32_t ComputeRecencyBonus(uint64_t lastWriteFileTime, uint64_t nowFileTime)
{
    if (lastWriteFileTime == 0 || nowFileTime == 0)
        return 0;
    if (lastWriteFileTime >= nowFileTime)
        return 3000;
    const double diffSeconds = static_cast<double>(nowFileTime - lastWriteFileTime) / 10000000.0;
    const double ageDays = diffSeconds / 86400.0;
    return static_cast<int32_t>(3000.0 / (1.0 + std::log2(1.0 + ageDays)));
}

int32_t ScoreNameMatch(std::wstring_view origName, std::wstring_view foldedNeedle)
{
    if (foldedNeedle.empty())
        return kScoreSubstring;
    size_t pos = FindFolded(origName, foldedNeedle, 0);
    if (pos == std::wstring_view::npos)
        return 0;
    if (pos == 0) {
        if (origName.size() == foldedNeedle.size())
            return kScoreExactName;
        if (origName[foldedNeedle.size()] == L'.' && origName.rfind(L'.') == foldedNeedle.size())
            return kScoreExactStem;
        return kScorePrefix;
    }
    while (pos != std::wstring_view::npos) {
        if (IsWordStartBoundary(origName, pos))
            return kScoreWordStart;
        pos = FindFolded(origName, foldedNeedle, pos + 1);
    }
    return kScoreSubstring;
}

bool IsDamerauDistanceAtMostOne(std::wstring_view origText, std::wstring_view foldedTarget)
{
    const size_t n = origText.size();
    const size_t m = foldedTarget.size();
    if (n > m + 1 || m > n + 1)
        return false;
    size_t i = 0;
    const size_t minLen = std::min(n, m);
    while (i < minLen && FoldChar(origText[i]) == foldedTarget[i])
        ++i;
    if (i == minLen)
        return true;
    if (n == m) {
        if (i + 1 < n && FoldChar(origText[i]) == foldedTarget[i + 1] && FoldChar(origText[i + 1]) == foldedTarget[i])
            return EqualsFolded(origText.substr(i + 2), foldedTarget.substr(i + 2));
        return EqualsFolded(origText.substr(i + 1), foldedTarget.substr(i + 1));
    }
    if (n == m + 1)
        return EqualsFolded(origText.substr(i + 1), foldedTarget.substr(i));
    return EqualsFolded(origText.substr(i), foldedTarget.substr(i + 1));
}

bool IsPathBlockedForPrivacy(std::wstring_view foldedPath, std::wstring_view foldedUserProfile, std::wstring_view foldedProfilesRoot)
{
    if (ContainsPathSegment(foldedPath, L"\\system volume information"))
        return true;
    if (foldedProfilesRoot.empty())
        return false;
    if (foldedPath.size() <= foldedProfilesRoot.size() + 1)
        return false;
    if (!foldedPath.starts_with(foldedProfilesRoot) || foldedPath[foldedProfilesRoot.size()] != L'\\')
        return false;

    const size_t segStart = foldedProfilesRoot.size() + 1;
    const size_t segEnd = foldedPath.find(L'\\', segStart);
    const std::wstring_view userSeg = (segEnd == std::wstring_view::npos) ? foldedPath.substr(segStart) : foldedPath.substr(segStart, segEnd - segStart);
    if (userSeg == L"public")
        return false;
    if (!foldedUserProfile.empty() && IsUnderPrefix(foldedPath, foldedUserProfile))
        return false;
    return true;
}

bool IsNoisePath(std::wstring_view foldedPath)
{
    if (ContainsFeishuAha(foldedPath))
        return true;
    return std::ranges::any_of(kNoiseSegments, [foldedPath](std::wstring_view seg) { return ContainsPathSegment(foldedPath, seg); });
}

size_t QueryWorkerPoolSpawnCount() { return QueryWorkerPool::Instance().SpawnCount(); }

SearchResult ExecuteQuery(const std::vector<const VolumeStore*>& stores, const ParsedQuery& query, const QueryContext& context)
{
    SearchResult result;
    if (query.empty || (!query.allowFiles && !query.allowFolders))
        return result;

    size_t totalRecords = 0;
    for (const VolumeStore* store : stores) {
        if (store)
            totalRecords += store->Size();
    }
    if (totalRecords == 0)
        return result;

    const PreparedContext prep = PrepareContext(context, query);
    const size_t keepLimit = prep.isBroadQuery ? std::clamp<size_t>(std::max<size_t>(prep.maxResults * 2, 400), prep.maxResults, 1024) :
                                                 std::clamp<size_t>(prep.maxResults * 2, prep.maxResults, 512);

    size_t numThreads = 1;
    if (totalRecords >= kParallelThreshold) {
        const size_t poolMax = QueryWorkerPool::Instance().MaxThreads();
        const size_t cap = context.maxThreads > 0 ? std::min(context.maxThreads, poolMax) : poolMax;
        numThreads = std::max<size_t>(1, cap);
    }

    const std::vector<WorkSlice> slices = BuildWorkSlices(stores, numThreads);
    const size_t activeThreads = std::min(numThreads, slices.size());

    std::vector<RawCandidate> merged;
    RunScanPasses(stores, slices, activeThreads, query, prep, keepLimit, merged, result.totalMatches);

    const CandidateOrder order = ResolveCandidateOrder(prep);
    std::ranges::sort(merged, CandidateComparator(order));
    result.items.reserve(std::min(merged.size(), prep.maxResults));
    for (const RawCandidate& c : merged) {
        const VolumeStore& store = *stores[c.volumeIndex];
        const FileRecord& rec = store.Records()[c.recordIndex];
        std::wstring fullPath;
        if (!store.BuildPathInto(rec, fullPath))
            continue;
        if (prep.enforcePrivacy && IsPathBlockedForPrivacy(FoldString(fullPath), prep.foldedUserProfile, prep.foldedProfilesRoot))
            continue;

        FileMetadata meta{};
        const bool hasMeta = store.GetMetadataAt(c.recordIndex, meta);
        SearchHit hit;
        hit.path = std::move(fullPath);
        hit.frn = store.FrnAt(c.recordIndex);
        hit.size = hasMeta ? meta.size : 0;
        hit.lastWrite = hasMeta ? meta.lastWrite : store.MtimeFileTimeAt(c.recordIndex);
        hit.volumeIndex = c.volumeIndex;
        hit.score = c.score;
        hit.folder = (rec.flags & kFlagFolder) != 0;
        hit.hasMetadata = hasMeta;
        result.items.push_back(std::move(hit));
        if (result.items.size() >= prep.maxResults)
            break;
    }

    std::ranges::sort(result.items, prep.sortMode == QuerySortMode::NewestFirst ? HitBetterNewest : HitBetter);
    return result;
}

SearchResult ExecuteQuery(const VolumeStore& store, std::wstring_view rawQuery, const QueryContext& context)
{
    const ParsedQuery parsed = ParseQuery(rawQuery);
    const std::vector<const VolumeStore*> stores = {&store};
    return ExecuteQuery(stores, parsed, context);
}

} // namespace atrium::index
