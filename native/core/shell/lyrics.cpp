#include "shell/lyrics.h"

#include "log.h"
#include "posted.h"

#include <winrt/Windows.Data.Json.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Security.Cryptography.h>
#include <winrt/Windows.Storage.Streams.h>
#include <winrt/Windows.Web.Http.h>
#include <winrt/Windows.Web.Http.Headers.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cmath>
#include <cwctype>
#include <map>
#include <mutex>
#include <optional>
#include <regex>
#include <thread>

namespace atrium {

namespace json = winrt::Windows::Data::Json;
namespace wf = winrt::Windows::Foundation;

namespace {

constexpr DWORD kGatherMs = 300;       // a new track's title, artist and length arrive one by one
constexpr ULONGLONG kRequestMs = 8000; // one request
constexpr int kTitleMs = 5000, kRestMs = 5000;

std::wstring Wide(std::string_view s)
{
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), int(s.size()), nullptr, 0);
    std::wstring out(size_t(std::max(n, 0)), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), int(s.size()), out.data(), n);
    return out;
}

bool IsWide(wchar_t ch) { return ch >= 0x2E80; } // written without spaces: each character is a word

int Number(std::wstring_view s) { return s.empty() ? 0 : int(std::wcstol(std::wstring(s).c_str(), nullptr, 10)); }

template<class Each> void ForLines(std::wstring_view text, Each each)
{
    while (!text.empty()) {
        const size_t end = text.find(L'\n');
        std::wstring_view line = text.substr(0, end);
        if (line.ends_with(L'\r'))
            line.remove_suffix(1);
        each(line);
        text = end == std::wstring_view::npos ? std::wstring_view{} : text.substr(end + 1);
    }
}

bool IsOffsetTag(std::wstring_view tag)
{
    return tag.size() >= 8 && std::ranges::equal(tag.substr(0, 7), std::wstring_view(L"offset:"), [](wchar_t a, wchar_t b) { return std::towlower(a) == b; });
}

// Standard LRC / KRC "[offset:±ms]": positive shifts lyrics earlier (subtracts from timestamps).
int ParseOffsetMs(std::wstring_view text, int fallback = 0)
{
    if (text.starts_with(L'\uFEFF'))
        text.remove_prefix(1);
    int offset = fallback;
    ForLines(text, [&](std::wstring_view line) {
        while (!line.empty()) {
            while (!line.empty() && iswspace(line.front()))
                line.remove_prefix(1);
            if (line.empty() || line.front() != L'[')
                break;
            const size_t close = line.find(L']');
            if (close == std::wstring_view::npos)
                break;
            const std::wstring_view tag = line.substr(1, close - 1);
            line.remove_prefix(close + 1);
            if (!IsOffsetTag(tag))
                continue;
            std::wstring_view value = tag.substr(7);
            while (!value.empty() && iswspace(value.front()))
                value.remove_prefix(1);
            while (!value.empty() && iswspace(value.back()))
                value.remove_suffix(1);
            if (value.empty())
                continue;
            wchar_t* end = nullptr;
            const std::wstring buf(value);
            errno = 0;
            const long parsed = std::wcstol(buf.c_str(), &end, 10);
            if (errno == 0 && end && end != buf.c_str() && *end == L'\0')
                offset = int(std::clamp<long>(parsed, -60000L, 60000L));
        }
    });
    return offset;
}

// "[start,length]" at the front of a line, taken off it.
bool TakeSpan(std::wstring_view& line, int& start, int& length)
{
    const size_t comma = line.find(L','), close = line.find(L']');
    if (!line.starts_with(L'[') || comma == std::wstring_view::npos || close == std::wstring_view::npos || comma > close || !iswdigit(line[1]))
        return false;
    start = Number(line.substr(1, comma - 1));
    length = Number(line.substr(comma + 1, close - comma - 1));
    line.remove_prefix(close + 1);
    return true;
}

void AddWord(LyricLine& line, int start, int length, std::wstring text)
{
    if (text.empty())
        return;
    if (length <= 0 && !line.words.empty()) // punctuation, untimed
        line.words.back().text += text;
    else
        line.words.push_back({start, start + length, std::move(text)});
}

