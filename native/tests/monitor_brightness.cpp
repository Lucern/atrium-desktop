#include "shell/monitor_brightness.h"

#include <gtest/gtest.h>

using namespace atrium;

TEST(MonitorBrightnessTest, NormalizesAndDenormalizesRanges)
{
    EXPECT_EQ(NormalizeBrightness(50, 0, 100), 50);
    EXPECT_EQ(NormalizeBrightness(150, 100, 200), 50);
    EXPECT_EQ(NormalizeBrightness(300, 100, 200), 100);
    EXPECT_EQ(NormalizeBrightness(10, 50, 50), -1);

    EXPECT_EQ(DenormalizeBrightness(50, 0, 100), 50u);
    EXPECT_EQ(DenormalizeBrightness(50, 100, 200), 150u);
    EXPECT_EQ(DenormalizeBrightness(-10, 20, 80), 20u);
    EXPECT_EQ(DenormalizeBrightness(150, 20, 80), 80u);
}

TEST(MonitorBrightnessTest, MatchesWmiInstanceToCcdDevicePath)
{
    EXPECT_TRUE(WmiInstanceMatchesDevicePath(L"DISPLAY\\LEN40A9\\4&12345678&0&UID123_0",
                                             L"\\\\?\\DISPLAY#LEN40A9#4&12345678&0&UID123#{e6f07b5f-ee97-4a90-b076-33f57bf4eaa7}"));
    EXPECT_TRUE(
        WmiInstanceMatchesDevicePath(L"display\\del41c2\\5&abc&0&uid4356_0", L"\\\\?\\DISPLAY#DEL41C2#5&ABC&0&UID4356#{e6f07b5f-ee97-4a90-b076-33f57bf4eaa7}"));
    EXPECT_FALSE(
        WmiInstanceMatchesDevicePath(L"DISPLAY\\LEN40A9\\4&1234&0&UID123_0", L"\\\\?\\DISPLAY#DEL41C2#5&ABC&0&UID4356#{e6f07b5f-ee97-4a90-b076-33f57bf4eaa7}"));
    EXPECT_FALSE(WmiInstanceMatchesDevicePath(L"", L"\\\\?\\DISPLAY#LEN40A9#1&2#{guid}"));
}

TEST(MonitorBrightnessTest, DetectsGenericMonitorNames)
{
    EXPECT_TRUE(IsGenericMonitorName(L""));
    EXPECT_TRUE(IsGenericMonitorName(L"   "));
    EXPECT_TRUE(IsGenericMonitorName(L"Generic PnP Monitor"));
    EXPECT_TRUE(IsGenericMonitorName(L"Integrated Monitor"));
    EXPECT_FALSE(IsGenericMonitorName(L"DELL U2723QE"));
    EXPECT_FALSE(IsGenericMonitorName(L"LG UltraGear"));
}

TEST(MonitorBrightnessTest, AggregatesPrimaryFirstThenFirstValid)
{
    std::vector<DisplayBrightness> empty;
    EXPECT_EQ(AggregateBrightness(empty), -1);

    std::vector<DisplayBrightness> extOnly{
        {.id = L"ext1", .name = L"LG", .primary = false, .brightness = 64},
        {.id = L"ext2", .name = L"Dell", .primary = true, .brightness = 80},
    };
    EXPECT_EQ(AggregateBrightness(extOnly), 80);

    std::vector<DisplayBrightness> fallbackFirst{
        {.id = L"ext1", .name = L"LG", .primary = false, .brightness = 42},
        {.id = L"ext2", .name = L"Dell", .primary = true, .brightness = -1},
    };
    EXPECT_EQ(AggregateBrightness(fallbackFirst), 42);
}

TEST(MonitorBrightnessTest, NumbersDisplaysOfOneName)
{
    std::vector<DisplayBrightness> d(3);
    d[0].name = L"DELL U2720Q";
    d[1].name = L"Built-in display";
    d[2].name = L"DELL U2720Q";
    NumberSameNames(d);
    EXPECT_EQ(d[0].name, L"DELL U2720Q 1");
    EXPECT_EQ(d[1].name, L"Built-in display");
    EXPECT_EQ(d[2].name, L"DELL U2720Q 2");
}
