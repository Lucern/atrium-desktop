// The shared Dock follows a continuous dwell on the same display and edge.
#pragma once

#include "shell/displays.h"

#include <algorithm>
#include <utility>
#include <vector>

namespace atrium {

// AppBars can repeatedly resize the work area without moving a physical edge.
inline bool SameDisplayLayout(const std::vector<DisplayInfo>& before, const std::vector<DisplayInfo>& after)
{
    return std::ranges::equal(before, after, [](const DisplayInfo& a, const DisplayInfo& b) {
        return a.monitor == b.monitor && a.id == b.id && EqualRect(&a.bounds, &b.bounds) && a.primary == b.primary;
    });
}

struct BarFollow {
    bool watching = false;
    ULONGLONG graceUntil = 0;

    // Return true only when the OS timer must be started or stopped.
    bool Configure(bool needed, bool displayChanged)
    {
        if (displayChanged || (watching && !needed)) {
            Cancel();
            graceUntil = 0;
        }
        return std::exchange(watching, needed) != needed;
    }

    void Cancel() { monitor_ = nullptr; }

    bool AtEdge(const DisplayInfo& display, BarEdge edge, POINT point, bool remote, float scale)
    {
        const LONG margin = FollowEdgeMargin(Armed(display.monitor, edge), remote, scale);
        if (AtDisplayEdge(edge, point, display.bounds, margin))
            return true;
        Cancel();
        return false;
    }

    bool Dwell(HMONITOR monitor, BarEdge edge, ULONGLONG now, double delay)
    {
        if (!Armed(monitor, edge)) {
            monitor_ = monitor;
            edge_ = edge;
            since_ = now;
            return false;
        }
        if (double(now - since_) < delay)
            return false;
        Cancel();
        return true;
    }

private:
    bool Armed(HMONITOR monitor, BarEdge edge) const { return monitor_ == monitor && edge_ == edge; }

    HMONITOR monitor_ = nullptr;
    BarEdge edge_ = BarEdge::Bottom;
    ULONGLONG since_ = 0;
};

} // namespace atrium
