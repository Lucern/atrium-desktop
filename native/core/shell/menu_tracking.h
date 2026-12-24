// Detects an active shell menu without mistaking ordinary mouse capture for a file drag.
// Win32 menus run a menu loop; Windows 11's WinUI context menus (Explorer's parent menu,
// "App extensions" and other submenus) instead capture the mouse in an owned popup window.
#pragma once

#include <windows.h>

#include <cwchar>
#include <string_view>

namespace atrium {

inline bool IsShellMenuWindowClass(std::wstring_view cls)
{
    return cls == L"#32768" || cls == L"Xaml_WindowedPopupClass" || cls == L"Microsoft.UI.Content.PopupWindowSiteBridge" ||
           cls == L"XamlExplorerHostIslandWindow";
}

inline bool IsShellMenuWindow(HWND window)
{
    if (!window)
        return false;
    wchar_t cls[64]{};
    if (!GetClassNameW(window, cls, 64))
        return false;
    return IsShellMenuWindowClass(std::wstring_view(cls));
}

inline bool IsTrackingSystemMenu(const GUITHREADINFO& gui, HWND foreground)
{
    if (gui.hwndMenuOwner || (gui.flags & (GUI_INMENUMODE | GUI_POPUPMENUMODE | GUI_SYSTEMMENUMODE)) != 0)
        return true;
    return IsShellMenuWindow(gui.hwndCapture) || IsShellMenuWindow(foreground);
}

} // namespace atrium
