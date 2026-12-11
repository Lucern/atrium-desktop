// Detects active system menu loops without mistaking ordinary mouse capture for a menu.
#pragma once

#include <windows.h>

namespace atrium {

inline bool IsTrackingSystemMenu(const GUITHREADINFO& gui)
{
    return gui.hwndMenuOwner || (gui.flags & (GUI_INMENUMODE | GUI_POPUPMENUMODE | GUI_SYSTEMMENUMODE)) != 0;
}

// Thread 0 queries the foreground input queue without attaching to it.
inline bool ThreadIsTrackingSystemMenu(DWORD thread)
{
    GUITHREADINFO gui{sizeof(gui)};
    return GetGUIThreadInfo(thread, &gui) && IsTrackingSystemMenu(gui);
}

} // namespace atrium
