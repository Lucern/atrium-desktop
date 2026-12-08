// The music widget and the desktop organizers' faces (widget_faces.h): the now-playing card's look on
// a widget (the art with its corners, the track, the progress between its times, the transport), and
// the desktop's files and apps gathered into a box of glass, as the desktop organizers (Fences and
// their kind) gather them.
#include "ui/widget_faces_internal.h"

#include "localization.h"
#include "ui/now_playing_card.h"

#include <algorithm>
#include <array>
#include <cmath>

namespace atrium {

namespace {

using Pal = WidgetPal;

constexpr float kPad = 16;
constexpr D2D1_COLOR_F kHeart{1.f, 0.216f, 0.373f, 1.f}; // a liked track's heart (#FF375F), the card's

void PaintArt(Canvas& c, const WidgetWorld& world, const Pal& p, D2D1_RECT_F r, float radius)
{
    if (!world.mediaArt.Empty()) {
        c.Image(L"wm|art|" + std::to_wstring(world.mediaArtVersion), world.mediaArt, r);
        return;
    }
    c.Fill(r, radius, WidgetAlpha(p.text, 0.10f));
    c.Glyph(L"\uE8D6", r, (r.right - r.left) * 0.42f, p.sub); // MusicNote, as the card's
}

// A transport control as the card has it: the mark alone in its circle, dimmed while the player
// cannot take it.
void PaintControl(Canvas& c, const Pal& p, D2D1_POINT_2F o, float r, int dir, bool playing, bool enabled, const wchar_t* id, std::vector<WidgetHit>& hits)
{
    c.BeginGroup(enabled ? 1.f : 0.35f, 1, o.x, o.y);
    c.BeginInkArea(D2D1::RectF(o.x - r, o.y - r, o.x + r, o.y + r));
    PaintMediaMark(c, o, dir == 0, playing, dir, p.text);
    c.EndInkArea();
    c.EndGroup();
    if (enabled)
        hits.push_back({D2D1::RectF(o.x - r - 4, o.y - r - 4, o.x + r + 4, o.y + r + 4), id});
}

// Desktop organizers: which items a files box shows under its filter.
bool InFilter(const ShelfItem& it, const std::wstring& filter)
{
    if (filter == L"doc")
        return it.kind == ShelfKind::Document;
    if (filter == L"pic")
        return it.kind == ShelfKind::Picture;
    if (filter == L"folder")
        return it.kind == ShelfKind::Folder;
    if (filter == L"other")
        return it.kind == ShelfKind::Archive || it.kind == ShelfKind::Other || it.kind == ShelfKind::App;
    return true;
}

// A box's items: the desktop's of its kind, then what was added to this box (whatever it is).
std::vector<size_t> ShelfShown(WidgetKind kind, const WidgetContent& content, const WidgetWorld& world)
{
    std::vector<size_t> out;
    if (!world.shelf)
        return out;
    const bool apps = kind == WidgetKind::DeskApps;
    for (size_t i = 0; i < world.shelf->size(); ++i) {
        const ShelfItem& it = (*world.shelf)[i];
        if (it.pinned) {
            if (std::ranges::any_of(content.pins, [&](const ShelfPin& pin) { return pin.path == it.path; }) && (apps || InFilter(it, content.text)))
                out.push_back(i);
        } else if (apps ? it.kind == ShelfKind::App : it.kind != ShelfKind::App && InFilter(it, content.text)) {
            out.push_back(i);
        }
    }
    return out;
}

// The grid of a box: whole cells dividing what the header leaves inside the widgets' padding, so
// its icons sit on the same lines as every other widget's content. The last cell is the one that adds.
struct ShelfGrid {
    int cols = 4, rows = 2;
    float top = 0, cellW = 0, cellH = 0, icon = 40;
    bool names = true;
    float Bottom() const { return top + float(rows) * cellH; }
};

constexpr float kHeaderH = 26; // the title's line and the air under it (the network widget's)
constexpr float kPillsH = 30;  // the files box's kinds
constexpr float kNameH = 18;   // a name under its icon

ShelfGrid GridOf(WidgetKind kind, WidgetSize size, bool hideNames, float fw, float fh)
{
    ShelfGrid g;
    const bool files = kind == WidgetKind::DeskFiles;
    g.top = kPad + (files ? kHeaderH + kPillsH : 0.f);
    const float room = fh - kPad - g.top;
    if (!files && size == WidgetSize::Small) {
        g.cols = g.rows = 3, g.icon = 36, g.names = false; // nine, as a folder's icon shows its apps
    } else {
        g.cols = files ? 5 : 4;
        g.names = !hideNames;
        g.icon = files ? 40.f : (size == WidgetSize::Large ? 48.f : 40.f);
        g.rows = std::max(1, int(room / (g.icon + (g.names ? kNameH + 4 : 12))));
    }
    g.cellW = (fw - 2 * kPad) / float(g.cols);
    g.cellH = room / float(g.rows);
    return g;
}

void PaintShelfIcon(Canvas& c, const Pal& p, const ShelfItem& it, D2D1_RECT_F r)
{
    if (it.icon && !it.icon->Empty()) {
        c.Image(L"shelf|" + it.path + L"|" + std::to_wstring(it.modified) + L"|" + std::to_wstring(it.icon->width), *it.icon, r);
        return;
    }
    const wchar_t* glyph = it.kind == ShelfKind::Folder  ? L"\uE8B7" :
                           it.kind == ShelfKind::Picture ? L"\uEB9F" :
                           it.kind == ShelfKind::App     ? L"\uECAA" :
                                                           L"\uE8A5";
    c.Fill(r, (r.right - r.left) * 0.22f, WidgetAlpha(p.text, 0.08f));
    c.Glyph(glyph, r, (r.right - r.left) * 0.45f, p.sub);
}

} // namespace

// The small widget: the art in its corner with the bars opposite, the track and the artist under it,
// and the three controls along the bottom, a size down from the card's.
void PaintSmallMusic(Canvas& c, const WidgetWorld& world, const Pal& p, const NowPlayingLayout& card, float fw, float fh, const std::wstring& title,
                     const std::wstring& artist, std::vector<WidgetHit>& hits)
{
    const MediaSnapshot* m = world.media && world.media->active ? world.media : nullptr;
    const bool playing = m && m->state == MediaPlaybackState::Playing;
    constexpr float kArt = 48, kControlR = 14, kControlStep = 44;
    const D2D1_RECT_F a = D2D1::RectF(kPad, kPad, kPad + kArt, kPad + kArt);
    PaintArt(c, world, p, a, kArt * card.artRadius / card.art);
    hits.push_back({a, L"music:app"});
    NowPlayingLayout bars = card;
    bars.barsRight = fw - kPad;
    PaintNowPlayingBars(c, bars, kPad + kArt / 2, world.mediaBars.data(), world.mediaTint ? *world.mediaTint : p.text);
    const float textTop = kPad + kArt + 8;
    c.Text(title, D2D1::RectF(kPad, textTop, fw - kPad, textTop + 19), card.body, p.text, DWRITE_FONT_WEIGHT_SEMI_BOLD);
    c.Text(artist, D2D1::RectF(kPad, textTop + 19, fw - kPad, textTop + 38), card.body, p.sub);
    const float cy = fh - kPad - kControlR;
    PaintControl(c, p, D2D1::Point2F(fw / 2 - kControlStep, cy), kControlR, -1, playing, m && m->canPrevious, L"music:prev", hits);
    PaintControl(c, p, D2D1::Point2F(fw / 2, cy), kControlR, 0, playing, m && m->canPlayPause, L"music:play", hits);
    PaintControl(c, p, D2D1::Point2F(fw / 2 + kControlStep, cy), kControlR, 1, playing, m && m->canNext, L"music:next", hits);
}

void PaintMusicFace(Canvas& c, WidgetSize size, const WidgetWorld& world, const Pal& p, float fw, float fh, std::vector<WidgetHit>& hits)
{
    const MediaSnapshot* m = world.media && world.media->active ? world.media : nullptr;
    const bool playing = m && m->state == MediaPlaybackState::Playing;
    const std::wstring title = m && !m->title.empty() ? m->title : std::wstring(Tr(L"Not playing"));
    const std::wstring artist = m ? (m->artist.empty() ? m->appName : m->artist) : L"";
    // The now-playing card's rows (now_playing_card.h) in this cell: the medium widget is the card.
    const NowPlayingLayout l = NowPlayingLayoutFor(WidgetWidth(WidgetSize::Medium), fh, kPad);
    const D2D1_COLOR_F beat = world.mediaTint ? *world.mediaTint : p.text;
    if (size == WidgetSize::Small) {
        PaintSmallMusic(c, world, p, l, fw, fh, title, artist, hits);
        return;
    }
    PaintArt(c, world, p, l.Art(), l.artRadius);
    hits.push_back({l.Art(), L"music:app"});
    const float right = l.barsRight - l.barsW - 10;
    PaintNowPlayingTitle(c, l, title, artist, right, right, p.text, p.sub);
    PaintNowPlayingBars(c, l, l.barsY, world.mediaBars.data(), beat);
    if (m && m->timeline.Seekable())
        PaintNowPlayingTrack(c, l, m->timeline, m->timeline.PositionUs(c.now), 4, p.sub, WidgetAlpha(p.text, 0.16f), p.text);
    else // no length told: the bar's line alone, so the rows keep their rhythm
        c.Fill(D2D1::RectF(l.pad, l.trackY - 2, l.w - l.pad, l.trackY + 2), 2, WidgetAlpha(p.text, 0.10f));
    PaintControl(c, p, l.Control(-1), l.playR, -1, playing, m && m->canPrevious, L"music:prev", hits);
    PaintControl(c, p, l.Control(0), l.playR, 0, playing, m && m->canPlayPause, L"music:play", hits);
    PaintControl(c, p, l.Control(1), l.playR, 1, playing, m && m->canNext, L"music:next", hits);
    // Either side, as on the card: the player's heart and its lyrics, where it takes them.
    if (m && m->canLike) {
        const D2D1_POINT_2F o = l.Control(-2);
        const D2D1_RECT_F box = D2D1::RectF(o.x - l.controlR, o.y - l.controlR, o.x + l.controlR, o.y + l.controlR);
        const bool liked = m->liked.value_or(false);
        c.Glyph(liked ? L"\uEB52" : L"\uEB51", box, 16, liked ? kHeart : p.text); // HeartFill, Heart
        hits.push_back({box, L"music:like"});
    }
    if (m && m->canLyrics) {
        const D2D1_POINT_2F o = l.Control(2);
        const D2D1_RECT_F box = D2D1::RectF(o.x - l.controlR, o.y - l.controlR, o.x + l.controlR, o.y + l.controlR);
        if (world.mediaLyricsOn) // on: a plate behind the mark, as a pressed toggle
            c.Circle(o.x, o.y, l.controlR, WidgetAlpha(p.text, 0.14f));
        const std::wstring lyrics = Tr(L"Lyrics", L"button");
        c.Text(lyrics, box, lyrics.size() > 2 ? 11.f : 16.5f, p.text, DWRITE_FONT_WEIGHT_SEMI_BOLD, 1);
        hits.push_back({box, L"music:lyrics"});
    }
}

// The name of the item under the pointer, when the box shows none: a dark pill over its cell.
void PaintNameTip(Canvas& c, const std::wstring& name, D2D1_RECT_F cell, float fw)
{
    const float w = std::min(c.TextWidth(name, 11.5f) + 16, fw - 8), cx = (cell.left + cell.right) / 2;
    const float l = std::clamp(cx - w / 2, 4.f, fw - 4 - w), t = cell.bottom - 16;
    const D2D1_RECT_F pill = D2D1::RectF(l, t, l + w, t + 20);
    c.Fill(pill, 10, D2D1::ColorF(0, 0, 0, 0.72f));
    c.Text(name, pill, 11.5f, D2D1::ColorF(1, 1, 1, 1), DWRITE_FONT_WEIGHT_NORMAL, 1);
}

// The cell that adds: a plus in a dashed square, as Launchpad's “add apps” tile.
void PaintAddCell(Canvas& c, const Pal& p, D2D1_RECT_F icon, bool lit)
{
    if (lit)
        c.Fill(icon, (icon.right - icon.left) * 0.22f, WidgetAlpha(p.text, 0.08f));
    c.Stroke(icon, (icon.right - icon.left) * 0.22f, WidgetAlpha(p.text, lit ? 0.45f : 0.28f), 1.5f);
    c.Glyph(L"\uE710", icon, (icon.right - icon.left) * 0.42f, p.sub); // Add
}

void PaintShelfHeader(Canvas& c, const WidgetContent& content, const Pal& p, float fw, size_t count, std::vector<WidgetHit>& hits)
{
    // The box's title and its count, then the kinds to pick from.
    c.Text(Tr(L"Desktop Files"), D2D1::RectF(kPad + 1, kPad - 2, fw - kPad - 40, kPad + 16), 13.5f, p.sub, DWRITE_FONT_WEIGHT_SEMI_BOLD);
    c.Text(std::to_wstring(count), D2D1::RectF(fw - kPad - 40, kPad - 1, fw - kPad - 1, kPad + 16), 11, p.sub, DWRITE_FONT_WEIGHT_NORMAL, 2);
    static constexpr std::array<std::pair<const wchar_t*, const wchar_t*>, 5> kFilters{
        {{L"", L"All"}, {L"doc", L"Documents"}, {L"pic", L"Pictures"}, {L"folder", L"Folders"}, {L"other", L"Others"}}};
    float x = kPad;
    for (const auto& [tag, label] : kFilters) {
        const std::wstring text = Tr(label);
        const float w = c.TextWidth(text, 11.5f) + 18;
        const D2D1_RECT_F pill = D2D1::RectF(x, kPad + kHeaderH, x + w, kPad + kHeaderH + 22);
        const bool on = content.text == tag;
        c.Fill(pill, 11, on ? p.blue : WidgetAlpha(p.text, 0.08f));
        c.Text(text, pill, 11.5f, on ? p.onAccent : p.text, DWRITE_FONT_WEIGHT_NORMAL, 1);
        hits.push_back({pill, std::wstring(L"filter:") + tag});
        x += w + 6;
    }
}

void PaintShelfFace(Canvas& c, WidgetKind kind, WidgetSize size, const WidgetContent& content, const WidgetWorld& world, const Pal& p, float fw, float fh,
                    std::vector<WidgetHit>& hits)
{
    const std::vector<size_t> shown = ShelfShown(kind, content, world);
    if (kind == WidgetKind::DeskFiles)
        PaintShelfHeader(c, content, p, fw, shown.size(), hits);
    if (!world.shelf)
        return; // the desktop not read yet
    const ShelfGrid g = GridOf(kind, size, content.hideNames, fw, fh);
    const float bottom = g.Bottom();
    const std::wstring* tip = nullptr;
    D2D1_RECT_F tipCell{};
    c.Clip(D2D1::RectF(0, g.top, fw, bottom));
    for (size_t k = 0; k <= shown.size(); ++k) { // the last: the cell that adds
        const int col = int(k % size_t(g.cols)), row = int(k / size_t(g.cols));
        const float x = kPad + float(col) * g.cellW, y = g.top + float(row) * g.cellH - content.scroll;
        if (y + g.cellH < g.top || y > bottom)
            continue;
        // The icon and its name centred together in the cell; under the pointer, a soft plate (Finder's).
        const float cx = x + g.cellW / 2, iy = y + (g.cellH - g.icon - (g.names ? kNameH : 0.f)) / 2;
        const D2D1_RECT_F icon = D2D1::RectF(cx - g.icon / 2, iy, cx + g.icon / 2, iy + g.icon);
        const D2D1_RECT_F cell = D2D1::RectF(x + 2, y + 2, x + g.cellW - 2, y + g.cellH - 2);
        const auto& at = content.pointer;
        const bool lit = at && at->x >= cell.left && at->x < cell.right && at->y >= cell.top && at->y < cell.bottom && at->y >= g.top;
        const D2D1_RECT_F hit = D2D1::RectF(x, std::max(y, g.top), x + g.cellW, std::min(y + g.cellH, bottom));
        if (k == shown.size()) {
            PaintAddCell(c, p, icon, lit);
            hits.push_back({hit, L"shelf-add"});
            break;
        }
        const ShelfItem& it = (*world.shelf)[shown[k]];
        if (lit)
            c.Fill(cell, 12, WidgetAlpha(p.text, 0.10f));
        PaintShelfIcon(c, p, it, icon);
        if (g.names)
            c.Text(it.name, D2D1::RectF(x + 2, icon.bottom + 3, x + g.cellW - 2, icon.bottom + kNameH), 11, p.text, DWRITE_FONT_WEIGHT_NORMAL, 1);
        else if (lit)
            tip = &it.name, tipCell = cell;
        hits.push_back({hit, L"shelf:" + it.path});
    }
    c.Unclip();
    if (tip)
        PaintNameTip(c, *tip, tipCell, fw);
}

float ShelfScrollMax(WidgetKind kind, WidgetSize size, const WidgetContent& content, const WidgetWorld& world)
{
    const ShelfGrid g = GridOf(kind, size, content.hideNames, WidgetWidth(size), WidgetHeight(size));
    const size_t n = ShelfShown(kind, content, world).size() + 1; // and the cell that adds
    const float rows = std::ceil(float(n) / float(g.cols));
    return std::max(0.f, (rows - float(g.rows)) * g.cellH);
}

float ShelfRowHeight(WidgetKind kind, WidgetSize size, bool hideNames) { return GridOf(kind, size, hideNames, WidgetWidth(size), WidgetHeight(size)).cellH; }

} // namespace atrium