// Both word formats: `tag` matches a word's times; the words follow their tags.
std::vector<LyricLine> ParseTagged(std::wstring_view text, const std::wregex& tag, bool fromLine)
{
    std::vector<LyricLine> lines;
    ForLines(text, [&](std::wstring_view raw) {
        LyricLine line;
        int length = 0;
        if (!TakeSpan(raw, line.startMs, length))
            return;
        line.endMs = line.startMs + length;
        const std::wstring rest(raw);
        for (std::wsregex_iterator it(rest.begin(), rest.end(), tag), end; it != end;) {
            const std::wsmatch m = *it;
            const auto from = m.suffix().first;
            ++it;
            const auto to = it == end ? rest.end() : (*it)[0].first;
            AddWord(line, Number(m[1].str()) + (fromLine ? line.startMs : 0), Number(m[2].str()), std::wstring(from, to));
        }
        lines.push_back(std::move(line)); // empty ones too: KRC's translations count them
    });
    return lines;
}

// For comparing names: simplified, lower case, what stands in brackets left out, letters and digits only.
std::wstring Fold(std::wstring_view s)
{
    std::wstring plain;
    int depth = 0;
    for (const wchar_t ch : s) {
        if (wcschr(L"([（【", ch))
            ++depth;
        else if (wcschr(L")]）】", ch))
            depth = std::max(0, depth - 1);
        else if (!depth)
            plain += ch;
    }
    if (const size_t dash = plain.find(L" - "); dash != std::wstring::npos && dash > 0)
        plain.resize(dash); // "- Remastered 2011"
    if (plain.empty())
        plain = s;
    std::wstring out(plain.size(), L'\0');
    LCMapStringEx(L"zh-CN", LCMAP_SIMPLIFIED_CHINESE | LCMAP_LOWERCASE, plain.data(), int(plain.size()), out.data(), int(out.size()), nullptr, nullptr, 0);
    std::erase_if(out, [](wchar_t ch) { return ch == 0 || !iswalnum(ch); });
    return out;
}

// How well a source's track fits the one playing; below kFits: another.
constexpr int kFits = 5;
int Score(const LyricsQuery& q, std::wstring_view title, std::wstring_view artist, int lengthMs)
{
    const std::wstring a = Fold(q.title), b = Fold(title);
    if (a.empty() || b.empty())
        return 0;
    int score = a == b ? 4 : a.find(b) != std::wstring::npos || b.find(a) != std::wstring::npos ? 2 : -10;
    const std::wstring by = Fold(artist);
    std::wstring name;
    bool same = false;
    for (const wchar_t ch : q.artist + L"/") {
        if (wcschr(L"/,&、;，", ch)) {
            const std::wstring one = Fold(name);
            same |= !one.empty() && !by.empty() && (by.find(one) != std::wstring::npos || one.find(by) != std::wstring::npos);
            name.clear();
        } else {
            name += ch;
        }
    }
    score += same ? 3 : 0;
    if (q.lengthMs > 0 && lengthMs > 0) {
        const int apart = std::abs(q.lengthMs - lengthMs);
        score += apart <= 2000 ? 2 : apart <= 5000 ? 0 : -10;
    }
    return score;
}

// The nearest translated line to each sung one.
void Translate(std::vector<LyricLine>& lines, const std::vector<LyricLine>& translated)
{
    for (LyricLine& line : lines) {
        const auto best = std::ranges::min_element(translated, {}, [&](const LyricLine& t) { return std::abs(t.startMs - line.startMs); });
        if (best != translated.end() && std::abs(best->startMs - line.startMs) < 600)
            line.translation = best->Text();
    }
}

std::wstring Escape(std::wstring_view s) { return wf::Uri::EscapeComponent(winrt::hstring(s)).c_str(); }

std::wstring Str(const json::JsonObject& o, const wchar_t* key)
{
    const auto v = o.TryLookup(key);
    if (!v)
        return {};
    return v.ValueType() == json::JsonValueType::String ? std::wstring(v.GetString()) :
           v.ValueType() == json::JsonValueType::Number ? std::to_wstring(int64_t(v.GetNumber())) :
                                                          std::wstring{};
}

json::JsonObject Object(const json::JsonObject& o, const wchar_t* key) { return o.GetNamedObject(key, json::JsonObject()); }

