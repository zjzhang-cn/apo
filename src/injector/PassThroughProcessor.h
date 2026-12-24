#pragma once

#include "MicInjectPipeline.h"

namespace micinject {

// Default processor: forwards captured canonical frames straight to the sink.
class PassThroughProcessor final : public IAudioProcessor {
public:
    bool Start(const AudioFormat& format, IAudioSink* downstream, const ProcessorOptions& options,
               std::wstring* err) override;
    void Push(const float* interleaved, uint32_t frames, int64_t ptsFrames) override;
    void Flush() override;
    void Stop() override;

private:
    IAudioSink* downstream_ = nullptr;
};

}  // namespace micinject
