// The saved order of the tray panel's icons and the ones kept on the bar after its arrow.
// WinUI popup coordinates, UIA runtime ids and the icon's index are all transient: pins and
// order use one stable identity instead, so a shell restart or a reordered list keeps them.
#pragma once

#include "shell/tray_model.h"

#include <algorithm>
#include <string>
#include <vector>

namespace atrium {

// The tray host's key is the identity Atrium itself uses to dispatch clicks; Explorer's
// record id is Windows' own stable identity. Use the program and tooltip only as a last resort.
inline std::wstring TrayIconStableId(const TrayIcon& icon)
{
    if (!icon.hostKey.empty())
        return L"host:" + icon.hostKey;
    if (!icon.recordId.empty())
        return L"record:" + icon.recordId;
    if (!icon.exe.empty())
        return L"exe:" + FoldCase(icon.exe) + L"|" + icon.tip;
    return {};
}

inline std::vector<std::wstring> TrayIconIds(const std::vector<TrayIcon>& icons)
{
    std::vector<std::wstring> ids;
    ids.reserve(icons.size());
    for (const TrayIcon& icon : icons) {
        const std::wstring id = TrayIconStableId(icon);
        if (!id.empty())
            ids.push_back(std::move(id));
    }
    return ids;
}

// Icons whose identity is in `order` come first in that exact order; the rest keep their
// relative order, so a newly added icon never jumps in front of a saved one.
inline void OrderTrayIcons(std::vector<TrayIcon>& icons, const std::vector<std::wstring>& order)
{
    if (order.empty())
        return;
    std::vector<TrayIcon> out;
    out.reserve(icons.size());
    for (const std::wstring& id : order) {
        auto it = std::ranges::find_if(icons, [&](const TrayIcon& icon) { return TrayIconStableId(icon) == id; });
        if (it == icons.end())
            continue;
        out.push_back(std::move(*it));
        icons.erase(it);
    }
    for (TrayIcon& icon : icons)
        out.push_back(std::move(icon));
    icons = std::move(out);
}

// An icon kept on the bar is no longer in the tray panel, as in Windows 11.
inline void HidePinnedTrayIcons(std::vector<TrayIcon>& icons, const std::vector<std::wstring>& pins)
{
    if (pins.empty())
        return;
    std::erase_if(icons, [&](const TrayIcon& icon) {
        const std::wstring id = TrayIconStableId(icon);
        return !id.empty() && std::ranges::find(pins, id) != pins.end();
    });
}

// Insert (or move) one pin at `at`, clamped; duplicate ids are impossible in the saved list.
inline bool PinTrayIcon(std::vector<std::wstring>& pins, const std::wstring& id, size_t at)
{
    if (id.empty() || (std::ranges::find(pins, id) == pins.end() && pins.size() >= 16))
        return false;
    std::erase(pins, id);
    pins.insert(pins.begin() + ptrdiff_t(std::min(at, pins.size())), id);
    return true;
}

inline bool UnpinTrayIcon(std::vector<std::wstring>& pins, const std::wstring& id)
{
    return !id.empty() && std::erase(pins, id) != 0;
}

// Windows' tray tooltip is the icon's tip text as-is: line breaks kept, carriage
// returns and trailing blanks dropped. A version 4 icon that did not ask for
// NIF_SHOWTIP draws its own tooltip, so the shell shows nothing for it.
// The tray panel and the icons kept on the bar must agree on this text.
inline std::wstring TrayIconTooltip(const std::wstring& tip, bool appTooltip)
{
    if (appTooltip)
        return {};
    std::wstring text;
    text.reserve(tip.size());
    for (wchar_t ch : tip)
        if (ch != L'\r')
            text.push_back(ch);
    while (!text.empty() && (text.back() == L'\n' || text.back() == L' '))
        text.pop_back();
    return text;
}

} // namespace atrium
