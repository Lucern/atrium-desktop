#include "shell/studio_effects.h"

#include <windows.h>

#include <mfapi.h>
#include <mfidl.h>

#include <ks.h>
#include <ksmedia.h>
#include <winrt/Windows.Foundation.h>

#include <utility>
#include <vector>

namespace atrium {

namespace {

using winrt::com_ptr;

struct Control {
    ULONG id;
    ULONG value; // the size of what follows the header
    uint64_t on;
};
// By StudioEffect.
constexpr Control kControls[kStudioEffects] = {
    {KSPROPERTY_CAMERACONTROL_EXTENDED_DIGITALWINDOW, sizeof(KSCAMERA_EXTENDEDPROP_DIGITALWINDOW_SETTING), KSCAMERA_EXTENDEDPROP_DIGITALWINDOW_AUTOFACEFRAMING},
    {KSPROPERTY_CAMERACONTROL_EXTENDED_EYEGAZECORRECTION, sizeof(KSCAMERA_EXTENDEDPROP_VALUE), KSCAMERA_EXTENDEDPROP_EYEGAZECORRECTION_ON},
    {KSPROPERTY_CAMERACONTROL_EXTENDED_BACKGROUNDSEGMENTATION, sizeof(KSCAMERA_EXTENDEDPROP_VALUE), KSCAMERA_EXTENDEDPROP_BACKGROUNDSEGMENTATION_BLUR},
};

// Windows' store of the cameras' defaults; none before Windows 11 22H2 or without Media Foundation.
com_ptr<IMFCameraConfigurationManager> Manager()
{
    static const bool kStarted = LoadLibraryExW(L"mfplat.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32) &&
                                 LoadLibraryExW(L"mf.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32) && SUCCEEDED(MFStartup(MF_VERSION, MFSTARTUP_LITE));
    com_ptr<IMFCameraConfigurationManager> manager;
    if (kStarted)
        CoCreateInstance(CLSID_CameraConfigurationManager, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(manager.put()));
    return manager;
}

com_ptr<IMFAttributes> CameraAttributes()
{
    com_ptr<IMFAttributes> attributes;
    if (FAILED(MFCreateAttributes(attributes.put(), 2)) ||
        FAILED(attributes->SetGUID(MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE, MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_GUID)))
        return {};
    return attributes;
}

com_ptr<IMFCameraControlDefaultsCollection> Load(IMFCameraConfigurationManager& manager, const std::wstring& camera)
{
    const auto attributes = CameraAttributes();
    if (!attributes || FAILED(attributes->SetString(MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_SYMBOLIC_LINK, camera.c_str())))
        return {};
    com_ptr<IMFCameraControlDefaultsCollection> defaults;
    manager.LoadDefaults(attributes.get(), defaults.put());
    return defaults;
}

// GetOrAdd queries the capabilities even when the user has never set a default. The collection stays local.
StudioMode ReadControl(IMFCameraControlDefaultsCollection& defaults, StudioEffect effect)
{
    const Control& control = kControls[size_t(effect)];
    com_ptr<IMFCameraControlDefaults> entry;
    if (FAILED(defaults.GetOrAddExtendedControl(MF_CAMERA_CONTROL_CONFIGURATION_TYPE_POSTSTART, control.id, KSCAMERA_EXTENDEDPROP_FILTERSCOPE,
                                                sizeof(KSCAMERA_EXTENDEDPROP_HEADER) + control.value, entry.put())))
        return StudioMode::Unsupported;
    void* request = nullptr;
    void* data = nullptr;
    ULONG requestSize = 0, dataSize = 0;
    if (FAILED(entry->LockControlData(&request, &requestSize, &data, &dataSize)))
        return StudioMode::Unsupported;
    const auto* header = static_cast<const KSCAMERA_EXTENDEDPROP_HEADER*>(data);
    const auto mode = header && dataSize >= sizeof(*header) ? DecodeStudioMode(effect, header->Capability, header->Flags) : StudioMode::Unsupported;
    return SUCCEEDED(entry->UnlockControlData()) ? mode : StudioMode::Unsupported;
}

std::vector<std::wstring> Cameras()
{
    std::vector<std::wstring> links;
    IMFActivate** devices = nullptr;
    UINT32 count = 0;
    const auto attributes = CameraAttributes();
    if (!attributes || FAILED(MFEnumDeviceSources(attributes.get(), &devices, &count)))
        return links;
    for (UINT32 i = 0; i < count; ++i) {
        com_ptr<IMFActivate> device;
        device.attach(devices[i]);
        wchar_t* link = nullptr;
        UINT32 length = 0;
        if (SUCCEEDED(device->GetAllocatedString(MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_SYMBOLIC_LINK, &link, &length)))
            links.emplace_back(link, length);
        CoTaskMemFree(link);
    }
    CoTaskMemFree(static_cast<void*>(devices));
    return links;
}

} // namespace

StudioMode DecodeStudioMode(StudioEffect effect, uint64_t capability, uint64_t flags)
{
    const uint64_t on = kControls[size_t(effect)].on;
    if (!(capability & on))
        return StudioMode::Unsupported;
    // STARE and SHALLOWFOCUS modify an enabled effect. Background mask metadata alone is not blur.
    flags &= capability;
    if (!(flags & on))
        return StudioMode::Off;
    if (effect == StudioEffect::EyeContact)
        return flags & KSCAMERA_EXTENDEDPROP_EYEGAZECORRECTION_STARE ? StudioMode::Teleprompter : StudioMode::Standard;
    if (effect == StudioEffect::Background)
        return flags & KSCAMERA_EXTENDEDPROP_BACKGROUNDSEGMENTATION_SHALLOWFOCUS ? StudioMode::PortraitBlur : StudioMode::StandardBlur;
    return StudioMode::On;
}

std::optional<bool> StudioState::Enabled() const
{
    std::optional<bool> enabled;
    for (StudioMode mode : modes) {
        if (mode == StudioMode::Unsupported)
            continue;
        if (mode != StudioMode::Off)
            return true;
        enabled = false;
    }
    return enabled;
}

std::wstring StudioState::SettingsUri() const
{
    if (camera.empty())
        return L"ms-settings:camera";
    return L"ms-settings:camera?cameraId=" + std::wstring(winrt::Windows::Foundation::Uri::EscapeComponent(camera));
}

StudioState ReadStudioEffects()
{
    const auto manager = Manager();
    if (!manager)
        return {};
    StudioState found;
    for (const std::wstring& camera : Cameras()) {
        const auto defaults = Load(*manager, camera);
        if (!defaults)
            continue;
        StudioState state{.camera = camera};
        for (size_t i = 0; i < kStudioEffects; ++i)
            state.modes[i] = ReadControl(*defaults, StudioEffect(i));
        if (state.Enabled().has_value()) {
            found = std::move(state);
            break;
        }
    }
    manager->Shutdown();
    return found;
}

} // namespace atrium
