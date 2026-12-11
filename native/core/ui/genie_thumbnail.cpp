#include "ui/genie_thumbnail.h"

#include "log.h"
#include "render/genie_mesh.h"

namespace atrium {

namespace {

constexpr int kMaxStrips = 48;

HWND CreateOverlay()
{
    const HINSTANCE instance = GetModuleHandleW(nullptr);
    WNDCLASSW cls{};
    cls.hInstance = instance;
    cls.lpfnWndProc = DefWindowProcW;
    cls.lpszClassName = L"AtriumGenieThumbnail";
    if (!RegisterClassW(&cls) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS)
        return nullptr;
    const DWORD ex = WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_NOREDIRECTIONBITMAP;
    return CreateWindowExW(ex, cls.lpszClassName, L"", WS_POPUP, 0, 0, 1, 1, nullptr, nullptr, instance, nullptr);
}

} // namespace

GenieThumbnail::~GenieThumbnail()
{
    for (HTHUMBNAIL h : strips_)
        DwmUnregisterThumbnail(h);
    if (overlay_)
        DestroyWindow(overlay_);
}

bool GenieThumbnail::SourceIsLive() const
{
    DWORD pid = 0;
    return GetWindowThreadProcessId(source_, &pid) == thread_ && pid == pid_;
}

RECT GenieThumbnail::RestoreFrame(HWND source)
{
    WINDOWPLACEMENT wp{sizeof(wp)};
    MONITORINFO mi{sizeof(mi)};
    if (!GetWindowPlacement(source, &wp) || !GetMonitorInfoW(MonitorFromWindow(source, MONITOR_DEFAULTTONEAREST), &mi))
        return {};
    if (wp.flags & WPF_RESTORETOMAXIMIZED)
        return mi.rcWork;
    RECT r = wp.rcNormalPosition;
    if (!(GetWindowLongPtrW(source, GWL_EXSTYLE) & WS_EX_TOOLWINDOW))
        OffsetRect(&r, mi.rcWork.left - mi.rcMonitor.left, mi.rcWork.top - mi.rcMonitor.top);
    return r;
}

std::unique_ptr<GenieThumbnail> GenieThumbnail::Create(HWND source, HWND anchor, const RECT& frame, const RECT& icon, bool restoring)
{
    if (IsRectEmpty(&frame) || IsRectEmpty(&icon) || !MonitorFromRect(&frame, MONITOR_DEFAULTTONULL))
        return {};
    DWORD affinity = WDA_NONE;
    if (GetWindowDisplayAffinity(source, &affinity) && affinity != WDA_NONE)
        return {};
    auto pic = std::make_unique<GenieThumbnail>(CreateTag{});
    pic->source_ = source;
    pic->thread_ = GetWindowThreadProcessId(source, &pic->pid_);
    if (!pic->thread_)
        return {};
    pic->overlay_ = CreateOverlay();
    if (!pic->overlay_ || !SetLayeredWindowAttributes(pic->overlay_, 0, 255, LWA_ALPHA)) {
        Log(L"genie: thumbnail overlay unavailable (%lu)", GetLastError());
        return {};
    }
    pic->frame_ = frame;
    pic->icon_ = icon;
    UnionRect(&pic->bounds_, &frame, &icon);
    const RECT& b = pic->bounds_;
    const HWND z = anchor && IsWindowVisible(anchor) ? anchor : HWND_TOPMOST;
    if (!SetWindowPos(pic->overlay_, z, b.left, b.top, b.right - b.left, b.bottom - b.top, SWP_NOACTIVATE | SWP_NOOWNERZORDER))
        return {};
    const auto direction = InferGenieDirection(frame, icon);
    int rows = kMaxStrips;
    for (int i = 0; i < rows; ++i) {
        HTHUMBNAIL h{};
        HRESULT hr = DwmRegisterThumbnail(pic->overlay_, source, &h);
        if (FAILED(hr)) {
            Log(L"genie: DWM thumbnail unavailable for %p (0x%08lX)", source, hr);
            return {};
        }
        pic->strips_.push_back(h);
        if (i == 0) {
            hr = DwmQueryThumbnailSourceSize(h, &pic->size_);
            if (FAILED(hr) || pic->size_.cx < 2 || pic->size_.cy < 2)
                return {};
            rows = std::min<int>(rows, direction == GenieDirection::Down || direction == GenieDirection::Up ? pic->size_.cy : pic->size_.cx);
        }
    }
    if (FAILED(pic->Draw(restoring ? 1.f : 0.f, 1.f)))
        return {};
    if (!SetWindowPos(pic->overlay_, nullptr, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_SHOWWINDOW))
        return {};
    return pic;
}

HRESULT GenieThumbnail::Draw(float t, float alpha)
{
    GenieMeshInput mesh;
    mesh.fromRect = frame_;
    mesh.toRect = icon_;
    const int n = static_cast<int>(strips_.size());
    const auto s = detail::ComputeGenieRows(mesh, t, n);
    const BYTE opacity = static_cast<BYTE>(std::lround(255.f * alpha * (1.f - GenieSmoothStep(.86f, 1.f, t))));
    for (int i = 0; i < n; ++i) {
        DWM_THUMBNAIL_PROPERTIES p{};
        p.dwFlags = DWM_TNP_VISIBLE;
        if (s.valid && opacity) {
            const LONG len = s.vertical ? size_.cy : size_.cx;
            const int j = s.sign > 0 ? i : n - 1 - i;
            const LONG u = MulDiv(j, len, n), v = MulDiv(j + 1, len, n);
            const auto idx = static_cast<size_t>(i);
            const LONG a = std::lround(s.sign * s.a[idx]), b = std::lround(s.sign * std::min(s.a[idx + 1], s.aEnd));
            const LONG lo = std::lround((s.lo[idx] + s.lo[idx + 1]) * .5f), hi = std::lround((s.hi[idx] + s.hi[idx + 1]) * .5f);
            if (s.a[idx] < s.aEnd && a != b && hi > lo) {
                p.rcSource = s.vertical ? RECT{0, u, size_.cx, v} : RECT{u, 0, v, size_.cy};
                p.rcDestination = s.vertical ? RECT{lo, std::min(a, b), hi, std::max(a, b)} : RECT{std::min(a, b), lo, std::max(a, b), hi};
                OffsetRect(&p.rcDestination, -bounds_.left, -bounds_.top);
                p.dwFlags |= DWM_TNP_RECTSOURCE | DWM_TNP_RECTDESTINATION | DWM_TNP_OPACITY;
                p.opacity = opacity;
                p.fVisible = TRUE;
            }
        }
        const HRESULT hr = DwmUpdateThumbnailProperties(strips_[static_cast<size_t>(i)], &p);
        if (FAILED(hr))
            return hr;
    }
    return S_OK;
}

} // namespace atrium
