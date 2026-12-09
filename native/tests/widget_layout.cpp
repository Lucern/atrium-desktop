#include "shell/desktop_shelf.h"
#include "ui/now_playing_card.h"
#include "ui/widget_faces.h"

#include <gtest/gtest.h>

using namespace atrium;

// The card's own numbers come back from the shared layout, so the music widget draws its rows.
TEST(WidgetLayoutTest, NowPlayingLayoutIsTheCard)
{
    const NowPlayingLayout l = NowPlayingLayoutFor(360, 150, 14);
    EXPECT_FLOAT_EQ(l.art, 52);
    EXPECT_FLOAT_EQ(l.artRadius, 12);
    EXPECT_FLOAT_EQ(l.textX, 78);
    EXPECT_FLOAT_EQ(l.barsRight, 340);
    EXPECT_FLOAT_EQ(l.barsY, 40);
    EXPECT_FLOAT_EQ(l.trackY, 82);
    EXPECT_FLOAT_EQ(l.controlsY, 116);
}

// In a medium cell everything stays inside the widgets' padding.
TEST(WidgetLayoutTest, NowPlayingLayoutFitsTheMediumCell)
{
    const float w = WidgetWidth(WidgetSize::Medium), h = WidgetHeight(WidgetSize::Medium);
    const NowPlayingLayout l = NowPlayingLayoutFor(w, h, 16);
    EXPECT_FLOAT_EQ(l.Art().left, 16);
    EXPECT_FLOAT_EQ(l.Art().top, 16);
    EXPECT_FLOAT_EQ(l.controlsY + l.playR, h - 16);
    EXPECT_GT(l.trackY, l.Art().bottom);
    EXPECT_LT(l.trackY, l.controlsY - l.playR);
    EXPECT_LE(l.Control(1).x + l.playR, w - 16);
}

// The organizers' rows divide what their header leaves exactly: whole rows, no part of one.
TEST(WidgetLayoutTest, ShelfRowsFillTheirCell)
{
    EXPECT_FALSE(WidgetSupports(WidgetKind::DeskFiles, WidgetSize::Small));
    EXPECT_TRUE(WidgetSupports(WidgetKind::DeskFiles, WidgetSize::Medium));
    EXPECT_TRUE(WidgetSupports(WidgetKind::DeskFiles, WidgetSize::Large));
    EXPECT_TRUE(WidgetSupports(WidgetKind::DeskApps, WidgetSize::Small));
    EXPECT_TRUE(WidgetSupports(WidgetKind::DeskApps, WidgetSize::Medium));
    EXPECT_TRUE(WidgetSupports(WidgetKind::DeskApps, WidgetSize::Large));
    for (WidgetKind kind : {WidgetKind::DeskFiles, WidgetKind::DeskApps}) {
        for (WidgetSize size : {WidgetSize::Small, WidgetSize::Medium, WidgetSize::Large}) {
            if (!WidgetSupports(kind, size))
                continue;
            for (bool hideNames : {false, true}) {
                const float row = ShelfRowHeight(kind, size, hideNames), h = WidgetHeight(size);
                EXPECT_GT(row, 40.f);
                EXPECT_LE(row, h - 32);
            }
        }
    }
}

TEST(DesktopShelfTest, SortsTheDesktopByKind)
{
    EXPECT_EQ(ShelfKindOf(L"Steam.lnk", false), ShelfKind::App);
    EXPECT_EQ(ShelfKindOf(L"Site.URL", false), ShelfKind::App);
    EXPECT_EQ(ShelfKindOf(L"Report.docx", false), ShelfKind::Document);
    EXPECT_EQ(ShelfKindOf(L"Budget.et", false), ShelfKind::Document);
    EXPECT_EQ(ShelfKindOf(L"photo.HEIC", false), ShelfKind::Picture);
    EXPECT_EQ(ShelfKindOf(L"backup.7z", false), ShelfKind::Archive);
    EXPECT_EQ(ShelfKindOf(L"notes", false), ShelfKind::Other);
    EXPECT_EQ(ShelfKindOf(L"Projects.zip", true), ShelfKind::Folder); // a folder whatever its name
}

