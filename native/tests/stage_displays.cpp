#include "settings.h"
#include "ui/stage_displays.h"
#include "ui/stage_manager.h"

#include <gtest/gtest.h>

#include <string>
#include <vector>

namespace {

atrium::DisplayInfo MakeDisplay(HMONITOR mon, const wchar_t* id, RECT bounds, bool primary)
{
    RECT work = bounds;
    work.bottom -= 48;
    return {mon, id, bounds, work, primary};
}

} // namespace

TEST(StageDisplaysTest, OuterEdgeAndTargets)
{
    auto* m1 = reinterpret_cast<HMONITOR>(static_cast<uintptr_t>(1));
    auto* m2 = reinterpret_cast<HMONITOR>(static_cast<uintptr_t>(2));
    auto* m3 = reinterpret_cast<HMONITOR>(static_cast<uintptr_t>(3));

    const std::vector<atrium::DisplayInfo> single = {MakeDisplay(m1, L"disp-1", RECT{0, 0, 1920, 1080}, true)};
    EXPECT_TRUE(!atrium::ResolveStageSideForDisplay(single, 0, false, true)) << "single display follows default left";
    EXPECT_TRUE(atrium::ResolveStageSideForDisplay(single, 0, true, true)) << "single display follows default right";

    // Left secondary with negative X + right primary (typical dual-screen topology).
    const std::vector<atrium::DisplayInfo> leftSecRightPri = {
        MakeDisplay(m1, L"pri", RECT{0, 0, 1707, 1067}, true),
        MakeDisplay(m2, L"sec-left", RECT{-1707, 0, 0, 1067}, false),
    };
    const auto allOuter = atrium::ResolveStageDisplayTargets(leftSecRightPri, L"all", L"", false, true);
    EXPECT_TRUE(allOuter.size() == 2 && allOuter[0].id == L"pri" && allOuter[0].onRight && allOuter[1].id == L"sec-left" && !allOuter[1].onRight)
        << "left secondary uses left edge and right primary uses right outer edge";

    const auto allDefault = atrium::ResolveStageDisplayTargets(leftSecRightPri, L"all", L"", false, false);
    EXPECT_TRUE(allDefault.size() == 2 && !allDefault[0].onRight && !allDefault[1].onRight) << "without outerEdge all displays follow global stageOnRight";

    // Left primary + right secondary.
    const std::vector<atrium::DisplayInfo> leftPriRightSec = {
        MakeDisplay(m1, L"pri-left", RECT{0, 0, 1920, 1080}, true),
        MakeDisplay(m2, L"sec-right", RECT{1920, 0, 3840, 1080}, false),
    };
    const auto lrOuter = atrium::ResolveStageDisplayTargets(leftPriRightSec, L"all", L"", true, true);
    EXPECT_TRUE(lrOuter.size() == 2 && !lrOuter[0].onRight && lrOuter[1].onRight) << "left primary uses left edge and right secondary uses right edge";

    // Three displays: left, center, right.
    const std::vector<atrium::DisplayInfo> three = {
        MakeDisplay(m1, L"left", RECT{-1920, 0, 0, 1080}, false),
        MakeDisplay(m2, L"center", RECT{0, 0, 1920, 1080}, true),
        MakeDisplay(m3, L"right", RECT{1920, 0, 3840, 1080}, false),
    };
    const auto threeOuter = atrium::ResolveStageDisplayTargets(three, L"all", L"", true, true);
    EXPECT_TRUE(threeOuter.size() == 3 && !threeOuter[0].onRight && threeOuter[1].onRight && threeOuter[2].onRight)
        << "three-screen outer edges place left on left, right on right, center falls back to stageOnRight";

    // Vertically stacked displays: no horizontal neighbors, fall back to stageOnRight.
    const std::vector<atrium::DisplayInfo> stacked = {
        MakeDisplay(m1, L"bottom", RECT{0, 0, 1920, 1080}, true),
        MakeDisplay(m2, L"top", RECT{0, -1080, 1920, 0}, false),
    };
    const auto stackedOuter = atrium::ResolveStageDisplayTargets(stacked, L"all", L"", false, true);
    EXPECT_TRUE(stackedOuter.size() == 2 && !stackedOuter[0].onRight && !stackedOuter[1].onRight)
        << "stacked displays with no horizontal neighbors fall back to stageOnRight";

    // Desktop-only mode selects desktopDisplay or falls back to primary.
    const auto desktopPicked = atrium::ResolveStageDisplayTargets(leftSecRightPri, L"desktop", L"sec-left", true, true);
    EXPECT_TRUE(desktopPicked.size() == 1 && desktopPicked[0].id == L"sec-left" && desktopPicked[0].onRight)
        << "desktop mode selects requested desktopDisplay and preserves stageOnRight";
    const auto desktopFallback = atrium::ResolveStageDisplayTargets(leftSecRightPri, L"desktop", L"unplugged-id", false, true);
    EXPECT_TRUE(desktopFallback.size() == 1 && desktopFallback[0].id == L"pri" && !desktopFallback[0].onRight)
        << "desktop mode falls back to primary when desktopDisplay is disconnected";
}

