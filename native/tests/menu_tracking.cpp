#include "shell/menu_tracking.h"

#include <gtest/gtest.h>

using namespace atrium;

namespace {

TEST(MenuTrackingTest, RecognisesShellMenuClasses)
{
    EXPECT_TRUE(IsShellMenuWindowClass(L"#32768"));
    EXPECT_TRUE(IsShellMenuWindowClass(L"Xaml_WindowedPopupClass"));
    EXPECT_TRUE(IsShellMenuWindowClass(L"Microsoft.UI.Content.PopupWindowSiteBridge"));
    EXPECT_TRUE(IsShellMenuWindowClass(L"XamlExplorerHostIslandWindow"));
    EXPECT_FALSE(IsShellMenuWindowClass(L"AtriumDesktopAgentDropOverlay"));
    EXPECT_FALSE(IsShellMenuWindow(nullptr));
}

TEST(MenuTrackingTest, Win32MenuLoopFlagsAreTracked)
{
    GUITHREADINFO gui{sizeof(gui)};
    EXPECT_FALSE(IsTrackingSystemMenu(gui, nullptr));
    gui.flags = GUI_INMENUMODE;
    EXPECT_TRUE(IsTrackingSystemMenu(gui, nullptr));
    gui.flags = 0;
    gui.hwndMenuOwner = reinterpret_cast<HWND>(1);
    EXPECT_TRUE(IsTrackingSystemMenu(gui, nullptr));
}

TEST(MenuTrackingTest, WinUiPopupCaptureIsNotADrag)
{
    // Windows 11's Explorer context menus have no menu-loop flags: their popup site
    // captures the mouse while "App extensions" and other submenus open.
    WNDCLASSW cls{};
    cls.hInstance = GetModuleHandleW(nullptr);
    cls.lpfnWndProc = DefWindowProcW;
    cls.lpszClassName = L"Microsoft.UI.Content.PopupWindowSiteBridge";
    ASSERT_NE(RegisterClassW(&cls), 0);
    cls.lpszClassName = L"AtriumTestDragWindow";
    ASSERT_NE(RegisterClassW(&cls), 0);
    HWND menu = CreateWindowExW(WS_EX_NOACTIVATE, L"Microsoft.UI.Content.PopupWindowSiteBridge", L"", WS_POPUP, 0, 0, 100, 100, nullptr, nullptr,
                                cls.hInstance, nullptr);
    HWND drag = CreateWindowExW(WS_EX_TOOLWINDOW, L"AtriumTestDragWindow", L"", WS_POPUP, 0, 0, 100, 100, nullptr, nullptr, cls.hInstance, nullptr);
    ASSERT_NE(menu, nullptr);
    ASSERT_NE(drag, nullptr);

    GUITHREADINFO gui{sizeof(gui)};
    gui.hwndCapture = menu;
    EXPECT_TRUE(IsTrackingSystemMenu(gui, nullptr));
    EXPECT_TRUE(IsTrackingSystemMenu(gui, menu));
    gui.hwndCapture = nullptr;
    EXPECT_TRUE(IsTrackingSystemMenu(gui, menu)) << "the popup itself is foreground";
    gui.hwndCapture = drag;
    EXPECT_FALSE(IsTrackingSystemMenu(gui, nullptr)) << "an ordinary capture is still a file drag";

    DestroyWindow(drag);
    DestroyWindow(menu);
    UnregisterClassW(L"AtriumTestDragWindow", cls.hInstance);
    UnregisterClassW(L"Microsoft.UI.Content.PopupWindowSiteBridge", cls.hInstance);
}

} // namespace
