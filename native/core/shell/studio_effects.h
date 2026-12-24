// Windows Studio Effects defaults (Windows 11 22H2). Reading does not turn the camera on.
// Windows reserves saving defaults for Settings and the camera's registered companion app.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>

namespace atrium {

enum class StudioEffect { Framing, EyeContact, Background };
inline constexpr size_t kStudioEffects = 3;

enum class StudioMode { Unsupported, Off, On, Standard, Teleprompter, StandardBlur, PortraitBlur };
StudioMode DecodeStudioMode(StudioEffect effect, uint64_t capability, uint64_t flags);

struct StudioState {
    std::wstring camera; // its symbolic link; empty: no camera has effects
    std::array<StudioMode, kStudioEffects> modes{};

    std::optional<bool> Enabled() const; // no value if none of the effects are available
    std::wstring SettingsUri() const;
};

// May block (worker thread, COM initialised).
StudioState ReadStudioEffects();

} // namespace atrium