TEST(StageDisplaysTest, StateJsonAndDesktopStow)
{
    atrium::StageHostSavedState v1;
    EXPECT_TRUE(atrium::ParseStageHostStateJson(LR"({"parked":[{"hwnd":1234,"key":"app.exe|4d2"}],"sets":[["app.exe|4d2"]]})", v1)) << "v1 stage.json parses";
    EXPECT_TRUE(v1.byDisplay.empty() && v1.legacy.has_value() && v1.legacy->parked.size() == 1 && v1.legacy->parked[0].hwnd == 1234 &&
                v1.legacy->parked[0].key == L"app.exe|4d2" && v1.legacy->sets.size() == 1)
        << "v1 stage.json populates legacy fallback";

    std::unordered_map<std::wstring, atrium::StageDisplaySavedState> map;
    map[L"disp-pri"] = {{{1001, L"a.exe|3e9"}}, {{L"a.exe|3e9"}}};
    map[L"disp-sec"] = {{{2002, L"b.exe|7d2"}}, {{L"b.exe|7d2"}}};
    const std::wstring jsonText = atrium::SerializeStageHostStateJson(map);
    atrium::StageHostSavedState v2;
    EXPECT_TRUE(atrium::ParseStageHostStateJson(jsonText, v2)) << "v2 multi-monitor stage.json parses";
    EXPECT_TRUE(!v2.legacy.has_value() && v2.byDisplay.size() == 2 && v2.byDisplay.at(L"disp-pri").parked[0].hwnd == 1001 &&
                v2.byDisplay.at(L"disp-sec").parked[0].key == L"b.exe|7d2")
        << "v2 multi-monitor stage.json round-trips per-display state";

    auto* m1 = reinterpret_cast<HMONITOR>(static_cast<uintptr_t>(1));
    auto* m2 = reinterpret_cast<HMONITOR>(static_cast<uintptr_t>(2));
    EXPECT_TRUE(atrium::IsDesktopStowOnMonitor(m1, m1) && !atrium::IsDesktopStowOnMonitor(m1, m2) && !atrium::IsDesktopStowOnMonitor(nullptr, nullptr))
        << "desktop stow predicate isolates by monitor";
}

TEST(StageDisplaysTest, SettingsRoundTrip)
{
    atrium::Settings s;
    atrium::Settings parsed;
    EXPECT_TRUE(s.stageDisplayMode == L"desktop" && !s.stageOuterEdge) << "stageDisplayMode defaults to desktop and stageOuterEdge defaults to false";
    s.stageDisplayMode = L"all";
    s.stageOuterEdge = true;
    EXPECT_TRUE(atrium::Settings::FromJson(s.ToJson(), atrium::Settings{}, parsed) && parsed.stageDisplayMode == L"all" && parsed.stageOuterEdge)
        << "stageDisplayMode and stageOuterEdge survive round trip";
    EXPECT_TRUE(atrium::Settings::FromJson(LR"({"stageDisplayMode":"bogus","stageOuterEdge":"bad"})", s, parsed) && parsed.stageDisplayMode == L"desktop" &&
                parsed.stageOuterEdge)
        << "invalid stageDisplayMode normalizes to desktop and malformed stageOuterEdge retains previous value";
}