std::vector<LyricLine> ParseLrcWithOffset(std::wstring_view text, int fallbackOffset)
{
    static const std::wregex kTag(LR"(^\[(\d+):(\d+(?:[.:]\d+)?)\])");
    const int offset = ParseOffsetMs(text, fallbackOffset);
    std::vector<LyricLine> lines;
    ForLines(text, [&](std::wstring_view raw) {
        std::wstring rest(raw);
        std::vector<int> starts; // a repeated line has several
        for (std::wsmatch m; std::regex_search(rest, m, kTag);) {
            std::wstring seconds = m[2].str();
            std::ranges::replace(seconds, L':', L'.');
            const int start = Number(m[1].str()) * 60000 + int(std::lround(std::wcstod(seconds.c_str(), nullptr) * 1000));
            starts.push_back(std::max(0, start - offset));
            rest = m.suffix().str();
        }
        for (const int start : starts)
            lines.push_back({LyricLine::Kind::Sung, start, 0, {{start, 0, rest}}, {}});
    });
    std::ranges::stable_sort(lines, {}, &LyricLine::startMs);
    // The line's time shared out over its words by their length, at a singer's pace.
    for (size_t i = 0; i < lines.size(); ++i) {
        LyricLine& line = lines[i];
        const std::wstring all = line.words.front().text;
        std::vector<std::pair<std::wstring, float>> parts;
        for (const wchar_t ch : all) {
            if (IS_LOW_SURROGATE(ch) && !parts.empty() && IS_HIGH_SURROGATE(parts.back().first.back())) {
                parts.back().first += ch;
                continue;
            }
            const bool space = iswspace(ch) != 0, wide = IsWide(ch);
            const bool starts = parts.empty() || wide || (!space && (iswspace(parts.back().first.back()) || IsWide(parts.back().first.back())));
            if (starts && !space)
                parts.emplace_back(std::wstring(), wide ? 1.f : 0.5f);
            if (parts.empty())
                continue;
            parts.back().first += ch;
            parts.back().second += wide || space ? 0 : 0.14f;
        }
        float total = 0;
        for (const auto& part : parts)
            total += part.second;
        const int next = i + 1 < lines.size() ? lines[i + 1].startMs : line.startMs + 60000;
        const int sung = std::min(next - line.startMs, int(total * 420) + 500);
        line.endMs = line.startMs + sung;
        line.words.clear();
        float at = 0;
        for (auto& [word, share] : parts) {
            const int from = line.startMs + int(float(sung) * at / total);
            at += share;
            line.words.push_back({from, line.startMs + int(float(sung) * at / total), std::move(word)});
        }
    }
    return lines;
}

} // namespace

std::wstring LyricLine::Text() const
{
    std::wstring s;
    for (const LyricWord& w : words)
        s += w.text;
    return s;
}

std::vector<LyricLine> ParseYrc(std::wstring_view text)
{
    static const std::wregex kTag(LR"(\((\d+),(\d+),\d+\))");
    return ParseTagged(text, kTag, false);
}

std::vector<LyricLine> ParseKrc(std::wstring_view text)
{
    static const std::wregex kTag(LR"(<(\d+),(\d+),\d+>)");
    auto lines = ParseTagged(text, kTag, true);
    if (const int offset = ParseOffsetMs(text); offset != 0) {
        for (LyricLine& line : lines) {
            line.startMs = std::max(0, line.startMs - offset);
            line.endMs = std::max(line.startMs, line.endMs - offset);
            for (LyricWord& w : line.words) {
                w.startMs = std::max(0, w.startMs - offset);
                w.endMs = std::max(w.startMs, w.endMs - offset);
            }
        }
    }
    return lines;
}

std::vector<LyricLine> ParseLrc(std::wstring_view text) { return ParseLrcWithOffset(text, 0); }

namespace {

// RFC 1951, one bit at a time: a song's lyrics are a few KB.
class Inflater {
public:
    Inflater(const uint8_t* data, size_t size, std::string& out) : data_(data), bits_(size * 8), out_(out) {}

