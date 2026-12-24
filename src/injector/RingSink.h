#pragma once

#include <cstdint>
#include <mutex>
#include <string>

#include "MicInjectPipeline.h"
#include "MicInjectShared.h"

namespace micinject {

// Writes canonical stereo float32 frames into the shared-memory ring buffer and
// keeps the producer heartbeat fresh. Thread-safe for Write()/TouchHeartbeat().
class RingSink final : public IAudioSink {
public:
    explicit RingSink(bool resetOnOpen = false) : resetOnOpen_(resetOnOpen) {}
    ~RingSink() override { Close(); }

    bool Open(std::wstring* err, const std::wstring& sourceName,
              const std::wstring& pathOverride = L"");
    void Close();

    bool Write(const float* interleaved, uint32_t frames) override;
    void TouchHeartbeat();

    bool isOpen() const { return mapping_.valid(); }
    RingHeader* header() const { return mapping_.header(); }
    uint64_t framesWritten() const { return framesWritten_; }

private:
    void BeatLocked();

    RingMapping mapping_;
    bool resetOnOpen_ = false;
    uint64_t writePos_ = 0;
    uint64_t framesWritten_ = 0;
    uint64_t lastBeatMs_ = 0;
    std::mutex mutex_;
};

}  // namespace micinject