TEST(StageDisplaysTest, PlanStageResumePreservesGroupsAndPromotesForegroundGroup)
{
    atrium::StageDisplaySavedState saved;
    saved.parked = {
        {101, L"appA|1", 1001},
        {102, L"appA|2", 1002},
        {201, L"appB|1", 2001},
        {301, L"appC|1", 3001},
    };
    saved.sets = {
        {L"appA|1", L"appA|2"},
        {L"appB|1"},
    };
    const std::vector<atrium::StageSavedWindow> savedStage = {{401, L"appD|1", 4001}, {402, L"appE|1", 4002}};
    std::unordered_map<uintptr_t, atrium::StageLiveWindow> liveValid = {
        {101, {L"appA|1", 1001}}, {102, {L"appA|2", 1002}}, {201, {L"appB|1", 2001}}, {401, {L"appD|1", 4001}}, {402, {L"appE|1", 4002}},
    }; // 301 exited

    // Foreground is unrelated / on desktop: keep all valid parked groups and preserved stage.
    const auto resumeSameStage = atrium::PlanStageResume(saved, savedStage, liveValid, 0);
    ASSERT_EQ(resumeSameStage.toPark.size(), 3u);
    EXPECT_EQ(resumeSameStage.toPark[0].hwnd, 101u);
    EXPECT_EQ(resumeSameStage.toPark[1].hwnd, 102u);
    EXPECT_EQ(resumeSameStage.toPark[2].hwnd, 201u);
    ASSERT_EQ(resumeSameStage.recent.size(), 2u);
    EXPECT_EQ(resumeSameStage.recent[0], (std::vector<std::wstring>{L"appA|1", L"appA|2"}));
    EXPECT_EQ(resumeSameStage.recent[1], (std::vector<std::wstring>{L"appB|1"}));
    EXPECT_EQ(resumeSameStage.stage, (std::vector<std::wstring>{L"appD|1", L"appE|1"}));

    // User Alt+Tabbed to window 102 during the game: promote its full multi-window group onto stage
    // and move the previously staged group to the top of the strip so none of its windows are orphaned.
    const auto resumePromoted = atrium::PlanStageResume(saved, savedStage, liveValid, 102);
    EXPECT_EQ(resumePromoted.stage, (std::vector<std::wstring>{L"appA|1", L"appA|2"}));
    ASSERT_EQ(resumePromoted.toPark.size(), 3u);
    EXPECT_EQ(resumePromoted.toPark[0].hwnd, 201u);
    EXPECT_EQ(resumePromoted.toPark[1].hwnd, 401u);
    EXPECT_EQ(resumePromoted.toPark[2].hwnd, 402u);
    ASSERT_EQ(resumePromoted.recent.size(), 2u);
    EXPECT_EQ(resumePromoted.recent[0], (std::vector<std::wstring>{L"appD|1", L"appE|1"}));
    EXPECT_EQ(resumePromoted.recent[1], (std::vector<std::wstring>{L"appB|1"}));

    // Active Stage group on another virtual desktop while resuming onto an unrelated foreground app on the
    // current desktop: park the other-desktop group at recent[0] instead of letting Update() overwrite it.
    liveValid[900] = {L"appX|900", 9000};
    const std::unordered_set<uintptr_t> otherDesktop = {101, 102, 201, 401, 402};
    const auto resumeOtherDesktop = atrium::PlanStageResume(saved, savedStage, liveValid, 900, otherDesktop);
    EXPECT_TRUE(resumeOtherDesktop.stage.empty());
    ASSERT_EQ(resumeOtherDesktop.toPark.size(), 5u);
    EXPECT_EQ(resumeOtherDesktop.toPark[3].hwnd, 401u);
    EXPECT_EQ(resumeOtherDesktop.toPark[4].hwnd, 402u);
    ASSERT_EQ(resumeOtherDesktop.recent.size(), 3u);
    EXPECT_EQ(resumeOtherDesktop.recent[0], (std::vector<std::wstring>{L"appD|1", L"appE|1"}));
    EXPECT_EQ(resumeOtherDesktop.recent[1], (std::vector<std::wstring>{L"appA|1", L"appA|2"}));
    EXPECT_EQ(resumeOtherDesktop.recent[2], (std::vector<std::wstring>{L"appB|1"}));
    liveValid.erase(900);

    // Parked group split across virtual desktops: promoting current-desktop 102 keeps off-desktop 101 parked
    // instead of pulling it onto the active desktop's stage where Update() cannot re-park it.
    const auto resumeSplitGroup = atrium::PlanStageResume(saved, savedStage, liveValid, 102, {101});
    EXPECT_EQ(resumeSplitGroup.stage, (std::vector<std::wstring>{L"appA|2"}));
    ASSERT_EQ(resumeSplitGroup.toPark.size(), 4u);
    EXPECT_EQ(resumeSplitGroup.toPark[0].hwnd, 101u);
    EXPECT_EQ(resumeSplitGroup.toPark[1].hwnd, 201u);
    EXPECT_EQ(resumeSplitGroup.toPark[2].hwnd, 401u);
    EXPECT_EQ(resumeSplitGroup.toPark[3].hwnd, 402u);
    ASSERT_EQ(resumeSplitGroup.recent.size(), 3u);
    EXPECT_EQ(resumeSplitGroup.recent[0], (std::vector<std::wstring>{L"appD|1", L"appE|1"}));
    EXPECT_EQ(resumeSplitGroup.recent[1], (std::vector<std::wstring>{L"appA|1"}));
    EXPECT_EQ(resumeSplitGroup.recent[2], (std::vector<std::wstring>{L"appB|1"}));

    // Multiple off-desktop members of the promoted group stay grouped together in recent[].
    atrium::StageDisplaySavedState splitThreeSaved = saved;
    splitThreeSaved.parked.push_back({103, L"appA|3", 1003});
    splitThreeSaved.sets[0].emplace_back(L"appA|3");
    liveValid[103] = {L"appA|3", 1003};
    const auto resumeSplitThree = atrium::PlanStageResume(splitThreeSaved, savedStage, liveValid, 102, {101, 103});
    EXPECT_EQ(resumeSplitThree.stage, (std::vector<std::wstring>{L"appA|2"}));
    ASSERT_EQ(resumeSplitThree.toPark.size(), 5u);
    EXPECT_EQ(resumeSplitThree.toPark[0].hwnd, 101u);
    EXPECT_EQ(resumeSplitThree.toPark[1].hwnd, 201u);
    EXPECT_EQ(resumeSplitThree.toPark[2].hwnd, 103u);
    ASSERT_EQ(resumeSplitThree.recent.size(), 3u);
    EXPECT_EQ(resumeSplitThree.recent[1], (std::vector<std::wstring>{L"appA|1", L"appA|3"}));
    liveValid.erase(103);

    // Recycled HWND (either a different app 101 or a new PID 102 of the same app) must not be matched or re-parked.
    liveValid[101] = {L"notepad.exe|101", 1011};
    liveValid[102] = {L"appA|2", 9999};
    const auto resumeRecycled = atrium::PlanStageResume(saved, savedStage, liveValid, 0);
    ASSERT_EQ(resumeRecycled.toPark.size(), 1u);
    EXPECT_EQ(resumeRecycled.toPark[0].hwnd, 201u);
    ASSERT_EQ(resumeRecycled.recent.size(), 1u);
    EXPECT_EQ(resumeRecycled.recent[0], (std::vector<std::wstring>{L"appB|1"}));
}