    bool Run()
    {
        for (bool last = false; !last && ok_;) {
            last = Take(1) != 0;
            const int type = Take(2);
            if (type == 0) {
                Stored();
                continue;
            }
            std::vector<uint8_t> lengths, distances(30, 5);
            if (type == 1) {
                lengths.assign(288, 8);
                std::fill(lengths.begin() + 144, lengths.begin() + 256, uint8_t(9));
                std::fill(lengths.begin() + 256, lengths.begin() + 280, uint8_t(7));
            } else if (type != 2 || !ReadLengths(lengths, distances)) {
                return false;
            }
            if (!Codes(Huffman(lengths), Huffman(distances)))
                return false;
        }
        return ok_;
    }

private:
    struct Huffman {
        std::array<uint16_t, 16> count{};
        std::vector<uint16_t> symbols;
        explicit Huffman(const std::vector<uint8_t>& lengths)
        {
            for (const uint8_t l : lengths)
                ++count[l];
            count[0] = 0;
            for (uint8_t l = 1; l < 16; ++l)
                for (size_t s = 0; s < lengths.size(); ++s)
                    if (lengths[s] == l)
                        symbols.push_back(uint16_t(s));
        }
    };

    int Take(int n)
    {
        int v = 0;
        for (int i = 0; i < n; ++i, ++bit_) {
            if (bit_ >= bits_) {
                ok_ = false;
                return 0;
            }
            v |= ((data_[bit_ / 8] >> (bit_ % 8)) & 1) << i;
        }
        return v;
    }

    int Symbol(const Huffman& h)
    {
        int code = 0, first = 0, index = 0;
        for (size_t l = 1; l < 16 && ok_; ++l) {
            code |= Take(1);
            const int count = h.count[l];
            if (code - count < first)
                return int(h.symbols[size_t(index + code - first)]);
            index += count;
            first = (first + count) << 1;
            code <<= 1;
        }
        ok_ = false;
        return 256;
    }

    void Stored()
    {
        bit_ = (bit_ + 7) / 8 * 8;
        const int length = Take(16);
        bit_ += 16;
        for (int i = 0; i < length && ok_; ++i)
            out_ += char(Take(8));
    }

    bool ReadLengths(std::vector<uint8_t>& lengths, std::vector<uint8_t>& distances)
    {
        static constexpr size_t kOrder[] = {16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15};
        const size_t literals = size_t(Take(5)) + 257, dists = size_t(Take(5)) + 1;
        const int codes = Take(4) + 4;
        std::vector<uint8_t> meta(19, 0);
        for (int i = 0; i < codes; ++i)
            meta[kOrder[i]] = uint8_t(Take(3));
        const Huffman h(meta);
        while (ok_ && lengths.size() < literals + dists) {
            const int s = Symbol(h);
            if (s < 16)
                lengths.push_back(uint8_t(s));
            else if (s == 16)
                lengths.insert(lengths.end(), size_t(Take(2)) + 3, lengths.empty() ? uint8_t(0) : lengths.back());
            else
                lengths.insert(lengths.end(), s == 17 ? size_t(Take(3)) + 3 : size_t(Take(7)) + 11, uint8_t(0));
        }
        if (!ok_ || lengths.size() != literals + dists)
            return false;
        distances.assign(lengths.begin() + ptrdiff_t(literals), lengths.end());
        lengths.resize(literals);
        return true;
    }

    bool Codes(const Huffman& literal, const Huffman& distance)
    {
        static constexpr int kLength[] = {3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258};
        static constexpr int kLengthBits[] = {0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0};
        static constexpr int kDistance[] = {1,   2,   3,   4,   5,   7,    9,    13,   17,   25,   33,   49,   65,    97,    129,
                                            193, 257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577};
        while (ok_) {
            int s = Symbol(literal);
            if (s == 256)
                break;
            if (s < 256) {
                out_ += char(s);
                continue;
            }
            s -= 257;
            if (s >= 29)
                return false;
            const int length = kLength[s] + Take(kLengthBits[s]), d = Symbol(distance);
            if (d >= 30)
                return false;
            const size_t back = size_t(kDistance[d]) + size_t(Take(d < 4 ? 0 : d / 2 - 1));
            if (back > out_.size())
                return false;
            for (int i = 0; i < length; ++i)
                out_ += out_[out_.size() - back];
        }
        return ok_;
    }

    const uint8_t* data_;
    size_t bit_ = 16, bits_; // past zlib's header
    std::string& out_;
    bool ok_ = true;
};

} // namespace

bool InflateZlib(const uint8_t* data, size_t size, std::string& out) { return Inflater(data, size, out).Run(); }