TEST(DesktopShelfTest, ShelfRemoveAndRestoreDesktopAndPinnedItems)
{
    const std::vector<ShelfItem> shelf{
        {L"Notes", L"C:\\Users\\Demo\\Desktop\\notes.txt", false, ShelfKind::Document, 1, nullptr},
        {L"Photo", L"C:\\Users\\Demo\\Desktop\\pic.png", false, ShelfKind::Picture, 1, nullptr},
        {L"Tool", L"C:\\Users\\Demo\\Desktop\\Tool.lnk", false, ShelfKind::App, 1, nullptr},
        {L"Report", L"D:\\Work\\report.docx", true, ShelfKind::Document, 1, nullptr},
    };
    WidgetContent content;
    content.pins.push_back({L"D:\\Work\\report.docx", L"Report"});

    auto vis = ShelfVisibleItems(WidgetKind::DeskFiles, content, shelf);
    ASSERT_EQ(vis.size(), 3u);
    EXPECT_EQ(vis[0], 0u);
    EXPECT_EQ(vis[1], 1u);
    EXPECT_EQ(vis[2], 3u);

    // Removing a desktop item records it in `hidden`; removing a pinned external item erases it from `pins`.
    ShelfRemoveItem(content, L"c:\\users\\demo\\desktop\\notes.txt", true, 200);
    ShelfRemoveItem(content, L"d:\\work\\report.docx", false, 200);
    EXPECT_TRUE(content.pins.empty());
    ASSERT_EQ(content.hidden.size(), 1u);

    vis = ShelfVisibleItems(WidgetKind::DeskFiles, content, shelf);
    ASSERT_EQ(vis.size(), 1u);
    EXPECT_EQ(vis[0], 1u);

    // Re-adding the hidden desktop item clears `hidden` and restores it.
    EXPECT_TRUE(ShelfAddPaths(WidgetKind::DeskFiles, content, {L"C:\\Users\\Demo\\Desktop\\notes.txt"}, 200));
    EXPECT_TRUE(content.hidden.empty());
    vis = ShelfVisibleItems(WidgetKind::DeskFiles, content, shelf);
    ASSERT_EQ(vis.size(), 2u);
}

TEST(DesktopShelfTest, ShelfDropAddsCrossBoxItemsAndClearsBlockingFilter)
{
    const std::vector<ShelfItem> shelf{
        {L"App", L"C:\\Users\\Demo\\Desktop\\App.lnk", false, ShelfKind::App, 1, nullptr},
        {L"Spec", L"C:\\Users\\Demo\\Desktop\\spec.md", false, ShelfKind::Document, 1, nullptr},
        {L"Photo", L"D:\\Media\\shot.jpg", true, ShelfKind::Picture, 1, nullptr},
    };

    WidgetContent filesBox;
    filesBox.text = L"pic"; // active Pictures filter
    EXPECT_TRUE(ShelfAddPaths(WidgetKind::DeskFiles, filesBox, {L"D:\\Media\\shot.jpg", L"d:\\media\\shot.jpg"}, 200));
    EXPECT_EQ(filesBox.pins.size(), 1u);
    EXPECT_EQ(filesBox.text, L"pic"); // compatible item preserves filter

    // Dropping a desktop .lnk (Other under DeskFiles filters) clears an incompatible filter and pins cross-box.
    EXPECT_TRUE(ShelfAddPaths(WidgetKind::DeskFiles, filesBox, {L"C:\\Users\\Demo\\Desktop\\App.lnk"}, 200));
    EXPECT_TRUE(filesBox.text.empty());
    auto filesVis = ShelfVisibleItems(WidgetKind::DeskFiles, filesBox, shelf);
    EXPECT_EQ(filesVis.size(), 3u);

    WidgetContent appsBox;
    EXPECT_TRUE(ShelfAddPaths(WidgetKind::DeskApps, appsBox, {L"C:\\Users\\Demo\\Desktop\\spec.md"}, 200));
    auto appsVis = ShelfVisibleItems(WidgetKind::DeskApps, appsBox, shelf);
    EXPECT_EQ(appsVis.size(), 2u);
}

TEST(DesktopShelfTest, ShelfDragReorderPersistsOrderAndPreservesHiddenFilterItems)
{
    const std::vector<ShelfItem> shelf{
        {L"DocA", L"C:\\Desktop\\a.docx", false, ShelfKind::Document, 1, nullptr},
        {L"PicB", L"C:\\Desktop\\b.png", false, ShelfKind::Picture, 1, nullptr},
        {L"DocC", L"C:\\Desktop\\c.docx", false, ShelfKind::Document, 1, nullptr},
        {L"DocD", L"C:\\Desktop\\d.docx", false, ShelfKind::Document, 1, nullptr},
    };
    WidgetContent content;
    content.order = {L"C:\\Desktop\\b.png", L"C:\\Desktop\\d.docx", L"C:\\Desktop\\a.docx", L"C:\\Desktop\\c.docx"};
    content.text = L"doc";

    auto vis = ShelfVisibleItems(WidgetKind::DeskFiles, content, shelf);
    ASSERT_EQ(vis, (std::vector<size_t>{3u, 0u, 2u}));
    std::vector<std::wstring> visiblePaths;
    visiblePaths.reserve(vis.size());
    for (size_t idx : vis)
        visiblePaths.push_back(shelf[idx].path);

    // Move first visible item (DocD) to last slot (index 2).
    ShelfReorder(content.order, visiblePaths, 0, 2, 400);
    vis = ShelfVisibleItems(WidgetKind::DeskFiles, content, shelf);
    EXPECT_EQ(vis, (std::vector<size_t>{0u, 2u, 3u}));

    // Switching back to All keeps PicB preserved in `order`.
    content.text.clear();
    const auto allVis = ShelfVisibleItems(WidgetKind::DeskFiles, content, shelf);
    EXPECT_EQ(allVis, (std::vector<size_t>{0u, 2u, 3u, 1u}));
}
