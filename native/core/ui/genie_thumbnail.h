// A Genie picture drawn by the desktop compositor itself, without reading the source window's pixels.
#pragma once

#include <windows.h>
#include <dwmapi.h>

#include <memory>
#include <vector>

namespace atrium {

class GenieThumbnail {
    struct CreateTag {};

public:
    explicit GenieThumbnail(CreateTag) {}
    static RECT RestoreFrame(HWND source);
    static std::unique_ptr<GenieThumbnail> Create(HWND source, HWND anchor, const RECT& frame, const RECT& icon, bool restoring);
    ~GenieThumbnail();
    GenieThumbnail(const GenieThumbnail&) = delete;
    GenieThumbnail& operator=(const GenieThumbnail&) = delete;
    HRESULT Draw(float t, float alpha);
    bool SourceIsLive() const;

private:
    HWND source_ = nullptr, overlay_ = nullptr;
    DWORD pid_ = 0, thread_ = 0;
    RECT frame_{}, icon_{}, bounds_{};
    SIZE size_{};
    std::vector<HTHUMBNAIL> strips_;
};

} // namespace atrium