std::vector<LyricLine> ArrangeLyrics(std::vector<LyricLine> lines, const LyricsQuery& query)
{
    for (LyricLine& line : lines) {
        while (!line.words.empty()) { // nothing trails the line's last word
            std::wstring& last = line.words.back().text;
            while (!last.empty() && iswspace(last.back()))
                last.pop_back();
            if (!last.empty())
                break;
            line.words.pop_back();
        }
    }
    std::erase_if(lines, [](const LyricLine& line) { return line.words.empty(); });
    // At the top: the track's own name, and who wrote, played and recorded it ("作词：…").
    const std::wstring title = Fold(query.title);
    const auto credit = [&](const LyricLine& line) {
        const std::wstring s = line.Text();
        const size_t colon = s.find_first_of(L":："), dash = s.find(L" - ");
        return colon < 24 || s.find(L"未经") != std::wstring::npos ||
               (line.startMs < 15000 && dash != std::wstring::npos && !title.empty() &&
                (Fold(s).find(title) != std::wstring::npos || Fold(s.substr(dash + 3)).find(title) != std::wstring::npos)); // either way round
    };
    const auto sung = std::ranges::find_if_not(lines, credit);
    lines.erase(lines.begin(), sung);
    if (lines.empty())
        return lines;

    const auto name = [&](int start, int end) {
        const std::wstring s = query.artist.empty() ? query.title : query.title + L" - " + query.artist;
        return LyricLine{LyricLine::Kind::Title, start, end, {{start, start, s}}, {}};
    };
    std::vector<LyricLine> out;
    const int first = lines.front().startMs;
    out.push_back(name(0, std::min(first, kTitleMs)));
    if (first >= kTitleMs + kRestMs)
        out.push_back({LyricLine::Kind::Rest, kTitleMs, first, {}, {}});
    for (size_t i = 0; i < lines.size(); ++i) {
        const int end = lines[i].endMs, next = i + 1 < lines.size() ? lines[i + 1].startMs : 0;
        out.push_back(std::move(lines[i]));
        if (next - end >= kRestMs)
            out.push_back({LyricLine::Kind::Rest, end + 500, next, {}, {}});
        else if (!next && query.lengthMs - end >= kRestMs)
            out.push_back(name(end + 2500, query.lengthMs));
    }
    return out;
}

struct LyricsSource::State {
    HWND notify;
    UINT message;
    winrt::handle quit{CreateEventW(nullptr, TRUE, FALSE, nullptr)}, wake{CreateEventW(nullptr, FALSE, FALSE, nullptr)};
    std::mutex mutex;
    std::optional<LyricsQuery> asked;
    std::map<std::wstring, std::shared_ptr<const Lyrics>> kept; // by track, those found
    std::thread thread;

    // A newer track, or the end: what is being looked up is not wanted any more.
    bool Stale()
    {
        const std::lock_guard lock(mutex);
        return asked.has_value() || WaitForSingleObject(quit.get(), 0) == WAIT_OBJECT_0;
    }

    template<class Op> bool Wait(const Op& op)
    {
        const ULONGLONG start = GetTickCount64();
        while (op.Status() == wf::AsyncStatus::Started) {
            if (WaitForSingleObject(quit.get(), 15) == WAIT_OBJECT_0 || GetTickCount64() - start > kRequestMs || Stale()) {
                op.Cancel();
                return false;
            }
        }
        return true;
    }

    std::wstring Get(const winrt::Windows::Web::Http::HttpClient& http, const std::wstring& url)
    {
        const auto op = http.GetBufferAsync(wf::Uri(url));
        if (!Wait(op))
            return {};
        const auto buffer = op.GetResults();
        return Wide({reinterpret_cast<const char*>(buffer.data()), buffer.Length()});
    }

    // One source: its best lyrics for `q`; a source that fails has none.
    template<class Find> void Try(const wchar_t* name, const LyricsQuery& q, std::shared_ptr<Lyrics>& best, Find find)
    {
        if ((best && best->byWord) || Stale())
            return;
        try {
            Lyrics found;
            found.lines = ArrangeLyrics(find(found.byWord), q);
            if (!found.lines.empty() && (!best || found.byWord)) {
                Log(L"lyrics: %zu lines from %s, by %s", found.lines.size(), name, found.byWord ? L"word" : L"line");
                best = std::make_shared<Lyrics>(std::move(found));
            }
        } catch (const winrt::hresult_error& e) {
            Log(L"lyrics: %s failed (0x%08X)", name, unsigned(e.code().value));
        }
    }

