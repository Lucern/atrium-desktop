#include "shell/radios.h"

#include "log.h"
#include "shell/monitor_brightness.h"
#include "shell/wifi.h"

#include <winrt/Windows.Devices.Bluetooth.h>
#include <winrt/Windows.Devices.Enumeration.h>
#include <winrt/Windows.Devices.Radios.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Foundation.h>

#include <algorithm>

namespace atrium {

using namespace winrt;
using namespace winrt::Windows::Devices;

namespace {

template<typename DeviceT> void CollectBluetoothDevices(bool lowEnergy, std::vector<BluetoothDevice>& raw)
{
    for (const auto& d : Enumeration::DeviceInformation::FindAllAsync(DeviceT::GetDeviceSelectorFromPairingState(true)).get()) {
        BluetoothDevice b;
        b.name = std::wstring(d.Name());
        b.lowEnergy = lowEnergy;
        try {
            if (auto dev = DeviceT::FromIdAsync(d.Id()).get())
                b.connected = dev.ConnectionStatus() == Bluetooth::BluetoothConnectionStatus::Connected;
        } catch (const winrt::hresult_error& error) {
            Log(L"radios: reading %s Bluetooth device state failed (0x%08X)", lowEnergy ? L"LE" : L"classic", unsigned(error.code()));
        }
        raw.push_back(std::move(b));
    }
}

} // namespace

RadioState QueryRadios()
{
    RadioState s;
    try {
        for (const Radios::Radio& r : Radios::Radio::GetRadiosAsync().get()) {
            const bool on = r.State() == Radios::RadioState::On;
            if (r.Kind() == Radios::RadioKind::WiFi) {
                s.wifiPresent = true;
                s.wifiOn = s.wifiOn || on;
            } else if (r.Kind() == Radios::RadioKind::Bluetooth) {
                s.btPresent = true;
                s.btOn = s.btOn || on;
            }
        }
    } catch (const winrt::hresult_error& error) {
        Log(L"radios: reading the radios failed (0x%08X)", unsigned(error.code()));
    }
    if (!s.wifiPresent)
        QueryWifiRadioState(s.wifiPresent, s.wifiOn);
    return s;
}

bool SetRadio(bool bluetooth, bool on)
{
    bool allowed = false;
    bool ok = false;
    try {
        allowed = Radios::Radio::RequestAccessAsync().get() == Radios::RadioAccessStatus::Allowed;
        if (allowed) {
            for (const Radios::Radio& r : Radios::Radio::GetRadiosAsync().get())
                if (r.Kind() == (bluetooth ? Radios::RadioKind::Bluetooth : Radios::RadioKind::WiFi))
                    ok = r.SetStateAsync(on ? Radios::RadioState::On : Radios::RadioState::Off).get() == Radios::RadioAccessStatus::Allowed || ok;
        }
    } catch (const winrt::hresult_error& error) {
        Log(L"radios: switching the radio failed (0x%08X)", unsigned(error.code()));
        if (!bluetooth && SetWifiRadioState(on)) {
            Log(L"radios: Wi-Fi %s via WLAN fallback", on ? L"on" : L"off");
            return true;
        }
        return false;
    }
    if (!bluetooth && (!allowed || !ok)) {
        if (SetWifiRadioState(on)) {
            Log(L"radios: Wi-Fi %s via WLAN fallback", on ? L"on" : L"off");
            return true;
        }
    }
    if (!allowed) {
        Log(L"radios: access to the radios was refused");
        return false;
    }
    Log(L"radios: %s %s %s", bluetooth ? L"Bluetooth" : L"Wi-Fi", on ? L"on" : L"off", ok ? L"done" : L"refused");
    return ok;
}

std::vector<BluetoothDevice> ListBluetooth()
{
    std::vector<BluetoothDevice> raw;
    try {
        // Classic devices (headsets, keyboards, phones), then Bluetooth LE.
        CollectBluetoothDevices<Bluetooth::BluetoothDevice>(false, raw);
        CollectBluetoothDevices<Bluetooth::BluetoothLEDevice>(true, raw);
    } catch (const winrt::hresult_error& error) {
        Log(L"radios: listing Bluetooth devices failed (0x%08X)", unsigned(error.code()));
    }
    std::vector<BluetoothDevice> out;
    for (const BluetoothDevice& b : raw) {
        if (b.name.empty())
            continue;
        auto it = std::ranges::find_if(out, [&](const BluetoothDevice& existing) { return existing.name == b.name; });
        if (it != out.end())
            it->connected |= b.connected;
        else
            out.push_back(b);
    }
    std::ranges::stable_sort(out, [](const BluetoothDevice& a, const BluetoothDevice& b) { return a.connected > b.connected; });
    return out;
}

int GetBrightness() { return AggregateBrightness(QueryDisplayBrightnesses()); }

bool SetBrightness(int percent) { return SetAllDisplaysBrightness(QueryDisplayBrightnesses(), percent); }

} // namespace atrium
