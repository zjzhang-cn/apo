#pragma once

#include <cstdio>
#include <mutex>
#include <string>

#include "MicInjectPipeline.h"

namespace micinject {

// Records the actual injected stream (canonical float32 stereo @ 48 kHz) to a WAV file.
class WavSink final : public IAudioSink {
public:
    ~WavSink() override { Close(); }

    bool Open(const std::wstring& path, std::wstring* err);
    void Close();
    bool Write(const float* interleaved, uint32_t frames) override;

    uint64_t framesWritten() const { return framesWritten_; }
    const std::wstring& path() const { return path_; }

private:
    std::mutex mutex_;
    FILE* file_ = nullptr;
    std::wstring path_;
    uint64_t framesWritten_ = 0;
};

}  // namespace micinject