    std::vector<LyricLine> Netease(const winrt::Windows::Web::Http::HttpClient& http, const LyricsQuery& q, bool& byWord)
    {
        std::wstring id = q.neteaseId;
        if (id.empty()) {
            const auto found =
                json::JsonObject::Parse(Get(http, L"https://music.163.com/api/search/get?type=1&limit=10&s=" + Escape(q.title + L" " + q.artist)));
            int best = kFits - 1;
            for (const auto& v : Object(found, L"result").GetNamedArray(L"songs", json::JsonArray())) {
                const auto song = v.GetObject();
                std::wstring artists;
                for (const auto& a : song.GetNamedArray(L"artists", json::JsonArray()))
                    artists += Str(a.GetObject(), L"name") + L" ";
                const int score = Score(q, Str(song, L"name"), artists, int(song.GetNamedNumber(L"duration", 0)));
                if (score > best)
                    best = score, id = Str(song, L"id");
            }
        }
        if (id.empty())
            return {};
        const auto o = json::JsonObject::Parse(Get(http, L"https://music.163.com/api/song/lyric/v1?cp=false&lv=0&tv=0&rv=0&kv=0&yv=0&ytv=0&yrv=0&id=" + id));
        auto lines = ParseYrc(Str(Object(o, L"yrc"), L"lyric"));
        byWord = !lines.empty();
        const bool useYtlrc = byWord && o.HasKey(L"ytlrc");
        const std::wstring lrc = !byWord || !useYtlrc ? Str(Object(o, L"lrc"), L"lyric") : std::wstring{};
        if (!byWord)
            lines = ParseLrc(lrc);
        Translate(lines, ParseLrcWithOffset(Str(Object(o, useYtlrc ? L"ytlrc" : L"tlyric"), L"lyric"), useYtlrc ? 0 : ParseOffsetMs(lrc)));
        return lines;
    }

    std::vector<LyricLine> Kugou(const winrt::Windows::Web::Http::HttpClient& http, const LyricsQuery& q, bool& byWord)
    {
        using winrt::Windows::Security::Cryptography::CryptographicBuffer;
        const auto found = json::JsonObject::Parse(Get(http, L"https://krcs.kugou.com/search?ver=1&man=yes&client=mobi&hash=&duration=" +
                                                                 std::to_wstring(q.lengthMs) + L"&keyword=" + Escape(q.artist + L" - " + q.title)));
        int best = kFits - 1;
        std::wstring id, key;
        for (const auto& v : found.GetNamedArray(L"candidates", json::JsonArray())) {
            const auto song = v.GetObject();
            const int score = Score(q, Str(song, L"song"), Str(song, L"singer"), int(song.GetNamedNumber(L"duration", 0)));
            if (score > best)
                best = score, id = Str(song, L"id"), key = Str(song, L"accesskey");
        }
        if (id.empty())
            return {};
        const auto o =
            json::JsonObject::Parse(Get(http, L"https://lyrics.kugou.com/download?ver=1&client=pc&fmt=krc&charset=utf8&id=" + id + L"&accesskey=" + key));
        const auto content = CryptographicBuffer::DecodeFromBase64String(o.GetNamedString(L"content", L""));
        if (content.Length() < 8)
            return {};
        // "krc1", then a zlib stream under a repeating key.
        static constexpr uint8_t kKey[] = {64, 71, 97, 119, 94, 50, 116, 71, 81, 54, 49, 45, 206, 210, 110, 105};
        std::vector<uint8_t> bytes(content.data() + 4, content.data() + content.Length());
        for (size_t i = 0; i < bytes.size(); ++i)
            bytes[i] ^= kKey[i % std::size(kKey)];
        std::string plain;
        if (!InflateZlib(bytes.data(), bytes.size(), plain))
            return {};
        const std::wstring text = Wide(plain);
        auto lines = ParseKrc(text);
        byWord = !lines.empty();
        // The translation, line by line: base64 of JSON (type 1; 0 is the pronunciation).
        constexpr std::wstring_view kLanguage = L"[language:";
        if (const size_t at = text.find(kLanguage); at != std::wstring::npos) {
            const size_t from = at + kLanguage.size();
            const auto packed = CryptographicBuffer::DecodeFromBase64String(text.substr(from, text.find(L']', from) - from));
            const auto language = json::JsonObject::Parse(Wide({reinterpret_cast<const char*>(packed.data()), packed.Length()}));
            for (const auto& v : language.GetNamedArray(L"content", json::JsonArray())) {
                const auto rows = v.GetObject().GetNamedArray(L"lyricContent", json::JsonArray());
                if (int(v.GetObject().GetNamedNumber(L"type", 0)) != 1)
                    continue;
                for (uint32_t i = 0; i < rows.Size() && i < lines.size(); ++i)
                    if (const auto row = rows.GetArrayAt(i); row.Size() > 0)
                        lines[i].translation = row.GetStringAt(0);
            }
        }
        return lines;
    }

