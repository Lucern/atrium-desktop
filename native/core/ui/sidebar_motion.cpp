// Sidebar motion (DESIGN.md §8, §17): items that leave, close up and appear, and sections that change height.
#include "ui/sidebar.h"

#include "clock.h"

#include <algorithm>
#include <cmath>
#include <utility>

namespace atrium {

namespace {

// As the notifications' cards: gone in 340 ms, one 30 ms after another; the rest move at 16/s and appear at 12/s.
constexpr double kLeaveMs = 340, kLeaveStepMs = 30;
constexpr float kLeaveShift = 36, kLeaveShrink = 0.07f, kMoveRate = 16, kAppearRate = 12, kAppearScale = 0.9f;
constexpr double kCloseUpMs = 100; // the rest wait until what leaves has all but faded
constexpr double kMakeRoomMs = 80; // and what is new until the rest have made room
constexpr double kLayoutMs = 240;

float Lerp(float a, float b, float u) { return a + (b - a) * u; }
D2D1_RECT_F Lerp(const D2D1_RECT_F& a, const D2D1_RECT_F& b, float u)
{
    return D2D1::RectF(Lerp(a.left, b.left, u), Lerp(a.top, b.top, u), Lerp(a.right, b.right, u), Lerp(a.bottom, b.bottom, u));
}

} // namespace

// f(index, key, place in the content, height, motion) for each of a section's items.
template<class F> void Sidebar::EachItem(size_t sec, F f)
{
    switch (static_cast<sidebar::Section>(sec)) {
    case sidebar::Section::Clipboard:
        for (size_t i = 0; i < clipCards_.size(); ++i)
            f(i, clipSnap_.items[clipCards_[i].itemIndex].id, D2D1::Point2F(0, clipCards_[i].y), clipCards_[i].h, clipCards_[i].motion);
        break;
    case sidebar::Section::Recent:
        for (size_t i = 0; i < recentRows_.size(); ++i)
            f(i, recentRows_[i].header ? L"#" + recentRows_[i].title : recentRows_[i].path, D2D1::Point2F(0, recentRows_[i].y), recentRows_[i].h,
              recentRows_[i].motion);
        break;
    case sidebar::Section::Shelf:
        for (size_t i = 0; i < shelfTiles_.size(); ++i) {
            const D2D1_RECT_F r = sidebar::ShelfTileRect(i, 0, 0);
            f(i, shelfTiles_[i].path, D2D1::Point2F(r.left, r.top), sidebar::kShelfTileH, shelfTiles_[i].motion);
        }
        break;
    }
}

// Where a section's items are now, before its list changes.
Sidebar::Before Sidebar::Capture(sidebar::Section section)
{
    Before before;
    if (retracting_ || animValue_ < 0.999f) // on its way in or out: the lists are simply there
        return before;
    before.settled = true;
    const auto sec = static_cast<size_t>(section);
    const float bodyH = layout_.sections[sec].body.bottom - layout_.sections[sec].body.top;
    EachItem(sec, [&](size_t i, const std::wstring& key, D2D1_POINT_2F at, float h, const Motion& m) {
        const D2D1_POINT_2F now = D2D1::Point2F(at.x + m.dx, at.y - scroll_[sec] + m.dy);
        before.at[key] = {now.x, now.y, m.alpha};
        if (now.y + h <= 0 || now.y >= bodyH)
            return;
        Leaving item{section, key, now, h};
        if (section == sidebar::Section::Clipboard) {
            item.card = clipCards_[i];
            item.clip = clipSnap_.items[clipCards_[i].itemIndex];
        } else if (section == sidebar::Section::Recent) {
            item.row = recentRows_[i];
        } else {
            item.tile = shelfTiles_[i];
        }
        before.seen.push_back(std::move(item));
    });
    return before;
}

// The list has changed: what stayed starts from where it was, what is new fades in, and what is
// gone leaves (not for a search, whose matches change with every key).
void Sidebar::Settle(sidebar::Section section, Before before, bool leave)
{
    if (!before.settled)
        return;
    const auto sec = static_cast<size_t>(section);
    const float bodyH = layout_.sections[sec].body.bottom - layout_.sections[sec].body.top;
    bool moved = false;
    EachItem(sec, [&](size_t, const std::wstring& key, D2D1_POINT_2F at, float, Motion& m) {
        const auto was = before.at.find(key);
        if (was == before.at.end()) {
            m.alpha = 0;
            return;
        }
        m = {was->second.dx - at.x, std::clamp(was->second.dy - (at.y - scroll_[sec]), -bodyH, bodyH), was->second.alpha};
        moved |= m.dx != 0 || m.dy != 0;
        before.at.erase(was);
    });
    itemsMoving_[sec] = true;
    const double now = ClockMs();
    appearAt_[sec] = moved ? now + kMakeRoomMs : now;
    if (!leave)
        return;
    int n = 0;
    for (Leaving& item : before.seen)
        if (before.at.contains(item.key)) {
            item.startMs = now + kLeaveStepMs * std::min(n++, 8);
            leaving_.push_back(std::move(item));
        }
    if (n > 0)
        closeUpAt_[sec] = now + kCloseUpMs;
}

void Sidebar::StepItems(Canvas& c, float dt)
{
    for (size_t sec = 0; sec < sidebar::kSectionCount; ++sec) {
        if (!itemsMoving_[sec])
            continue;
        const bool wait = c.now < closeUpAt_[sec];
        bool moving = wait;
        EachItem(sec, [&](size_t, const std::wstring&, D2D1_POINT_2F, float, Motion& m) {
            if (c.now >= appearAt_[sec])
                m.alpha = m.alpha > 0.99f ? 1.f : motion::Approach(m.alpha, 1, dt, kAppearRate);
            if (!wait) {
                m.dx = std::abs(m.dx) < 0.2f ? 0.f : motion::Approach(m.dx, 0, dt, kMoveRate);
                m.dy = std::abs(m.dy) < 0.2f ? 0.f : motion::Approach(m.dy, 0, dt, kMoveRate);
            }
            moving |= m.alpha < 1 || m.dx != 0 || m.dy != 0;
        });
        itemsMoving_[sec] = moving;
        if (moving)
            c.Continue();
    }
    std::erase_if(leaving_, [&](const Leaving& item) {
        if (c.now - item.startMs < kLeaveMs)
            return false;
        if (item.clip.kind == clipboard::ItemKind::Image)
            surface_.ForgetImage(L"sbc|" + item.clip.id);
        return true;
    });
    if (!leaving_.empty())
        c.Continue();
}

bool Sidebar::Leaves(size_t sec) const
{
    return std::ranges::any_of(leaving_, [sec](const Leaving& item) { return static_cast<size_t>(item.section) == sec; });
}

void Sidebar::BeginItem(Canvas& c, const Motion& m, const D2D1_RECT_F& r)
{
    c.BeginGroup(m.alpha, kAppearScale + (1 - kAppearScale) * m.alpha, (r.left + r.right) / 2, (r.top + r.bottom) / 2, m.dx, m.dy);
}

// Off towards the edge the sidebar is at, fading and shrinking a little.
void Sidebar::PaintLeaving(Canvas& c, const Theme& t, size_t sec, const D2D1_RECT_F& body)
{
    for (const Leaving& item : leaving_) {
        if (static_cast<size_t>(item.section) != sec)
            continue;
        const float e = motion::EaseOut(static_cast<float>((c.now - item.startMs) / kLeaveMs));
        const float left = body.left + item.at.x, y = body.top + item.at.y;
        const float right = item.section == sidebar::Section::Shelf ? left + sidebar::kShelfTileW : body.right;
        c.BeginGroup((1 - e) * (1 - e), 1 - kLeaveShrink * e, (left + right) / 2, y + item.h / 2, (onLeft_ ? -kLeaveShift : kLeaveShift) * e);
        const Hit self{static_cast<int>(sec)};
        if (item.section == sidebar::Section::Clipboard)
            PaintClipboardCard(c, t, item.card, item.clip, y, self);
        else if (item.section == sidebar::Section::Recent)
            PaintRecentRow(c, t, item.row, y, self);
        else
            PaintShelfTile(c, t, item.tile, D2D1::RectF(left, y, right, y + item.h), self);
        c.EndGroup();
    }
}

// The sections' heights on their way to layoutTo_; true while they are.
bool Sidebar::StepLayout(double now)
{
    const float u = static_cast<float>((now - layoutStartMs_) / kLayoutMs);
    layout_ = layoutTo_;
    if (u >= 1)
        return false;
    const float e = motion::EaseOut(u);
    for (size_t i = 0; i < sidebar::kSectionCount; ++i) {
        const auto& from = layoutFrom_.sections[i];
        auto& to = layout_.sections[i];
        to.collapsed = to.collapsed && from.collapsed;
        to.header = Lerp(from.header, to.header, e);
        to.body = Lerp(from.body, to.body, e);
    }
    for (size_t i = 0; i < layout_.splitters.size(); ++i) {
        layout_.splitters[i].hitRect = Lerp(layoutFrom_.splitters[i].hitRect, layout_.splitters[i].hitRect, e);
        layout_.splitters[i].lineY = Lerp(layoutFrom_.splitters[i].lineY, layout_.splitters[i].lineY, e);
    }
    return true;
}

} // namespace atrium
