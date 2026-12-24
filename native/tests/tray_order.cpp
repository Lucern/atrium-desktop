#include "shell/tray_order.h"
#include "ui/genie_minimize.h"

#include <gtest/gtest.h>

#include <vector>

using namespace atrium;

namespace {

TrayIcon Icon(std::wstring hostKey = {}, std::wstring recordId = {}, std::wstring exe = {}, std::wstring tip = {})
{
    TrayIcon icon;
    icon.hostKey = std::move(hostKey);
    icon.recordId = std::move(recordId);
    icon.exe = std::move(exe);
    icon.tip = std::move(tip);
    return icon;
}

std::vector<std::wstring> Ids(const std::vector<TrayIcon>& icons) { return TrayIconIds(icons); }

TEST(TrayOrderTest, StableIdPrefersTheHostsOwnKeys)
{
    EXPECT_EQ(TrayIconStableId(Icon(L"host-a", L"record-a", L"C:\\app\\a.exe", L"A")), L"host:host-a");
    EXPECT_EQ(TrayIconStableId(Icon({}, L"record-a", L"C:\\app\\a.exe", L"A")), L"record:record-a");
    EXPECT_EQ(TrayIconStableId(Icon({}, {}, L"C:\\APP\\A.exe", L"A")), L"exe:c:\\app\\a.exe|A");
    EXPECT_TRUE(TrayIconStableId(Icon()).empty());
    EXPECT_EQ(TrayIconIds({Icon(L"a"), Icon(), Icon(L"b")}), (std::vector<std::wstring>{L"host:a", L"host:b"}));
}

TEST(TrayOrderTest, SavedOrderComesFirstAndNewIconsKeepTheirs)
{
    std::vector<TrayIcon> icons{Icon(L"a"), Icon(L"b"), Icon(L"c"), Icon(L"d")};
    OrderTrayIcons(icons, {L"host:c", L"host:a", L"host:gone", L"host:c"});
    EXPECT_EQ(Ids(icons), (std::vector<std::wstring>{L"host:c", L"host:a", L"host:b", L"host:d"}));
    OrderTrayIcons(icons, {});
    EXPECT_EQ(Ids(icons), (std::vector<std::wstring>{L"host:c", L"host:a", L"host:b", L"host:d"}));
}

TEST(TrayOrderTest, PinnedIconsLeaveThePanel)
{
    std::vector<TrayIcon> icons{Icon(L"a"), Icon(L"b"), Icon(L"c")};
    HidePinnedTrayIcons(icons, {L"host:b"});
    EXPECT_EQ(Ids(icons), (std::vector<std::wstring>{L"host:a", L"host:c"}));
    HidePinnedTrayIcons(icons, {});
    EXPECT_EQ(Ids(icons), (std::vector<std::wstring>{L"host:a", L"host:c"}));
}

TEST(TrayOrderTest, PinInsertsMovesAndIsBounded)
{
    std::vector<std::wstring> pins{L"a", L"b", L"c"};
    EXPECT_TRUE(PinTrayIcon(pins, L"x", 1));
    EXPECT_EQ(pins, (std::vector<std::wstring>{L"a", L"x", L"b", L"c"}));
    EXPECT_TRUE(PinTrayIcon(pins, L"x", 99)); // a kept icon dropped on the right moves, not duplicates
    EXPECT_EQ(pins, (std::vector<std::wstring>{L"a", L"b", L"c", L"x"}));
    EXPECT_FALSE(PinTrayIcon(pins, L"", 0));
    EXPECT_EQ(pins, (std::vector<std::wstring>{L"a", L"b", L"c", L"x"}));
    EXPECT_TRUE(UnpinTrayIcon(pins, L"b"));
    EXPECT_FALSE(UnpinTrayIcon(pins, L"b"));
    EXPECT_EQ(pins, (std::vector<std::wstring>{L"a", L"c", L"x"}));

    for (wchar_t ch = L'0'; ch <= L'9'; ++ch)
        EXPECT_TRUE(PinTrayIcon(pins, std::wstring(1, ch), pins.size()));
    for (wchar_t ch = L'A'; ch <= L'C'; ++ch)
        EXPECT_TRUE(PinTrayIcon(pins, std::wstring(1, ch), 0));
    EXPECT_EQ(pins.size(), 16u);
    EXPECT_FALSE(PinTrayIcon(pins, L"overflow", 0));
    EXPECT_EQ(pins.size(), 16u);
}

TEST(TrayOrderTest, TooltipTextMatchesTheSystemTray)
{
    EXPECT_EQ(TrayIconTooltip(L"微信", false), L"微信");
    EXPECT_EQ(TrayIconTooltip(L"PowerToys v0.103.3551\r\nSecond line\r\n", false), L"PowerToys v0.103.3551\nSecond line");
    EXPECT_EQ(TrayIconTooltip(L"Title\r\n \n  ", false), L"Title");
    EXPECT_EQ(TrayIconTooltip(L"  spaced  ", false), L"  spaced"); // leading spaces are the app's own
    EXPECT_TRUE(TrayIconTooltip(L"", false).empty());
    EXPECT_TRUE(TrayIconTooltip(L"An app draws this itself", true).empty()); // version 4, no NIF_SHOWTIP
}

TEST(TrayOrderTest, GenieSnapshotRetriesAreBounded)
{
    EXPECT_TRUE(ShouldRetryGenieSnapshot(1));
    EXPECT_TRUE(ShouldRetryGenieSnapshot(kGenieSnapshotRetries));
    EXPECT_FALSE(ShouldRetryGenieSnapshot(kGenieSnapshotRetries + 1));
    EXPECT_FALSE(ShouldRetryGenieSnapshot(1000));
}

} // namespace
