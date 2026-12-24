#include "PassThroughProcessor.h"

namespace micinject {

bool PassThroughProcessor::Start(const AudioFormat& format, IAudioSink* downstream,
                                 const ProcessorOptions& options, std::wstring* err) {
    (void)format;
    (void)options;
    if (!downstream) {
        if (err) *err = L"PassThroughProcessor requires a downstream sink";
        return false;
    }
    downstream_ = downstream;
    return true;
}

void PassThroughProcessor::Push(const float* interleaved, uint32_t frames, int64_t ptsFrames) {
    (void)ptsFrames;
    if (downstream_ && interleaved && frames > 0) {
        downstream_->Write(interleaved, frames);
    }
}

void PassThroughProcessor::Flush() {}

void PassThroughProcessor::Stop() { downstream_ = nullptr; }

std::unique_ptr<IAudioProcessor> CreatePassThroughProcessor() {
    return std::make_unique<PassThroughProcessor>();
}

void RegisterBuiltinProcessors() {
    RegisterProcessor(L"none", &CreatePassThroughProcessor);
}

}  // namespace micinject
