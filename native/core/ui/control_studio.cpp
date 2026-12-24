// Windows owns the camera defaults. Each row shows the actual mode and opens that camera's Settings page.
#include "ui/control_center.h"
#include "design_tokens.h"

#include "localization.h"
#include "ui/control_layout.h"

#include <algorithm>
#include <utility>

namespace atrium {

namespace {

using control::kPad;
using control::kRowH;
using control::kW;

struct StudioRow {
    const wchar_t* id;
    const wchar_t* title;
    Icon icon;
};

// By StudioEffect.
constexpr StudioRow kRows[kStudioEffects] = {
    {L"studio:framing", L"Automatic framing", Icon::UserScan},
    {L"studio:eye", L"Eye contact", Icon::Eye},
    {L"studio:background", L"Background effects", Icon::Background},
};

const wchar_t* ModeLabel(StudioMode mode)
{
    switch (mode) {
    case StudioMode::Off: return Tr(L"Off");
    case StudioMode::On: return Tr(L"On");
    case StudioMode::Standard: return Tr(L"Standard");
    case StudioMode::Teleprompter: return Tr(L"Teleprompter");
    case StudioMode::StandardBlur: return Tr(L"Standard blur");
    case StudioMode::PortraitBlur: return Tr(L"Portrait blur");
    case StudioMode::Unsupported: return L"";
    }
    return L"";
}

} // namespace

float ControlCenter::StudioHeight() const
{
    const auto rows = std::ranges::count_if(studio_.modes, [](StudioMode mode) { return mode != StudioMode::Unsupported; });
    return kHeader + 2 * design::kSpaceXs + float(rows) * kRowH + kFooter + design::kSpaceS;
}

void ControlCenter::PaintStudio(Canvas& c, const Theme& t, D2D1_RECT_F card)
{
    PaintHeader(c, t, card, Tr(L"Studio effects"), false, L"");
    float y = card.top + kHeader + design::kSpaceXs;
    for (size_t i = 0; i < kStudioEffects; ++i) {
        if (studio_.modes[i] == StudioMode::Unsupported)
            continue;
        const StudioRow& item = kRows[i];
        const D2D1_RECT_F row = D2D1::RectF(kPad - 4, y + 2, kW - kPad + 4, y + kRowH - 2);
        const kit::State s = states_.Of(c, item.id, hover_ == item.id, pressed_ == item.id);
        const kit::RowParts parts = kit::Row(c, t, row, (row.bottom - row.top) / 2, {item.icon, Tr(item.title), ModeLabel(studio_.modes[i])}, s);
        c.Icon(Icon::ChevronRight, D2D1::RectF(parts.trailRight - 22, row.top, parts.trailRight + 2, row.bottom), kIconSm, t.subtext);
        hits_.push_back({row, item.id});
        y += kRowH;
    }
    y += design::kSpaceXs;
    c.Line(kPad + 4, y + 2, kW - kPad - 4, y + 2, t.divider);
    Link(c, t, L"camerasettings", Tr(L"Change in Windows Settings"), kPad - 4, kW - kPad + 4, y, 0);
}

void ControlCenter::ReadStudio()
{
    slowWorker_.Post(L"studio", [this] {
        auto read = ReadStudioEffects();
        PostResult(WM_CC_STUDIO, [&] { studioSlot_ = std::move(read); });
    });
}

void ControlCenter::OnStudio()
{
    if (auto read = TakeResult(studioSlot_)) {
        studio_ = std::move(*read);
        moduleOn_[L"studio"] = studio_.Enabled();
        if (surface_.Visible())
            surface_.Invalidate();
    }
}

bool ControlCenter::ActivateStudio(const std::wstring& id)
{
    if (id != L"camerasettings" && !id.starts_with(L"studio:"))
        return false;
    Close();
    moduleOn_.erase(L"studio"); // wait for Open's fresh read before showing the page again
    OpenUri(studio_.SettingsUri().c_str());
    return true;
}

} // namespace atrium
