#include "ui/genie_minimize.h"

#include <dwmapi.h>
#include <gtest/gtest.h>

using namespace atrium;

namespace {

struct ScopedHwnd {
    HWND hwnd = nullptr;
    explicit ScopedHwnd(HWND h = nullptr) noexcept : hwnd(h) {}
    ScopedHwnd(const ScopedHwnd&) = delete;
    ScopedHwnd& operator=(const ScopedHwnd&) = delete;
    ScopedHwnd(ScopedHwnd&&) = delete;
    ScopedHwnd& operator=(ScopedHwnd&&) = delete;
    ~ScopedHwnd()
    {
        if (hwnd)
            DestroyWindow(hwnd);
    }
};

TEST(GenieMinimizeTest, MinimizableWindowCandidateRules)
{
    constexpr LONG kW = 1280, kH = 800;

    // Standard captioned desktop app.
    EXPECT_TRUE(IsMinimizableWindowCandidate(WS_OVERLAPPEDWINDOW, 0, false, kW, kH));

    // Qt / WPS frameless window: no WS_CAPTION, has WS_MINIMIZEBOX.
    EXPECT_TRUE(IsMinimizableWindowCandidate(WS_POPUP | WS_MINIMIZEBOX | WS_SYSMENU, 0, false, kW, kH));

    // Resizable frameless app window without WS_CAPTION or WS_MINIMIZEBOX.
    EXPECT_TRUE(IsMinimizableWindowCandidate(WS_POPUP | WS_THICKFRAME, 0, false, kW, kH));

    // WeCom-style owned window with WS_EX_APPWINDOW taskbar identity.
    EXPECT_TRUE(IsMinimizableWindowCandidate(WS_POPUP | WS_MINIMIZEBOX, WS_EX_APPWINDOW, true, kW, kH));
    EXPECT_TRUE(IsMinimizableWindowCandidate(WS_POPUP, WS_EX_APPWINDOW, true, kW, kH));

    // Tool windows, child windows, click-through overlays, and non-app popups must be rejected.
    EXPECT_FALSE(IsMinimizableWindowCandidate(WS_OVERLAPPEDWINDOW, WS_EX_TOOLWINDOW, false, kW, kH));
    EXPECT_FALSE(IsMinimizableWindowCandidate(WS_POPUP | WS_MINIMIZEBOX, WS_EX_TOOLWINDOW, false, kW, kH));
    EXPECT_FALSE(IsMinimizableWindowCandidate(WS_CHILD | WS_CAPTION, 0, false, kW, kH));
    EXPECT_FALSE(IsMinimizableWindowCandidate(WS_POPUP | WS_BORDER, 0, false, kW, kH));
    EXPECT_FALSE(IsMinimizableWindowCandidate(WS_POPUP | WS_CAPTION, 0, true, kW, kH));
    EXPECT_FALSE(IsMinimizableWindowCandidate(WS_POPUP | WS_MINIMIZEBOX, WS_EX_NOACTIVATE, false, kW, kH));
    EXPECT_FALSE(IsMinimizableWindowCandidate(WS_POPUP | WS_CAPTION, WS_EX_TRANSPARENT | WS_EX_LAYERED, false, kW, kH));
    EXPECT_FALSE(IsMinimizableWindowCandidate(WS_POPUP | WS_THICKFRAME, WS_EX_TOPMOST, false, kW, kH));
    EXPECT_FALSE(IsMinimizableWindowCandidate(WS_OVERLAPPEDWINDOW, 0, false, 0, 0));
}

TEST(GenieMinimizeTest, ProtectedGenieWindowClasses)
{
    EXPECT_TRUE(IsProtectedGenieWindowClass(L""));
    EXPECT_TRUE(IsProtectedGenieWindowClass(L"Shell_TrayWnd"));
    EXPECT_TRUE(IsProtectedGenieWindowClass(L"Shell_SecondaryTrayWnd"));
    EXPECT_TRUE(IsProtectedGenieWindowClass(L"Progman"));
    EXPECT_TRUE(IsProtectedGenieWindowClass(L"WorkerW"));
    EXPECT_TRUE(IsProtectedGenieWindowClass(L"Windows.UI.Core.CoreWindow"));
    EXPECT_TRUE(IsProtectedGenieWindowClass(L"tooltips_class32"));
    EXPECT_TRUE(IsProtectedGenieWindowClass(L"SysShadow"));
    EXPECT_TRUE(IsProtectedGenieWindowClass(L"#32768"));
    EXPECT_TRUE(IsProtectedGenieWindowClass(L"IME"));
    EXPECT_TRUE(IsProtectedGenieWindowClass(L"MSCTFIME UI"));
    EXPECT_TRUE(IsProtectedGenieWindowClass(L"GDI+ Window"));

    EXPECT_FALSE(IsProtectedGenieWindowClass(L"Qt652QWindowIcon"));
    EXPECT_FALSE(IsProtectedGenieWindowClass(L"WeWorkWindow"));
    EXPECT_FALSE(IsProtectedGenieWindowClass(L"Chrome_WidgetWin_1"));
}

TEST(GenieMinimizeTest, LiveHwndMinimizableChecks)
{
    EXPECT_FALSE(IsGenieMinimizableWindow(nullptr));

    const HINSTANCE inst = GetModuleHandleW(nullptr);

    // Hidden owner window (simulates WeCom hidden owner).
    ScopedHwnd hiddenOwner{CreateWindowExW(0, L"STATIC", L"HiddenOwner", WS_POPUP, -30000, -30000, 100, 100, nullptr, nullptr, inst, nullptr)};
    ASSERT_NE(hiddenOwner.hwnd, nullptr);
    EXPECT_FALSE(IsGenieMinimizableWindow(hiddenOwner.hwnd));

    // Visible frameless window with WS_MINIMIZEBOX (WPS / Qt style).
    ScopedHwnd framelessMin{
        CreateWindowExW(0, L"STATIC", L"FramelessMin", WS_POPUP | WS_MINIMIZEBOX | WS_VISIBLE, -30000, -30000, 400, 300, nullptr, nullptr, inst, nullptr)};
    ASSERT_NE(framelessMin.hwnd, nullptr);
    EXPECT_TRUE(IsGenieMinimizableWindow(framelessMin.hwnd));

    // Visible owned WS_EX_APPWINDOW (WeCom style).
    ScopedHwnd ownedApp{
        CreateWindowExW(WS_EX_APPWINDOW, L"STATIC", L"OwnedApp", WS_POPUP | WS_VISIBLE, -30000, -30000, 400, 300, hiddenOwner.hwnd, nullptr, inst, nullptr)};
    ASSERT_NE(ownedApp.hwnd, nullptr);
    EXPECT_TRUE(IsGenieMinimizableWindow(ownedApp.hwnd));

    // Owned popup without WS_EX_APPWINDOW must be rejected.
    ScopedHwnd ownedPopup{
        CreateWindowExW(0, L"STATIC", L"OwnedPopup", WS_POPUP | WS_CAPTION | WS_VISIBLE, -30000, -30000, 400, 300, hiddenOwner.hwnd, nullptr, inst, nullptr)};
    ASSERT_NE(ownedPopup.hwnd, nullptr);
    EXPECT_FALSE(IsGenieMinimizableWindow(ownedPopup.hwnd));

    // Tool window must be rejected even when visible and captioned.
    ScopedHwnd toolWin{CreateWindowExW(WS_EX_TOOLWINDOW, L"STATIC", L"ToolWin", WS_POPUP | WS_CAPTION | WS_VISIBLE, -30000, -30000, 400, 300, nullptr, nullptr,
                                       inst, nullptr)};
    ASSERT_NE(toolWin.hwnd, nullptr);
    EXPECT_FALSE(IsGenieMinimizableWindow(toolWin.hwnd));

    // Tooltip class must be rejected.
    ScopedHwnd tooltip{
        CreateWindowExW(WS_EX_TOPMOST, L"tooltips_class32", L"Tip", WS_POPUP | WS_VISIBLE, -30000, -30000, 200, 40, nullptr, nullptr, inst, nullptr)};
    if (tooltip.hwnd)
        EXPECT_FALSE(IsGenieMinimizableWindow(tooltip.hwnd));

    // Cloaked window must be rejected.
    ScopedHwnd cloaked{CreateWindowExW(0, L"STATIC", L"Cloaked", WS_OVERLAPPEDWINDOW | WS_VISIBLE, -30000, -30000, 400, 300, nullptr, nullptr, inst, nullptr)};
    ASSERT_NE(cloaked.hwnd, nullptr);
    const BOOL cloakOn = TRUE;
    if (SUCCEEDED(DwmSetWindowAttribute(cloaked.hwnd, DWMWA_CLOAK, &cloakOn, sizeof(cloakOn))))
        EXPECT_FALSE(IsGenieMinimizableWindow(cloaked.hwnd));
}

} // namespace
