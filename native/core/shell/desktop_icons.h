// Desktop icons kept clear of the bar (desktopIconsAvoid). The desktop's own view (IFolderView, the
// documented way in, as shell_launch reaches it) is read on a thread of its own: an icon in a cell that
// the bar may cover moves, with those after it in the desktop's order, to the next free cells of its
// grid. Only when one is there; icons before it, and the user's own layout further on, stay. With
// "Auto arrange icons" on the desktop places them itself and nothing is moved.
#pragma once

#include "bar_edge.h"

#include <windows.h>

#include <cstddef>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

namespace atrium {

// What the bar may cover on `monitor` (screen px): from `edge`, its margin, its height and one more
// margin of air; along the edge, the whole of it while the bar's width follows its content (it can
// grow to the display's), else its fixed width, centred. Its largest extent, so that icons do not
// move each time an app opens.
RECT BarFootprint(BarEdge edge, const RECT& monitor, float scale, double height, double margin, bool autoWidth, double width);

// The desktop's icon grid on one display (screen px): the top left cell's corner and the spacing;
// its cells are those wholly inside `area`.
struct IconGrid {
    POINT origin{};
    SIZE spacing{};
    RECT area{};
};

// The grid of the icons at `icons` within `area`: their corner nearest its top left, stepped back by
// whole cells to it. False without one icon there or a spacing.
bool InferIconGrid(const std::vector<POINT>& icons, SIZE spacing, const RECT& area, IconGrid& grid);

// Where icons (their places, screen px) move so that none lies in a cell touching `blocked`: in the
// desktop's order (column by column, each top to bottom), from the first one in such a cell, each
// takes the first free cell at or after its own and after the one taken before it. Icons off the
// grid or before that one stay. Pairs of an index into `icons` and its new place; empty when nothing
// needs to move, or when the cells left cannot hold them all (the desktop is full).
std::vector<std::pair<size_t, POINT>> AvoidingPlaces(const std::vector<POINT>& icons, const IconGrid& grid, const RECT& blocked);

class DesktopIconAvoider {
public:
    DesktopIconAvoider();
    ~DesktopIconAvoider();
    DesktopIconAvoider(const DesktopIconAvoider&) = delete;
    DesktopIconAvoider& operator=(const DesktopIconAvoider&) = delete;

    // The strips to keep clear (BarFootprint, one a display); none: off. The desktop is looked at
    // now, again when a file comes to it, and every few seconds (an icon dragged under the bar).
    void Set(std::vector<RECT> blocked);

private:
    void Run();
    void Pass(const std::vector<RECT>& blocked);

    std::mutex mu_;
    std::vector<RECT> blocked_;
    bool stop_ = false;
    HANDLE wake_ = nullptr; // auto-reset: Set, or the end
    bool arrangeLogged_ = false;
    int movedLogged_ = 0;
    std::thread thread_;
};

} // namespace atrium