TEST(StageDisplaysTest, SelectStageMinimizeOwnerIsolatesByDisplay)
{
    auto* m1 = reinterpret_cast<HMONITOR>(static_cast<uintptr_t>(1));
    auto* m2 = reinterpret_cast<HMONITOR>(static_cast<uintptr_t>(2));
    using C = atrium::StageMinimizeCandidate;

    const std::vector<C> both = {{m1, true, false, false, true, true, true}, {m2, true, false, false, true, true, true}};
    EXPECT_EQ(atrium::SelectStageMinimizeOwner(both, m2), 1);
    EXPECT_EQ(atrium::SelectStageMinimizeOwner(both, m1), 0);

    // Stale parked_ on m1 after cross-display move: m2 adopts when minimizeToStrip is on, never m1; off -> Genie (-1).
    const std::vector<C> staleParked = {{m1, true, true, false, true, false, true}, {m2, true, false, false, true, false, true}};
    EXPECT_EQ(atrium::SelectStageMinimizeOwner(staleParked, m2), 1);
    EXPECT_EQ(atrium::SelectStageMinimizeOwner(staleParked, m1), 0);
    const std::vector<C> stripOff = {{m1, true, true, false, false, false, true}, {m2, true, false, false, false, false, true}};
    EXPECT_EQ(atrium::SelectStageMinimizeOwner(stripOff, m2), -1);
    EXPECT_EQ(atrium::SelectStageMinimizeOwner(stripOff, m1), 0);

    // Excluded window on m2 and dock-minimized window remembered by no stage return -1.
    const std::vector<C> excluded = {{m1, true, false, false, true, true, true}, {m2, true, false, false, true, false, false}};
    EXPECT_EQ(atrium::SelectStageMinimizeOwner(excluded, m2), -1);
    const std::vector<C> dockMin = {{m1, true, false, false, true, false, true}, {m2, true, false, false, true, false, true}};
    EXPECT_EQ(atrium::SelectStageMinimizeOwner(dockMin, m2), -1);

    // Desktop-only mode: m1 owns m1 windows, never m2 windows even with stale state.
    const std::vector<C> desktop = {{m1, true, true, false, true, true, true}};
    EXPECT_EQ(atrium::SelectStageMinimizeOwner(desktop, m1), 0);
    EXPECT_EQ(atrium::SelectStageMinimizeOwner(desktop, m2), -1);
    EXPECT_EQ(atrium::SelectStageMinimizeOwner(desktop, nullptr), -1);
}

// StageHost defers replacing stages while any scope is open (a COM call inside one pumps messages).
TEST(StageDisplaysTest, BusyScopeNests)
{
    using Busy = atrium::StageManager::BusyScope;
    EXPECT_FALSE(Busy::Any());
    {
        const Busy outer;
        EXPECT_TRUE(Busy::Any());
        {
            const Busy inner;
            EXPECT_TRUE(Busy::Any());
        }
        EXPECT_TRUE(Busy::Any());
    }
    EXPECT_FALSE(Busy::Any());
}
