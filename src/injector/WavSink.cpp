#include "WavSink.h"

#include <cstdint>
#include <cstring>

#include "MicInjectAudio.h"
#include "MicInjectShared.h"

namespace micinject {

namespace {
constexpr uint32_t kWavSampleRate = kCanonicalRate;
constexpr uint16_t kWavChannels = kCanonicalChannels;
constexpr uint16_t kWavBits = 32;
constexpr uint16_t kWavBlockAlign = kWavChannels * kWavBits / 8;
constexpr uint32_t kWavByteRate = kWavSampleRate * kWavBlockAlign;

void WriteU32(BYTE* p, uint32_t v) { std::memcpy(p, &v, 4); }
void WriteU16(BYTE* p, uint16_t v) { std::memcpy(p, &v, 2); }
}  // namespace

bool WavSink::Open(const std::wstring& path, std::wstring* err) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (file_) return true;
    if (_wfopen_s(&file_, path.c_str(), L"wb") != 0 || !file_) {
        if (err) *err = L"Cannot open WAV file for writing: " + path;
        file_ = nullptr;
        return false;
    }
    BYTE header[44] = {};
    std::memcpy(header + 0, "RIFF", 4);
    WriteU32(header + 4, 0xFFFFFFFFu);  // patched on Close
    std::memcpy(header + 8, "WAVE", 4);
    std::memcpy(header + 12, "fmt ", 4);
    WriteU32(header + 16, 16);
    WriteU16(header + 20, WAVE_FORMAT_IEEE_FLOAT);
    WriteU16(header + 22, kWavChannels);
    WriteU32(header + 24, kWavSampleRate);
    WriteU32(header + 28, kWavByteRate);
    WriteU16(header + 32, kWavBlockAlign);
    WriteU16(header + 34, kWavBits);
    std::memcpy(header + 36, "data", 4);
    WriteU32(header + 40, 0xFFFFFFFFu);  // patched on Close
    if (fwrite(header, 1, sizeof(header), file_) != sizeof(header)) {
        if (err) *err = L"Failed to write WAV header: " + path;
        fclose(file_);
        file_ = nullptr;
        return false;
    }
    path_ = path;
    framesWritten_ = 0;
    return true;
}

void WavSink::Close() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!file_) return;
    const uint64_t dataBytes = framesWritten_ * kWavBlockAlign;
    const uint32_t riffSize = static_cast<uint32_t>(36 + dataBytes);
    const uint32_t dataSize = static_cast<uint32_t>(dataBytes);
    if (fseek(file_, 4, SEEK_SET) == 0) fwrite(&riffSize, 4, 1, file_);
    if (fseek(file_, 40, SEEK_SET) == 0) fwrite(&dataSize, 4, 1, file_);
    fclose(file_);
    file_ = nullptr;
}

bool WavSink::Write(const float* interleaved, uint32_t frames) {
    if (!interleaved || frames == 0) return true;
    std::lock_guard<std::mutex> lock(mutex_);
    if (!file_) return false;
    const size_t samples = static_cast<size_t>(frames) * kWavChannels;
    const bool ok = fwrite(interleaved, sizeof(float), samples, file_) == samples;
    if (ok) framesWritten_ += frames;
    return ok;
}

}  // namespace micinject
