// The control centre's main page measures (DIP), shared by its parts (control_center.cpp,
// control_modules.cpp) and mirrored by the settings app's StatusScene.
#pragma once

namespace atrium::control {

constexpr float kW = 340, kGap = 10, kTopH = 150, kPad = 14;
constexpr float kModuleH = 70; // a module's tile (Stage Manager, the system's switches): as tall as the battery's and the sliders
constexpr float kRowH = 44;

} // namespace atrium::control
