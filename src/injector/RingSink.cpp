#include "RingSink.h"

#include <cstring>

namespace micinject {

bool RingSink::Open(std::wstring* err, const std::wstring& sourceName,
                    const std::wstring& pathOverride) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!mapping_.OpenForProducer(err, sourceName, resetOnOpen_, pathOverride)) return false;
    RingHeader* h = mapping_.header();
    // Continue the monotonic write position so a restarted injector does not make
    // consumers see the position jump backwards.
    writePos_ = static_cast<uint64_t>(LoadI64(&h->writePos));
    framesWritten_ = 0;
    lastBeatMs_ = static_cast<uint64_t>(LoadI64(&h->heartbeatMs));
    InterlockedOr(&h->producerFlags, kProducerFlagActive);
    BeatLocked();
    return true;
}

void RingSink::Close() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (mapping_.valid()) {
        RingHeader* h = mapping_.header();
        InterlockedAnd(&h->producerFlags, ~kProducerFlagActive);
        BeatLocked();
        mapping_.Close();
    }
}

bool RingSink::Write(const float* interleaved, uint32_t frames) {
    if (!interleaved || frames == 0) return true;
    std::lock_guard<std::mutex> lock(mutex_);
    if (!mapping_.valid()) return false;
    RingHeader* h = mapping_.header();
    float* ring = mapping_.data();

    uint32_t remaining = frames;
    uint32_t offset = 0;
    while (remaining > 0) {
        const uint32_t idx = static_cast<uint32_t>(writePos_ & (kRingFrames - 1));
        const uint32_t contiguous = kRingFrames - idx;
        const uint32_t chunk = remaining < contiguous ? remaining : contiguous;
        std::memcpy(ring + static_cast<size_t>(idx) * kRingChannels,
                    interleaved + static_cast<size_t>(offset) * kRingChannels,
                    static_cast<size_t>(chunk) * kRingChannels * sizeof(float));
        writePos_ += chunk;
        offset += chunk;
        remaining -= chunk;
    }
    framesWritten_ += frames;

    MemoryBarrier();
    StoreI64(&h->writePos, static_cast<int64_t>(writePos_));
    InterlockedOr(&h->producerFlags, kProducerFlagActive);
    StoreI64(&h->heartbeatMs, static_cast<int64_t>(GetTickCount64()));
    lastBeatMs_ = GetTickCount64();
    return true;
}

void RingSink::TouchHeartbeat() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (mapping_.valid()) BeatLocked();
}

void RingSink::BeatLocked() {
    const uint64_t now = GetTickCount64();
    if (now - lastBeatMs_ >= 50 || lastBeatMs_ == 0) {
        RingHeader* h = mapping_.header();
        InterlockedOr(&h->producerFlags, kProducerFlagActive);
        StoreI64(&h->heartbeatMs, static_cast<int64_t>(now));
        lastBeatMs_ = now;
    }
}

}  // namespace micinject
