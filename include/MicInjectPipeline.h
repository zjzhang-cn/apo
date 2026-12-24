#pragma once

#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

// Extension point between microphone capture and APO injection.
//
// Data flow:
//   WASAPI capture -> CanonicalConverter -> IAudioProcessor::Push (capture thread)
//       -> IAudioProcessor (sync or async) -> IAudioSink::Write -> ring buffer -> APO
//
// Canonical format is always interleaved float32, stereo, 48000 Hz (AudioFormat).
// A processor such as a future real-time translator (ASR -> MT -> TTS) can buffer
// speech, run models on its own worker thread, resample TTS output back to the
// canonical format (micinject::CanonicalConverter can be reused) and push it to
// the downstream sink whenever it is ready (variable rate / bursts are fine).

namespace micinject {

struct AudioFormat {
    uint32_t sampleRate = 48000;
    uint16_t channels = 2;
};

using ProcessorOptions = std::map<std::wstring, std::wstring>;

// Downstream consumer of processed audio. Implementations must be thread-safe.
class IAudioSink {
public:
    virtual ~IAudioSink() = default;
    // interleaved: AudioFormat::channels * frames floats. Returns false on failure.
    virtual bool Write(const float* interleaved, uint32_t frames) = 0;
};

// A pluggable processing stage between capture and injection.
class IAudioProcessor {
public:
    virtual ~IAudioProcessor() = default;

    // Called once before any Push(). downstream stays valid until Stop() returns.
    virtual bool Start(const AudioFormat& format, IAudioSink* downstream,
                       const ProcessorOptions& options, std::wstring* err) = 0;

    // Called on the capture thread. Must not block (queue internally if needed).
    // ptsFrames is the canonical frame position of the first frame in the stream.
    virtual void Push(const float* interleaved, uint32_t frames, int64_t ptsFrames) = 0;

    // Called when capture ends; push any buffered tail output downstream.
    virtual void Flush() = 0;

    // Stop worker threads and release resources. Called once after Flush().
    virtual void Stop() = 0;
};

using ProcessorFactory = std::unique_ptr<IAudioProcessor> (*)();

class ProcessorRegistry {
public:
    static ProcessorRegistry& Instance() {
        static ProcessorRegistry registry;
        return registry;
    }

    void Register(const std::wstring& name, ProcessorFactory factory) {
        std::lock_guard<std::mutex> lock(mutex_);
        factories_[name] = factory;
    }

    std::unique_ptr<IAudioProcessor> Create(const std::wstring& name, std::wstring* err) const {
        ProcessorFactory factory = nullptr;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            auto it = factories_.find(name);
            if (it != factories_.end()) factory = it->second;
        }
        if (!factory) {
            if (err) *err = L"Unknown processor '" + name + L"' (available: " + Names() + L")";
            return nullptr;
        }
        return factory();
    }

    std::wstring Names() const {
        std::lock_guard<std::mutex> lock(mutex_);
        std::wstring names;
        for (const auto& entry : factories_) {
            if (!names.empty()) names += L", ";
            names += entry.first;
        }
        return names;
    }

private:
    mutable std::mutex mutex_;
    std::map<std::wstring, ProcessorFactory> factories_;
};

inline void RegisterProcessor(const std::wstring& name, ProcessorFactory factory) {
    ProcessorRegistry::Instance().Register(name, factory);
}

inline std::unique_ptr<IAudioProcessor> CreateProcessor(const std::wstring& name,
                                                        std::wstring* err) {
    return ProcessorRegistry::Instance().Create(name, err);
}

inline std::wstring AvailableProcessors() { return ProcessorRegistry::Instance().Names(); }

// Built-in pass-through processor ("none") provided by PassThroughProcessor.cpp.
std::unique_ptr<IAudioProcessor> CreatePassThroughProcessor();
void RegisterBuiltinProcessors();

// Fans out one processed stream to several sinks (ring buffer + optional WAV recorder).
class TeeSink : public IAudioSink {
public:
    void Add(IAudioSink* sink) {
        if (sink) sinks_.push_back(sink);
    }
    bool Write(const float* interleaved, uint32_t frames) override {
        bool ok = true;
        for (IAudioSink* sink : sinks_) ok = sink->Write(interleaved, frames) && ok;
        return ok;
    }

private:
    std::vector<IAudioSink*> sinks_;
};

}  // namespace micinject