    std::vector<LyricLine> Lrclib(const winrt::Windows::Web::Http::HttpClient& http, const LyricsQuery& q)
    {
        const auto found =
            json::JsonArray::Parse(Get(http, L"https://lrclib.net/api/search?track_name=" + Escape(q.title) + L"&artist_name=" + Escape(q.artist)));
        int best = kFits - 1;
        std::wstring text;
        for (const auto& v : found) {
            const auto song = v.GetObject();
            const std::wstring synced = Str(song, L"syncedLyrics");
            const int score = Score(q, Str(song, L"trackName"), Str(song, L"artistName"), int(song.GetNamedNumber(L"duration", 0) * 1000));
            if (!synced.empty() && score > best)
                best = score, text = synced;
        }
        return ParseLrc(text);
    }

    std::shared_ptr<const Lyrics> Find(const LyricsQuery& q)
    {
        winrt::Windows::Web::Http::HttpClient http;
        http.DefaultRequestHeaders().UserAgent().TryParseAdd(L"Mozilla/5.0");
        std::shared_ptr<Lyrics> best;
        const auto netease = [&](bool& byWord) { return Netease(http, q, byWord); };
        if (!q.neteaseId.empty())
            Try(L"NetEase", q, best, netease);
        Try(L"Kugou", q, best, [&](bool& byWord) { return Kugou(http, q, byWord); });
        if (q.neteaseId.empty())
            Try(L"NetEase", q, best, netease);
        if (!best)
            Try(L"LRCLIB", q, best, [&](bool&) { return Lrclib(http, q); });
        return best;
    }

    void Run()
    {
        winrt::init_apartment(winrt::apartment_type::multi_threaded);
        const HANDLE events[] = {quit.get(), wake.get()};
        while (WaitForMultipleObjects(2, events, FALSE, INFINITE) != WAIT_OBJECT_0) {
            DWORD more = WAIT_OBJECT_0 + 1;
            while (more == WAIT_OBJECT_0 + 1)
                more = WaitForMultipleObjects(2, events, FALSE, kGatherMs);
            if (more == WAIT_OBJECT_0)
                break;
            LyricsQuery q;
            {
                const std::lock_guard lock(mutex);
                if (!asked)
                    continue;
                q = std::move(*asked);
                asked.reset();
            }
            if (q.title.empty())
                continue;
            const std::wstring key = q.title + L"\n" + q.artist + L"\n" + q.neteaseId + L"\n" + std::to_wstring(q.lengthMs / 1000);
            auto it = kept.find(key);
            std::shared_ptr<const Lyrics> lyrics = it != kept.end() ? it->second : Find(q);
            if (Stale())
                continue;
            if (lyrics) {
                if (kept.size() >= 64)
                    kept.clear();
                kept[key] = lyrics;
            } else {
                Log(L"lyrics: none found");
            }
            PostOwned(notify, message, 0, std::make_unique<LyricsResult>(LyricsResult{std::move(q), std::move(lyrics)}));
        }
        winrt::uninit_apartment();
    }
};

LyricsSource::LyricsSource(HWND notify, UINT message) : state_(std::make_unique<State>())
{
    state_->notify = notify;
    state_->message = message;
    state_->thread = std::thread([s = state_.get()] { s->Run(); });
}

LyricsSource::~LyricsSource()
{
    SetEvent(state_->quit.get());
    state_->thread.join();
}

void LyricsSource::Request(LyricsQuery query)
{
    {
        const std::lock_guard lock(state_->mutex);
        state_->asked = std::move(query);
    }
    SetEvent(state_->wake.get());
}

} // namespace atrium
