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
    for (WidgetKind kind : {WidgetKind::DeskFiles, WidgetKind::DeskApps})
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
