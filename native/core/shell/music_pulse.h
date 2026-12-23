// How the music sounds right now, for light that moves with it: what the default output plays (WASAPI
// loopback) in three bands, each against its own recent loudest, and the beat. Nothing is kept or stored.
#pragma once

#include <atomic>
#include <stop_token>
#include <thread>

namespace atrium {

class MusicPulse {
public:
    struct Levels {
        float low = 0, mid = 0, high = 0; // 0..1, quick to rise and slow to fall
        float beat = 0;                   // 1 on a strong beat, gone in a fraction of a second
    };
    void Listen(bool on);
    Levels Now() const { return levels_.load(std::memory_order_relaxed); }

private:
    void Run(const std::stop_token& stop);

    std::atomic<Levels> levels_;
    std::jthread thread_;
};

} // namespace atrium
