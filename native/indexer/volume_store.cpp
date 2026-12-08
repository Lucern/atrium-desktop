#include "volume_store.h"

#include "pinyin_table.h"

#include <windows.h>

#include <algorithm>
#include <array>

namespace atrium::index {

namespace {

constexpr size_t kMaxParentDepth = 128;
constexpr size_t kMaxPendingRenames = 64;
constexpr size_t kAsciiStackLimit = 512;

constexpr std::array<std::string_view, 12> kBuildIntermediateExtsUtf8 = {
    "pdb", "obj", "tlog", "ilk", "pch", "idb", "iobj", "ipdb", "lastbuildstate", "recipe", "tmp", "log",
};

constexpr std::array<std::wstring_view, 12> kBuildIntermediateExts = {
    L"pdb", L"obj", L"tlog", L"ilk", L"pch", L"idb", L"iobj", L"ipdb", L"lastbuildstate", L"recipe", L"tmp", L"log",
};

struct PathPartUtf8 {
    std::string_view text;
    bool isAscii = false;
};

} // namespace

uint8_t ComputeExtensionLength(std::wstring_view name, bool isFolder)
{
    if (isFolder || name.size() < 2)
        return 0;
    const size_t dot = name.rfind(L'.');
    if (dot == std::wstring_view::npos || dot == 0 || dot + 1 >= name.size())
        return 0;
    const size_t len = name.size() - dot - 1;
    return len <= 255 ? static_cast<uint8_t>(len) : 0;
}

uint8_t ComputeExtensionLengthUtf8(std::string_view foldedName, bool isFolder)
{
    if (isFolder || foldedName.size() < 2)
        return 0;
    const size_t dot = foldedName.rfind('.');
    if (dot == std::string_view::npos || dot == 0 || dot + 1 >= foldedName.size())
        return 0;
    const size_t len = foldedName.size() - dot - 1;
    return len <= 255 ? static_cast<uint8_t>(len) : 0;
}

bool IsBuildIntermediateExtension(std::wstring_view ext)
{
    if (ext.empty() || ext.size() > 14)
        return false;
    return std::ranges::any_of(kBuildIntermediateExts, [ext](std::wstring_view candidate) { return EqualsFolded(ext, candidate); });
}

bool IsBuildIntermediateExtensionUtf8(std::string_view foldedExt)
{
    if (foldedExt.empty() || foldedExt.size() > 14)
        return false;
    return std::ranges::any_of(kBuildIntermediateExtsUtf8, [foldedExt](std::string_view candidate) { return foldedExt == candidate; });
}

uint8_t FlagsFromWin32Attributes(uint32_t win32Attributes, bool hasMetadata)
{
    uint8_t flags = 0;
    if ((win32Attributes & FILE_ATTRIBUTE_DIRECTORY) != 0)
        flags |= kFlagFolder;
    if ((win32Attributes & FILE_ATTRIBUTE_HIDDEN) != 0)
        flags |= kFlagHidden;
    if ((win32Attributes & FILE_ATTRIBUTE_SYSTEM) != 0)
        flags |= kFlagSystem;
    if (hasMetadata)
        flags |= kFlagHasMetadata;
    return flags;
}

std::wstring NormalizeVolumeRoot(std::wstring_view rootPath)
{
    std::wstring out(rootPath);
    while (!out.empty() && (out.back() == L'\\' || out.back() == L'/'))
        out.pop_back();
    return out;
}

VolumeStore::VolumeStore(std::wstring_view rootPath, uint64_t rootFrn, uint32_t volumeSerial)
    : rootPath_(NormalizeVolumeRoot(rootPath)),
      foldedRootPathUtf8_(EncodeUtf8(FoldString(rootPath_))),
      rootFrn_(rootFrn),
      volumeSerial_(volumeSerial)
{
}

void VolumeStore::Reset(std::wstring_view rootPath, uint64_t rootFrn, uint32_t volumeSerial)
{
    Clear();
    rootPath_ = NormalizeVolumeRoot(rootPath);
    foldedRootPathUtf8_ = EncodeUtf8(FoldString(rootPath_));
    rootFrn_ = rootFrn;
    volumeSerial_ = volumeSerial;
}

void VolumeStore::Clear()
{
    records_.clear();
    frns_.clear();
    mtimeMinutes_.clear();
    size32_.clear();
    largeSizes_.reset();
    denseMetadata_.clear();
    sparseMetadata_.reset();
    buckets_.clear();
    tombstones_ = 0;
    pool_.Clear();
    bulkParentFrns_.clear();
    bulkBuilding_ = false;
    unresolvedParents_.clear();
    pendingRenames_.clear();
    journalId_ = 0;
    nextUsn_ = 0;
}

void VolumeStore::Reserve(size_t expectedRecords, bool expectDenseMetadata, bool expectCompactSizes)
{
    if (expectedRecords == 0)
        return;
    records_.reserve(expectedRecords);
    frns_.reserve(expectedRecords);
    mtimeMinutes_.reserve(expectedRecords);
    if (expectDenseMetadata)
        denseMetadata_.reserve(expectedRecords);
    if (expectCompactSizes)
        size32_.reserve(expectedRecords);
    EnsureBucketCapacity(expectedRecords);
    pool_.ReserveBytes(expectedRecords * 24u);
}

void VolumeStore::ShrinkToFit()
{
    records_.shrink_to_fit();
    frns_.shrink_to_fit();
    mtimeMinutes_.shrink_to_fit();
    size32_.shrink_to_fit();
    denseMetadata_.shrink_to_fit();
    pool_.ShrinkToFit();
}

void VolumeStore::BeginBulkBuild(size_t expectedRecords)
{
    bulkBuilding_ = true;
    bulkParentFrns_.clear();
    if (expectedRecords > 0)
        bulkParentFrns_.reserve(expectedRecords);
    if (!records_.empty()) {
        bulkParentFrns_.resize(records_.size(), 0ULL);
        for (size_t i = 0; i < records_.size(); ++i)
            bulkParentFrns_[i] = ParentFrnOf(records_[i]);
    }
}

void VolumeStore::FinishBulkBuild()
{
    if (!bulkBuilding_)
        return;
    bulkBuilding_ = false;
    unresolvedParents_.clear();
    const size_t n = std::min(records_.size(), bulkParentFrns_.size());
    for (size_t i = 0; i < n; ++i) {
        const uint64_t pFrn = bulkParentFrns_[i];
        if (pFrn == rootFrn_) {
            records_[i].parentIndex = kRootParentIndex;
        } else {
            const uint32_t pIdx = FindIndex(pFrn);
            records_[i].parentIndex = pIdx;
            if (pIdx == kInvalidRecordIndex && pFrn != 0)
                unresolvedParents_[static_cast<uint32_t>(i)] = pFrn;
        }
    }
    std::vector<uint64_t>().swap(bulkParentFrns_);
}

void VolumeStore::AdoptBulkData(BulkVolumeData&& data)
{
    Clear();
    rootPath_ = NormalizeVolumeRoot(data.rootPath);
    foldedRootPathUtf8_ = EncodeUtf8(FoldString(rootPath_));
    rootFrn_ = data.rootFrn;
    volumeSerial_ = data.volumeSerial;
    journalId_ = data.journalId;
    nextUsn_ = data.nextUsn;

    records_ = std::move(data.records);
    frns_ = std::move(data.frns);
    mtimeMinutes_ = std::move(data.mtimeMinutes);
    if (mtimeMinutes_.size() < records_.size())
        mtimeMinutes_.resize(records_.size(), 0u);
    size32_ = std::move(data.size32);
    largeSizes_ = std::move(data.largeSizes);
    denseMetadata_ = std::move(data.denseMetadata);
    sparseMetadata_ = std::move(data.sparseMetadata);
    pool_.AdoptBulkData(std::move(data.poolBytes));

    if (!records_.empty())
        EnsureBucketCapacity(records_.size());
}

uint64_t VolumeStore::HashFrn(uint64_t frn)
{
    uint64_t h = frn;
    h ^= h >> 30u;
    h *= 0xbf58476d1ce4e5b9ULL;
    h ^= h >> 27u;
    h *= 0x94d049bb133111ebULL;
    h ^= h >> 31u;
    return h;
}

void VolumeStore::EnsureBucketCapacity(size_t neededEntries)
{
    const size_t minBuckets = neededEntries < 16 ? 32 : ((neededEntries * 10) / 6) + 1;
    if (buckets_.size() >= minBuckets && (records_.size() + tombstones_ + 1) * 10 < buckets_.size() * 7)
        return;
    size_t target = 32;
    while (target < minBuckets)
        target <<= 1u;
    Rehash(target);
}

void VolumeStore::Rehash(size_t newBucketCount)
{
    buckets_.assign(newBucketCount, kEmptySlot);
    tombstones_ = 0;
    const auto n = static_cast<uint32_t>(frns_.size());
    for (uint32_t i = 0; i < n; ++i)
        InsertBucket(frns_[i], i);
}

void VolumeStore::InsertBucket(uint64_t frn, uint32_t recordIndex)
{
    const size_t mask = buckets_.size() - 1;
    size_t slot = static_cast<size_t>(HashFrn(frn)) & mask;
    for (;;) {
        const uint32_t cur = buckets_[slot];
        if (cur == kEmptySlot || cur == kTombstoneSlot) {
            if (cur == kTombstoneSlot && tombstones_ > 0)
                --tombstones_;
            buckets_[slot] = recordIndex;
            return;
        }
        slot = (slot + 1) & mask;
    }
}

size_t VolumeStore::FindBucketSlot(uint64_t frn) const
{
    if (buckets_.empty())
        return buckets_.size();
    const size_t mask = buckets_.size() - 1;
    size_t slot = static_cast<size_t>(HashFrn(frn)) & mask;
    for (;;) {
        const uint32_t cur = buckets_[slot];
        if (cur == kEmptySlot)
            return buckets_.size();
        if (cur != kTombstoneSlot && frns_[cur] == frn)
            return slot;
        slot = (slot + 1) & mask;
    }
}

size_t VolumeStore::FindBucketSlotForIndex(uint64_t frn, uint32_t recordIndex) const
{
    if (buckets_.empty())
        return buckets_.size();
    const size_t mask = buckets_.size() - 1;
    size_t slot = static_cast<size_t>(HashFrn(frn)) & mask;
    for (;;) {
        const uint32_t cur = buckets_[slot];
        if (cur == kEmptySlot)
            return buckets_.size();
        if (cur == recordIndex)
            return slot;
        slot = (slot + 1) & mask;
    }
}

void VolumeStore::CollectIndicesForFrn(uint64_t frn, std::vector<uint32_t>& out) const
{
    out.clear();
    if (buckets_.empty())
        return;
    const size_t mask = buckets_.size() - 1;
    size_t slot = static_cast<size_t>(HashFrn(frn)) & mask;
    for (;;) {
        const uint32_t cur = buckets_[slot];
        if (cur == kEmptySlot)
            return;
        if (cur != kTombstoneSlot && frns_[cur] == frn)
            out.push_back(cur);
        slot = (slot + 1) & mask;
    }
}

uint32_t VolumeStore::ResolveParentIndex(uint64_t parentFrn) const
{
    if (parentFrn == rootFrn_)
        return kRootParentIndex;
    return FindIndex(parentFrn);
}

void VolumeStore::SetRecordParent(uint32_t idx, uint64_t parentFrn)
{
    if (bulkBuilding_) {
        if (bulkParentFrns_.size() <= idx)
            bulkParentFrns_.resize(static_cast<size_t>(idx) + 1u, 0ULL);
        bulkParentFrns_[idx] = parentFrn;
        records_[idx].parentIndex = kInvalidRecordIndex;
        return;
    }
    const uint32_t pIdx = ResolveParentIndex(parentFrn);
    records_[idx].parentIndex = pIdx;
    if (pIdx == kInvalidRecordIndex)
        unresolvedParents_[idx] = parentFrn;
    else
        unresolvedParents_.erase(idx);
}

void VolumeStore::ResolveWaitingChildren(uint64_t folderFrn, uint32_t folderIdx)
{
    if (bulkBuilding_ || unresolvedParents_.empty())
        return;
    for (auto it = unresolvedParents_.begin(); it != unresolvedParents_.end();) {
        if (it->second == folderFrn) {
            if (it->first < records_.size())
                records_[it->first].parentIndex = folderIdx;
            it = unresolvedParents_.erase(it);
        } else {
            ++it;
        }
    }
}

VolumeStore::EncodedName VolumeStore::EncodeAndAppendName(std::wstring_view name, uint8_t baseFlags)
{
    if (name.size() > 16383)
        name = name.substr(0, 16383);

    const bool isFolder = (baseFlags & kFlagFolder) != 0;
    uint8_t flags = static_cast<uint8_t>(baseFlags & static_cast<uint8_t>(~(kFlagBuildExt | kFlagHasCjk | kFlagAscii | kFlagFoldedSame)));

    // Fast stack-only ASCII path (~97% of Windows filenames): zero heap allocs, zero Win32 calls.
    if (name.size() <= kAsciiStackLimit) {
        bool ascii = true;
        bool same = true;
        std::array<char, kAsciiStackLimit> foldedBuf{};
        std::array<char, kAsciiStackLimit> origBuf{};
        for (size_t i = 0; i < name.size(); ++i) {
            const wchar_t c = name[i];
            if (static_cast<uint16_t>(c) >= 128u) {
                ascii = false;
                break;
            }
            const auto b = static_cast<char>(c);
            origBuf[i] = b;
            if (b >= 'A' && b <= 'Z') {
                foldedBuf[i] = static_cast<char>(b + 32);
                same = false;
            } else {
                foldedBuf[i] = b;
            }
        }
        if (ascii) {
            const std::string_view foldedView(foldedBuf.data(), name.size());
            const std::string_view origView(origBuf.data(), name.size());
            const uint8_t extLen = ComputeExtensionLengthUtf8(foldedView, isFolder);
            flags |= kFlagAscii;
            if (same)
                flags |= kFlagFoldedSame;
            if (!isFolder && extLen > 0 && extLen < foldedView.size() && IsBuildIntermediateExtensionUtf8(foldedView.substr(foldedView.size() - extLen)))
                flags |= kFlagBuildExt;

            EncodedName enc{};
            enc.offset = pool_.AppendFoldedAndOrig(foldedView, origView, true, same);
            enc.foldedLen = static_cast<uint16_t>(foldedView.size());
            enc.finalFlags = flags;
            enc.extLen = extLen;
            return enc;
        }
    }

    // General UTF-16 -> UTF-8 path (CJK / Unicode / rare >512-char names).
    const std::string origUtf8 = EncodeUtf8(name);
    const std::wstring foldedWide = FoldString(name);
    const std::string foldedUtf8 = EncodeUtf8(foldedWide);
    const bool isAscii = IsAsciiUtf8(origUtf8) && IsAsciiUtf8(foldedUtf8) && origUtf8.size() == foldedUtf8.size();
    const bool same = (foldedUtf8 == origUtf8);

    std::string_view foldedView(foldedUtf8);
    std::string_view origView(origUtf8);
    if (foldedView.size() > 65535u)
        foldedView = foldedView.substr(0, 65535u);
    if (origView.size() > 65535u)
        origView = origView.substr(0, 65535u);

    const uint8_t extLen = ComputeExtensionLengthUtf8(foldedView, isFolder);
    if (isAscii)
        flags |= kFlagAscii;
    if (same)
        flags |= kFlagFoldedSame;
    if (!isFolder && extLen > 0 && extLen < foldedView.size() && IsBuildIntermediateExtensionUtf8(foldedView.substr(foldedView.size() - extLen)))
        flags |= kFlagBuildExt;
    if (HasCjkIdeograph(name))
        flags |= kFlagHasCjk;

    EncodedName enc{};
    enc.offset = pool_.AppendFoldedAndOrig(foldedView, origView, isAscii, same);
    enc.foldedLen = static_cast<uint16_t>(foldedView.size());
    enc.finalFlags = flags;
    enc.extLen = extLen;
    return enc;
}

uint32_t VolumeStore::FindIndex(uint64_t frn) const
{
    const size_t slot = FindBucketSlot(frn);
    if (slot >= buckets_.size())
        return kInvalidRecordIndex;
    return buckets_[slot];
}

uint32_t VolumeStore::FindLinkIndex(uint64_t frn, uint64_t parentFrn, std::wstring_view name) const
{
    if (buckets_.empty())
        return kInvalidRecordIndex;
    const size_t mask = buckets_.size() - 1;
    size_t slot = static_cast<size_t>(HashFrn(frn)) & mask;
    const std::string foldedTarget = EncodeUtf8(FoldString(name));
    const uint32_t wantedParentIdx = bulkBuilding_ ? kInvalidRecordIndex : ResolveParentIndex(parentFrn);

    for (;;) {
        const uint32_t cur = buckets_[slot];
        if (cur == kEmptySlot)
            return kInvalidRecordIndex;
        if (cur != kTombstoneSlot && frns_[cur] == frn) {
            const FileRecord& rec = records_[cur];
            bool parentMatches = false;
            if (bulkBuilding_) {
                parentMatches = cur < bulkParentFrns_.size() && bulkParentFrns_[cur] == parentFrn;
            } else if (wantedParentIdx != kInvalidRecordIndex) {
                parentMatches = (rec.parentIndex == wantedParentIdx);
            } else if (rec.parentIndex == kInvalidRecordIndex) {
                const auto it = unresolvedParents_.find(cur);
                parentMatches = (it != unresolvedParents_.end() && it->second == parentFrn);
            }
            if (parentMatches && FoldedNameOf(rec) == foldedTarget)
                return cur;
        }
        slot = (slot + 1) & mask;
    }
}

size_t VolumeStore::CountLinks(uint64_t frn) const
{
    if (buckets_.empty())
        return 0;
    const size_t mask = buckets_.size() - 1;
    size_t slot = static_cast<size_t>(HashFrn(frn)) & mask;
    size_t count = 0;
    for (;;) {
        const uint32_t cur = buckets_[slot];
        if (cur == kEmptySlot)
            return count;
        if (cur != kTombstoneSlot && frns_[cur] == frn)
            ++count;
        slot = (slot + 1) & mask;
    }
}

const FileRecord* VolumeStore::Find(uint64_t frn) const
{
    const uint32_t idx = FindIndex(frn);
    return idx == kInvalidRecordIndex ? nullptr : &records_[idx];
}

uint64_t VolumeStore::ParentFrnOf(const FileRecord& rec) const
{
    if (rec.parentIndex == kRootParentIndex)
        return rootFrn_;
    if (rec.parentIndex < frns_.size())
        return frns_[rec.parentIndex];
    return 0ULL;
}

uint64_t VolumeStore::SizeAt(uint32_t recordIndex) const
{
    if (recordIndex >= records_.size())
        return 0;
    if (!denseMetadata_.empty())
        return denseMetadata_[recordIndex].size;
    if (sparseMetadata_) {
        const auto it = sparseMetadata_->find(frns_[recordIndex]);
        if (it != sparseMetadata_->end())
            return it->second.size;
    }
    if (recordIndex < size32_.size()) {
        const uint32_t s = size32_[recordIndex];
        if (s != kLargeSizeSentinel)
            return s;
        if (largeSizes_) {
            const auto it = largeSizes_->find(frns_[recordIndex]);
            if (it != largeSizes_->end())
                return it->second;
        }
    }
    return 0;
}

bool VolumeStore::HasSizeAt(uint32_t recordIndex) const
{
    if (recordIndex >= records_.size())
        return false;
    return (records_[recordIndex].flags & kFlagHasMetadata) != 0;
}

bool VolumeStore::GetMetadataAt(uint32_t recordIndex, FileMetadata& out) const
{
    if (recordIndex >= records_.size())
        return false;
    const FileRecord& rec = records_[recordIndex];
    if ((rec.flags & kFlagHasMetadata) == 0) {
        out = {};
        return false;
    }
    if (!denseMetadata_.empty()) {
        out = denseMetadata_[recordIndex];
        return true;
    }
    if (sparseMetadata_) {
        const auto it = sparseMetadata_->find(frns_[recordIndex]);
        if (it != sparseMetadata_->end()) {
            out = it->second;
            return true;
        }
    }
    if (recordIndex < size32_.size()) {
        out.size = SizeAt(recordIndex);
        out.lastWrite = MtimeFileTimeAt(recordIndex);
        return true;
    }
    out = {};
    return false;
}

bool VolumeStore::GetMetadata(uint64_t frn, FileMetadata& out) const
{
    const uint32_t idx = FindIndex(frn);
    if (idx == kInvalidRecordIndex)
        return false;
    return GetMetadataAt(idx, out);
}

uint64_t VolumeStore::MtimeFileTime(uint64_t frn) const
{
    const uint32_t idx = FindIndex(frn);
    if (idx == kInvalidRecordIndex)
        return 0;
    return MtimeFileTimeAt(idx);
}

void VolumeStore::StoreCompactSize(uint32_t recordIndex, uint64_t frn, uint64_t size)
{
    if (size32_.size() < records_.size())
        size32_.resize(records_.size(), 0u);
    if (size >= kLargeSizeSentinel) {
        size32_[recordIndex] = kLargeSizeSentinel;
        if (!largeSizes_)
            largeSizes_ = std::make_unique<std::unordered_map<uint64_t, uint64_t>>();
        (*largeSizes_)[frn] = size;
    } else {
        size32_[recordIndex] = static_cast<uint32_t>(size);
        if (largeSizes_)
            largeSizes_->erase(frn);
    }
}

void VolumeStore::StoreMetadata(uint32_t recordIndex, uint64_t frn, bool hasMetadata, uint64_t size, uint64_t lastWrite)
{
    if (!denseMetadata_.empty()) {
        denseMetadata_[recordIndex] = hasMetadata ? FileMetadata{size, lastWrite} : FileMetadata{};
        return;
    }
    if (hasMetadata) {
        if (!sparseMetadata_)
            sparseMetadata_ = std::make_unique<std::unordered_map<uint64_t, FileMetadata>>();
        (*sparseMetadata_)[frn] = FileMetadata{size, lastWrite};
        if (records_.size() >= 256 && sparseMetadata_->size() * 2 >= records_.size()) {
            denseMetadata_.assign(records_.size(), FileMetadata{});
            for (const auto& [keyFrn, meta] : *sparseMetadata_) {
                std::vector<uint32_t> idxs;
                CollectIndicesForFrn(keyFrn, idxs);
                for (const uint32_t idx : idxs)
                    denseMetadata_[idx] = meta;
            }
            sparseMetadata_.reset();
        }
    } else if (sparseMetadata_) {
        sparseMetadata_->erase(frn);
    }
}

void VolumeStore::UpdateRecordInPlace(uint32_t idx, uint64_t frn, uint64_t parentFrn, std::wstring_view name, uint8_t baseFlags, uint64_t size,
                                      uint64_t lastWrite)
{
    FileRecord& rec = records_[idx];
    const std::string newOrigUtf8 = EncodeUtf8(name);
    const std::string_view curOrig = OrigNameOf(rec);
    const bool nameChanged = (curOrig != newOrigUtf8);

    if (nameChanged) {
        const size_t freed = pool_.EntryBytes(rec.nameOffset, rec.nameLen, (rec.flags & kFlagAscii) != 0, (rec.flags & kFlagFoldedSame) != 0);
        pool_.NoteFreed(freed);
        const EncodedName enc = EncodeAndAppendName(name, baseFlags);
        rec.nameOffset = enc.offset;
        rec.nameLen = enc.foldedLen;
        rec.flags = enc.finalFlags;
        rec.extLen = enc.extLen;
    } else {
        const uint8_t preservedNameBits = static_cast<uint8_t>(rec.flags & (kFlagAscii | kFlagFoldedSame | kFlagHasCjk));
        const bool isFolder = (baseFlags & kFlagFolder) != 0;
        const std::string_view foldedView = FoldedNameOf(rec);
        rec.extLen = ComputeExtensionLengthUtf8(foldedView, isFolder);
        uint8_t nextFlags =
            static_cast<uint8_t>((baseFlags & static_cast<uint8_t>(~(kFlagBuildExt | kFlagHasCjk | kFlagAscii | kFlagFoldedSame))) | preservedNameBits);
        if (!isFolder && rec.extLen > 0 && rec.extLen < foldedView.size() &&
            IsBuildIntermediateExtensionUtf8(foldedView.substr(foldedView.size() - rec.extLen))) {
            nextFlags |= kFlagBuildExt;
        }
        rec.flags = nextFlags;
    }

    SetRecordParent(idx, parentFrn);
    const bool hasMeta = (rec.flags & kFlagHasMetadata) != 0;
    if (lastWrite != 0)
        mtimeMinutes_[idx] = FileTimeToMinutes(lastWrite);
    if (!size32_.empty())
        StoreCompactSize(idx, frn, hasMeta ? size : 0u);
    StoreMetadata(idx, frn, hasMeta, size, lastWrite);
    if ((rec.flags & kFlagFolder) != 0)
        ResolveWaitingChildren(frn, idx);
}

void VolumeStore::AppendNewRecord(uint64_t frn, uint64_t parentFrn, std::wstring_view name, uint8_t baseFlags, uint64_t size, uint64_t lastWrite)
{
    EnsureBucketCapacity(records_.size() + 1);
    const EncodedName enc = EncodeAndAppendName(name, baseFlags);
    const bool hasMeta = (enc.finalFlags & kFlagHasMetadata) != 0;

    FileRecord rec{};
    rec.parentIndex = kInvalidRecordIndex;
    rec.nameOffset = enc.offset;
    rec.nameLen = enc.foldedLen;
    rec.flags = enc.finalFlags;
    rec.extLen = enc.extLen;

    const auto newIdx = static_cast<uint32_t>(records_.size());
    records_.push_back(rec);
    frns_.push_back(frn);
    mtimeMinutes_.push_back(FileTimeToMinutes(lastWrite));
    if (!size32_.empty()) {
        size32_.push_back(0u);
        if (hasMeta)
            StoreCompactSize(newIdx, frn, size);
    }
    if (!denseMetadata_.empty())
        denseMetadata_.push_back(hasMeta ? FileMetadata{size, lastWrite} : FileMetadata{});
    InsertBucket(frn, newIdx);
    SetRecordParent(newIdx, parentFrn);
    if ((enc.finalFlags & kFlagFolder) != 0)
        ResolveWaitingChildren(frn, newIdx);
    if (denseMetadata_.empty() && hasMeta)
        StoreMetadata(newIdx, frn, true, size, lastWrite);
}

void VolumeStore::Upsert(uint64_t frn, uint64_t parentFrn, std::wstring_view name, uint8_t flags, uint64_t size, uint64_t lastWrite)
{
    const size_t linkCount = CountLinks(frn);
    if (linkCount == 1) {
        const uint32_t existingIdx = FindIndex(frn);
        UpdateRecordInPlace(existingIdx, frn, parentFrn, name, flags, size, lastWrite);
        return;
    }
    if (linkCount > 1) {
        const uint32_t linkIdx = FindLinkIndex(frn, parentFrn, name);
        if (linkIdx != kInvalidRecordIndex) {
            UpdateRecordInPlace(linkIdx, frn, parentFrn, name, flags, size, lastWrite);
            return;
        }
    }
    AppendNewRecord(frn, parentFrn, name, flags, size, lastWrite);
}

void VolumeStore::AddLink(uint64_t frn, uint64_t parentFrn, std::wstring_view name, uint8_t flags, uint64_t size, uint64_t lastWrite)
{
    const uint32_t existingIdx = FindLinkIndex(frn, parentFrn, name);
    if (existingIdx != kInvalidRecordIndex) {
        UpdateRecordInPlace(existingIdx, frn, parentFrn, name, flags, size, lastWrite);
        return;
    }
    AppendNewRecord(frn, parentFrn, name, flags, size, lastWrite);
}

void VolumeStore::AppendMftLink(uint64_t frn, uint64_t parentFrn, std::wstring_view name, uint8_t flags, uint64_t size, uint64_t lastWrite)
{
    EnsureBucketCapacity(records_.size() + 1);
    const EncodedName enc = EncodeAndAppendName(name, static_cast<uint8_t>(flags | kFlagHasMetadata));
    const bool isFolder = (enc.finalFlags & kFlagFolder) != 0;

    FileRecord rec{};
    rec.parentIndex = kInvalidRecordIndex;
    rec.nameOffset = enc.offset;
    rec.nameLen = enc.foldedLen;
    rec.flags = enc.finalFlags;
    rec.extLen = enc.extLen;

    const auto newIdx = static_cast<uint32_t>(records_.size());
    records_.push_back(rec);
    frns_.push_back(frn);
    mtimeMinutes_.push_back(FileTimeToMinutes(lastWrite));
    if (size32_.size() + 1 < records_.size())
        size32_.resize(records_.size() - 1, 0u);
    size32_.push_back(0u);
    StoreCompactSize(newIdx, frn, isFolder ? 0ULL : size);
    if (!denseMetadata_.empty())
        denseMetadata_.push_back(FileMetadata{isFolder ? 0ULL : size, lastWrite});
    InsertBucket(frn, newIdx);
    SetRecordParent(newIdx, parentFrn);
    if (isFolder)
        ResolveWaitingChildren(frn, newIdx);
}

bool VolumeStore::Rename(uint64_t frn, uint64_t newParentFrn, std::wstring_view newName, uint8_t flags)
{
    if (FindIndex(frn) == kInvalidRecordIndex)
        return false;
    Upsert(frn, newParentFrn, newName, flags, 0, 0);
    return true;
}

bool VolumeStore::RenameLink(uint64_t frn, uint64_t oldParentFrn, std::wstring_view oldName, uint64_t newParentFrn, std::wstring_view newName, uint8_t flags,
                             uint64_t lastWrite)
{
    const uint8_t strippedFlags = static_cast<uint8_t>(flags & static_cast<uint8_t>(~kFlagHasMetadata));

    uint32_t targetIdx = kInvalidRecordIndex;
    if (!oldName.empty())
        targetIdx = FindLinkIndex(frn, oldParentFrn, oldName);
    if (targetIdx == kInvalidRecordIndex && CountLinks(frn) == 1)
        targetIdx = FindIndex(frn);

    if (targetIdx != kInvalidRecordIndex) {
        const uint32_t dupIdx = FindLinkIndex(frn, newParentFrn, newName);
        if (dupIdx != kInvalidRecordIndex && dupIdx != targetIdx) {
            RemoveAt(targetIdx);
            const uint32_t liveIdx = FindLinkIndex(frn, newParentFrn, newName);
            if (liveIdx != kInvalidRecordIndex)
                UpdateRecordInPlace(liveIdx, frn, newParentFrn, newName, strippedFlags, 0, lastWrite);
        } else {
            UpdateRecordInPlace(targetIdx, frn, newParentFrn, newName, strippedFlags, 0, lastWrite);
        }
        InvalidateMetadataAndTouchMtime(frn, lastWrite);
        return true;
    }

    AddLink(frn, newParentFrn, newName, strippedFlags, 0, lastWrite);
    InvalidateMetadataAndTouchMtime(frn, lastWrite);
    return true;
}

bool VolumeStore::UpdateMetadata(uint64_t frn, uint64_t size, uint64_t lastWrite)
{
    std::vector<uint32_t> idxs;
    CollectIndicesForFrn(frn, idxs);
    if (idxs.empty())
        return false;
    const uint32_t mins = lastWrite != 0 ? FileTimeToMinutes(lastWrite) : 0u;
    for (const uint32_t idx : idxs) {
        records_[idx].flags |= kFlagHasMetadata;
        if (mins != 0)
            mtimeMinutes_[idx] = mins;
        if (!size32_.empty())
            StoreCompactSize(idx, frn, (records_[idx].flags & kFlagFolder) != 0 ? 0ULL : size);
        StoreMetadata(idx, frn, true, size, lastWrite);
    }
    return true;
}

bool VolumeStore::UpdateCompactMetadata(uint64_t frn, uint64_t size, uint64_t lastWrite)
{
    std::vector<uint32_t> idxs;
    CollectIndicesForFrn(frn, idxs);
    if (idxs.empty())
        return false;
    const uint32_t mins = lastWrite != 0 ? FileTimeToMinutes(lastWrite) : 0u;
    for (const uint32_t idx : idxs) {
        const bool isFolder = (records_[idx].flags & kFlagFolder) != 0;
        const uint64_t effectiveSize = isFolder ? 0ULL : size;
        records_[idx].flags |= kFlagHasMetadata;
        if (mins != 0)
            mtimeMinutes_[idx] = mins;
        if (!denseMetadata_.empty()) {
            denseMetadata_[idx] = FileMetadata{effectiveSize, lastWrite};
        } else {
            StoreCompactSize(idx, frn, effectiveSize);
            if (sparseMetadata_)
                sparseMetadata_->erase(frn);
        }
    }
    return true;
}

bool VolumeStore::InvalidateMetadataAndTouchMtime(uint64_t frn, uint64_t lastWriteFileTime)
{
    std::vector<uint32_t> idxs;
    CollectIndicesForFrn(frn, idxs);
    if (idxs.empty())
        return false;
    const uint32_t mins = lastWriteFileTime != 0 ? FileTimeToMinutes(lastWriteFileTime) : 0u;
    for (const uint32_t idx : idxs) {
        records_[idx].flags &= static_cast<uint8_t>(~kFlagHasMetadata);
        if (mins != 0)
            mtimeMinutes_[idx] = mins;
        if (!denseMetadata_.empty())
            denseMetadata_[idx] = {};
    }
    if (sparseMetadata_)
        sparseMetadata_->erase(frn);
    return true;
}

bool VolumeStore::UpdateMtime(uint64_t frn, uint64_t lastWriteFileTime)
{
    if (lastWriteFileTime == 0)
        return false;
    return UpdateMtimeMinutes(frn, FileTimeToMinutes(lastWriteFileTime));
}

bool VolumeStore::UpdateMtimeMinutes(uint64_t frn, uint32_t mtimeMinutes)
{
    if (mtimeMinutes == 0)
        return false;
    std::vector<uint32_t> idxs;
    CollectIndicesForFrn(frn, idxs);
    if (idxs.empty())
        return false;
    for (const uint32_t idx : idxs)
        mtimeMinutes_[idx] = mtimeMinutes;
    return true;
}

bool VolumeStore::RemoveAt(uint32_t idx)
{
    if (idx >= records_.size())
        return false;
    const uint64_t removedFrn = frns_[idx];
    const uint8_t removedFlags = records_[idx].flags;
    const size_t slot = FindBucketSlotForIndex(removedFrn, idx);
    if (slot >= buckets_.size())
        return false;

    const size_t freedBytes =
        pool_.EntryBytes(records_[idx].nameOffset, records_[idx].nameLen, (removedFlags & kFlagAscii) != 0, (removedFlags & kFlagFoldedSame) != 0);
    pool_.NoteFreed(freedBytes);
    buckets_[slot] = kTombstoneSlot;
    ++tombstones_;
    unresolvedParents_.erase(idx);

    const auto lastIdx = static_cast<uint32_t>(records_.size() - 1);
    uint8_t movedFlags = 0;
    if (idx != lastIdx) {
        const FileRecord moved = records_[lastIdx];
        const uint64_t movedFrn = frns_[lastIdx];
        movedFlags = moved.flags;
        records_[idx] = moved;
        frns_[idx] = movedFrn;
        mtimeMinutes_[idx] = mtimeMinutes_[lastIdx];
        if (!size32_.empty())
            size32_[idx] = size32_[lastIdx];
        if (!denseMetadata_.empty())
            denseMetadata_[idx] = denseMetadata_[lastIdx];
        if (bulkBuilding_ && lastIdx < bulkParentFrns_.size())
            bulkParentFrns_[idx] = bulkParentFrns_[lastIdx];
        if (const auto it = unresolvedParents_.find(lastIdx); it != unresolvedParents_.end()) {
            unresolvedParents_[idx] = it->second;
            unresolvedParents_.erase(it);
        }
        const size_t movedSlot = FindBucketSlotForIndex(movedFrn, lastIdx);
        if (movedSlot < buckets_.size())
            buckets_[movedSlot] = idx;
    }
    records_.pop_back();
    frns_.pop_back();
    mtimeMinutes_.pop_back();
    if (!size32_.empty())
        size32_.pop_back();
    if (!denseMetadata_.empty())
        denseMetadata_.pop_back();
    if (bulkBuilding_ && !bulkParentFrns_.empty())
        bulkParentFrns_.pop_back();

    // Maintain 32-bit parentIndex referential integrity whenever a folder is deleted or swap-moved.
    const bool removedFolder = (removedFlags & kFlagFolder) != 0;
    const bool movedFolder = (idx != lastIdx) && ((movedFlags & kFlagFolder) != 0);
    if (removedFolder || movedFolder) {
        for (FileRecord& rec : records_) {
            if (removedFolder && rec.parentIndex == idx)
                rec.parentIndex = kInvalidRecordIndex;
            else if (movedFolder && rec.parentIndex == lastIdx)
                rec.parentIndex = idx;
        }
    }

    if (CountLinks(removedFrn) == 0) {
        if (sparseMetadata_)
            sparseMetadata_->erase(removedFrn);
        if (largeSizes_)
            largeSizes_->erase(removedFrn);
    }

    if (buckets_.size() >= 64 && tombstones_ > buckets_.size() / 4)
        Rehash(buckets_.size());
    return true;
}

bool VolumeStore::Remove(uint64_t frn)
{
    bool removedAny = false;
    for (;;) {
        const uint32_t idx = FindIndex(frn);
        if (idx == kInvalidRecordIndex)
            break;
        if (!RemoveAt(idx))
            break;
        removedAny = true;
    }
    return removedAny;
}

bool VolumeStore::RemoveLink(uint64_t frn, uint64_t parentFrn, std::wstring_view name)
{
    if (name.empty())
        return Remove(frn);
    const uint32_t linkIdx = FindLinkIndex(frn, parentFrn, name);
    if (linkIdx != kInvalidRecordIndex)
        return RemoveAt(linkIdx);
    if (CountLinks(frn) == 1)
        return RemoveAt(FindIndex(frn));
    return false;
}

void VolumeStore::RecordPendingRename(uint64_t frn, uint64_t oldParentFrn, std::wstring_view oldName)
{
    if (oldName.empty())
        return;
    for (PendingRenameEntry& e : pendingRenames_) {
        if (e.frn == frn) {
            e.oldParentFrn = oldParentFrn;
            e.oldName.assign(oldName);
            return;
        }
    }
    if (pendingRenames_.size() >= kMaxPendingRenames)
        pendingRenames_.erase(pendingRenames_.begin());
    pendingRenames_.push_back(PendingRenameEntry{frn, oldParentFrn, std::wstring(oldName)});
}

bool VolumeStore::ConsumePendingRename(uint64_t frn, uint64_t& oldParentFrnOut, std::wstring& oldNameOut)
{
    for (auto it = pendingRenames_.begin(); it != pendingRenames_.end(); ++it) {
        if (it->frn == frn) {
            oldParentFrnOut = it->oldParentFrn;
            oldNameOut = std::move(it->oldName);
            pendingRenames_.erase(it);
            return true;
        }
    }
    return false;
}

void VolumeStore::ClearPendingRename(uint64_t frn)
{
    std::erase_if(pendingRenames_, [frn](const PendingRenameEntry& e) { return e.frn == frn; });
}

void VolumeStore::CompactPool()
{
    ByteStringPool fresh;
    size_t liveBytes = 0;
    for (const FileRecord& rec : records_)
        liveBytes += pool_.EntryBytes(rec.nameOffset, rec.nameLen, (rec.flags & kFlagAscii) != 0, (rec.flags & kFlagFoldedSame) != 0);
    fresh.ReserveBytes(liveBytes);
    const auto& raw = pool_.RawBytes();
    for (FileRecord& rec : records_) {
        const size_t entryBytes = pool_.EntryBytes(rec.nameOffset, rec.nameLen, (rec.flags & kFlagAscii) != 0, (rec.flags & kFlagFoldedSame) != 0);
        if (entryBytes > 0 && static_cast<size_t>(rec.nameOffset) + entryBytes <= raw.size())
            rec.nameOffset = fresh.AppendRaw(raw.data() + rec.nameOffset, entryBytes);
        else
            rec.nameOffset = 0;
    }
    pool_ = std::move(fresh);
}

bool VolumeStore::CompactPoolIfNeeded()
{
    const uint64_t total = pool_.TotalBytes();
    if (total == 0 || pool_.WastedBytes() <= total / 3)
        return false;
    CompactPool();
    return true;
}

bool VolumeStore::BuildDirectoryPathByIndexInto(uint32_t dirIndex, std::wstring& out) const
{
    out.clear();
    if (dirIndex == kRootParentIndex) {
        out = rootPath_;
        return true;
    }

    std::array<PathPartUtf8, kMaxParentDepth> parts{};
    size_t depth = 0;
    uint32_t cur = dirIndex;
    size_t estimatedChars = rootPath_.size();

    while (cur != kRootParentIndex) {
        if (depth >= kMaxParentDepth || cur >= records_.size())
            return false;
        const FileRecord& rec = records_[cur];
        if (rec.parentIndex == cur)
            return false;
        const std::string_view orig = OrigNameOf(rec);
        const bool isAscii = (rec.flags & kFlagAscii) != 0;
        parts[depth++] = PathPartUtf8{orig, isAscii};
        estimatedChars += 1 + orig.size();
        cur = rec.parentIndex;
    }

    out.reserve(estimatedChars);
    out.assign(rootPath_);
    for (size_t i = depth; i > 0; --i) {
        out.push_back(L'\\');
        AppendUtf8AsWide(parts[i - 1].text, parts[i - 1].isAscii, out);
    }
    return true;
}

bool VolumeStore::BuildFoldedDirectoryPathUtf8ByIndexInto(uint32_t dirIndex, std::string& out) const
{
    out.clear();
    if (dirIndex == kRootParentIndex) {
        out = foldedRootPathUtf8_;
        return true;
    }

    std::array<std::string_view, kMaxParentDepth> parts{};
    size_t depth = 0;
    uint32_t cur = dirIndex;
    size_t totalBytes = foldedRootPathUtf8_.size();

    while (cur != kRootParentIndex) {
        if (depth >= kMaxParentDepth || cur >= records_.size())
            return false;
        const FileRecord& rec = records_[cur];
        if (rec.parentIndex == cur)
            return false;
        const std::string_view folded = FoldedNameOf(rec);
        parts[depth++] = folded;
        totalBytes += 1 + folded.size();
        cur = rec.parentIndex;
    }

    out.reserve(totalBytes);
    out.assign(foldedRootPathUtf8_);
    for (size_t i = depth; i > 0; --i) {
        out.push_back('\\');
        out.append(parts[i - 1]);
    }
    return true;
}

bool VolumeStore::BuildDirectoryPathInto(uint64_t dirFrn, std::wstring& out) const
{
    if (dirFrn == rootFrn_) {
        out = rootPath_;
        return true;
    }
    return BuildDirectoryPathByIndexInto(FindIndex(dirFrn), out);
}

bool VolumeStore::BuildPathInto(const FileRecord& rec, std::wstring& out) const
{
    if (!BuildDirectoryPathByIndexInto(rec.parentIndex, out))
        return false;
    out.push_back(L'\\');
    AppendUtf8AsWide(OrigNameOf(rec), (rec.flags & kFlagAscii) != 0, out);
    return true;
}

std::wstring VolumeStore::BuildPathForRecord(const FileRecord& rec) const
{
    std::wstring path;
    if (!BuildPathInto(rec, path))
        return {};
    return path;
}

std::wstring VolumeStore::BuildPath(uint64_t frn) const
{
    if (frn == rootFrn_) {
        if (rootPath_.size() == 2 && rootPath_[1] == L':')
            return rootPath_ + L"\\";
        return rootPath_;
    }
    const FileRecord* rec = Find(frn);
    if (!rec)
        return {};
    return BuildPathForRecord(*rec);
}

size_t VolumeStore::MemoryBytes() const
{
    const size_t sparseBytes = sparseMetadata_ ? (sparseMetadata_->size() * (sizeof(uint64_t) + sizeof(FileMetadata) + 32)) : 0;
    const size_t largeBytes = largeSizes_ ? (largeSizes_->size() * (sizeof(uint64_t) * 2 + 32)) : 0;
    const size_t unresolvedBytes = unresolvedParents_.size() * (sizeof(uint32_t) + sizeof(uint64_t) + 24);
    return records_.capacity() * sizeof(FileRecord) + frns_.capacity() * sizeof(uint64_t) + mtimeMinutes_.capacity() * sizeof(uint32_t) +
           size32_.capacity() * sizeof(uint32_t) + denseMetadata_.capacity() * sizeof(FileMetadata) + sparseBytes + largeBytes + unresolvedBytes +
           buckets_.capacity() * sizeof(uint32_t) + pool_.MemoryBytes();
}

} // namespace atrium::index
