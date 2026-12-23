#include "shell/music_pulse.h"

#include <windows.h>
#include <audioclient.h>
#include <ks.h>
#include <ksmedia.h>
#include <mmdeviceapi.h>

#include <winrt/base.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <numbers>
#include <string>

namespace atrium {

namespace {

constexpr float kStepMs = 10;                         // one reading of the sound
constexpr float kLowHz = 150, kHighHz = 2500;         // the bands' borders
constexpr float kFallMs = 480, kBeatMs = 340;         // how slowly a level and a beat go
constexpr float kLoudestHalfMs = 6000, kFaint = 0.002f; // the recent loudest: its half-life and least
constexpr DWORD kDeviceMs = 1000;                     // how often the default output is asked for

bool FloatMix(const WAVEFORMATEX& format)
{
    if (!format.nChannels || format.wBitsPerSample != 32 || format.nBlockAlign != format.nChannels * sizeof(float))
        return false;
    return format.wFormatTag == WAVE_FORMAT_IEEE_FLOAT ||
           (format.wFormatTag == WAVE_FORMAT_EXTENSIBLE && format.cbSize >= sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX) &&
            reinterpret_cast<const WAVEFORMATEXTENSIBLE&>(format).SubFormat == KSDATAFORMAT_SUBTYPE_IEEE_FLOAT);
}

std::wstring IdOf(IMMDevice* device)
{
    wchar_t* raw = nullptr;
    if (!device || FAILED(device->GetId(&raw)))
        return {};
    std::wstring id(raw);
    CoTaskMemFree(raw);
    return id;
}

// The sound, sample by sample, into the levels.
class Bands {
public:
    explicit Bands(float rate) : low_(Coefficient(kLowHz, rate)), high_(Coefficient(kHighHz, rate)), step_(size_t(rate * kStepMs / 1000)) {}

    void Packet(const BYTE* data, UINT32 frames, size_t channels, DWORD flags)
    {
        if (flags & AUDCLNT_BUFFERFLAGS_SILENT) {
            Silence(frames);
            return;
        }
        const float* samples = reinterpret_cast<const float*>(data);
        for (UINT32 i = 0; i < frames; ++i, samples += channels) {
            float x = 0;
            for (size_t k = 0; k < channels; ++k)
                x += samples[k];
            Add(x / float(channels));
        }
    }
    void Idle() { Silence(step_); }
    MusicPulse::Levels Now() const { return {level_[0], level_[1], level_[2], beat_}; }

private:
    void Add(float x)
    {
        first_ += (x - first_) * low_;
        second_ += (first_ - second_) * low_;
        below_ += (x - below_) * high_;
        const std::array<float, 3> bands{second_, below_ - second_, x - below_};
        for (size_t i = 0; i < bands.size(); ++i)
            sum_[i] += bands[i] * bands[i];
        if (++count_ == step_)
            Step();
    }
    void Silence(size_t frames)
    {
        for (size_t i = 0; i < frames; ++i)
            Add(0);
    }

    static float Coefficient(float hz, float rate) { return 1 - std::exp(-2 * std::numbers::pi_v<float> * hz / rate); }
    void Step()
    {
        std::array<float, 3> now{};
        for (size_t i = 0; i < now.size(); ++i) {
            const float loud = std::sqrt(sum_[i] / float(count_));
            loudest_[i] = std::max({loud, loudest_[i] * std::exp2(-kStepMs / kLoudestHalfMs), kFaint});
            now[i] = loud / loudest_[i];
            level_[i] = now[i] > level_[i] ? level_[i] + (now[i] - level_[i]) * 0.25f : std::max(now[i], level_[i] * std::exp(-kStepMs / kFallMs));
        }
        const float hit = std::clamp((now[0] - usual_) * 1.6f, 0.f, 1.f);
        beat_ = hit > beat_ ? beat_ + (hit - beat_) * 0.3f : std::max(hit, beat_ * std::exp(-kStepMs / kBeatMs));
        usual_ += (now[0] - usual_) * 0.03f;
        sum_ = {};
        count_ = 0;
    }

    float low_, high_;
    size_t step_, count_ = 0;
    float first_ = 0, second_ = 0, below_ = 0, usual_ = 0, beat_ = 0;
    std::array<float, 3> sum_{}, loudest_{kFaint, kFaint, kFaint}, level_{};
};

} // namespace

void MusicPulse::Listen(bool on)
{
    if (on == thread_.joinable())
        return;
    if (on) {
        thread_ = std::jthread([this](const std::stop_token& stop) { Run(stop); });
    } else {
        thread_ = {};
        levels_ = Levels{};
    }
}

void MusicPulse::Run(const std::stop_token& stop)
{
    winrt::init_apartment();
    const winrt::handle quit{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
    const std::stop_callback wake(stop, [&] { SetEvent(quit.get()); });
    {
        const auto devices = winrt::create_instance<IMMDeviceEnumerator>(__uuidof(MMDeviceEnumerator));
        while (!stop.stop_requested()) {
            winrt::com_ptr<IMMDevice> device;
            winrt::com_ptr<IAudioClient> client;
            winrt::com_ptr<IAudioCaptureClient> capture;
            WAVEFORMATEX* format = nullptr;
            const bool open = SUCCEEDED(devices->GetDefaultAudioEndpoint(eRender, eMultimedia, device.put())) &&
                              SUCCEEDED(device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, client.put_void())) &&
                              SUCCEEDED(client->GetMixFormat(&format)) && FloatMix(*format) &&
                              SUCCEEDED(client->Initialize(AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_LOOPBACK, 2000000, 0, format, nullptr)) &&
                              SUCCEEDED(client->GetService(IID_PPV_ARGS(capture.put()))) && SUCCEEDED(client->Start());
            const size_t channels = format ? format->nChannels : 0;
            Bands bands(format ? float(format->nSamplesPerSec) : 48000.f);
            CoTaskMemFree(format);
            if (!open) {
                WaitForSingleObject(quit.get(), kDeviceMs);
                continue;
            }
            const std::wstring id = IdOf(device.get());
            HRESULT hr = S_OK;
            int idle = 0;
            for (ULONGLONG asked = GetTickCount64(); SUCCEEDED(hr) && !stop.stop_requested(); WaitForSingleObject(quit.get(), DWORD(kStepMs))) {
                BYTE* data = nullptr;
                UINT32 frames = 0;
                DWORD flags = 0;
                ++idle;
                while ((hr = capture->GetBuffer(&data, &frames, &flags, nullptr, nullptr)) == S_OK) {
                    bands.Packet(data, frames, channels, flags);
                    capture->ReleaseBuffer(frames);
                    idle = 0;
                }
                if (idle > 3) // nothing plays: no packets come at all
                    bands.Idle();
                levels_.store(bands.Now(), std::memory_order_relaxed);
                if (GetTickCount64() - asked > kDeviceMs) {
                    asked = GetTickCount64();
                    winrt::com_ptr<IMMDevice> current;
                    devices->GetDefaultAudioEndpoint(eRender, eMultimedia, current.put());
                    if (IdOf(current.get()) != id)
                        break;
                }
            }
            client->Stop();
            levels_.store(Levels{}, std::memory_order_relaxed);
        }
    }
    winrt::uninit_apartment();
}

} // namespace atrium
