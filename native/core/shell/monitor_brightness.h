// Internal and external display brightness via WMI (laptops) and DDC/CI (external monitors).
// Every Query/Set call blocks on hardware/WMI: call them on a worker thread (MTA), never on the UI thread.
#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace atrium {

enum class BrightnessTransport { Wmi, DdcCi };

struct DisplayBrightness {
    std::wstring id;         // WMI InstanceName or stable DDC/CI key
    std::wstring name;       // friendly display name
    std::wstring deviceName; // GDI device name (e.g. \\.\DISPLAY1)
    bool primary = false;
    bool internal = false;
    BrightnessTransport transport = BrightnessTransport::DdcCi;
    int brightness = -1; // 0..100, or -1: not adjustable (no DDC/CI, or it is off in the monitor's menu)
    uint32_t rawMin = 0;
    uint32_t rawMax = 100;
    uint32_t physicalIndex = 0;

    bool operator==(const DisplayBrightness&) const = default;
};

// Pure conversion and matching helpers (tested in native/tests/monitor_brightness.cpp).
int NormalizeBrightness(uint32_t current, uint32_t minVal, uint32_t maxVal);
uint32_t DenormalizeBrightness(int percent, uint32_t minVal, uint32_t maxVal);
bool WmiInstanceMatchesDevicePath(std::wstring_view wmiInstance, std::wstring_view devicePath);
bool IsGenericMonitorName(std::wstring_view name);
int AggregateBrightness(const std::vector<DisplayBrightness>& displays);
// Displays of one name (two of the same monitor) told apart: "DELL U2720Q 1", "DELL U2720Q 2".
void NumberSameNames(std::vector<DisplayBrightness>& displays);

// Queries every active display (WMI built-in + DDC/CI external; those neither can set at -1), sorted consistently.
std::vector<DisplayBrightness> QueryDisplayBrightnesses();
bool SetDisplayBrightness(const DisplayBrightness& display, int percent);
bool SetAllDisplaysBrightness(const std::vector<DisplayBrightness>& displays, int percent);

} // namespace atrium
