#pragma once

#include <windows.h>
#include <mmreg.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

// PCM/float sample helpers, WAVEFORMATEX parsing and canonical conversion
// (canonical = interleaved float32, stereo, 48000 Hz).

namespace micinject {

inline constexpr uint32_t kCanonicalRate = 48000;
inline constexpr uint16_t kCanonicalChannels = 2;

struct PcmFormatInfo {
    uint16_t channels = 0;
    uint32_t sampleRate = 0;
    uint16_t blockAlign = 0;
    uint16_t bitsPerSample = 0;
    uint16_t validBitsPerSample = 0;
    bool isFloat = false;
    uint16_t bytesPerSample() const { return static_cast<uint16_t>(bitsPerSample / 8); }
};

inline bool ParseWaveFormat(const WAVEFORMATEX* wfx, PcmFormatInfo* out) {
    if (!wfx || !out) return false;
    PcmFormatInfo f{};
    f.channels = wfx->nChannels;
    f.sampleRate = wfx->nSamplesPerSec;
    f.bitsPerSample = wfx->wBitsPerSample;
    f.validBitsPerSample = wfx->wBitsPerSample;
    f.blockAlign = wfx->nBlockAlign;
    const uint16_t tag = wfx->wFormatTag;
    if (tag == WAVE_FORMAT_IEEE_FLOAT) {
        f.isFloat = true;
    } else if (tag == WAVE_FORMAT_EXTENSIBLE) {
        if (wfx->cbSize < 22) return false;
        const auto* ext = reinterpret_cast<const WAVEFORMATEXTENSIBLE*>(wfx);
        static const GUID kSubtypePcm = {WAVE_FORMAT_PCM, 0x0000, 0x0010,
                                         {0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71}};
        static const GUID kSubtypeFloat = {WAVE_FORMAT_IEEE_FLOAT, 0x0000, 0x0010,
                                           {0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71}};
        if (IsEqualGUID(ext->SubFormat, kSubtypeFloat)) {
            f.isFloat = true;
        } else if (IsEqualGUID(ext->SubFormat, kSubtypePcm)) {
            f.isFloat = false;
        } else {
            return false;
        }
        f.validBitsPerSample = ext->Samples.wValidBitsPerSample;
    } else if (tag == WAVE_FORMAT_PCM) {
        f.isFloat = false;
    } else {
        return false;
    }
    if (f.channels == 0 || f.channels > 8) return false;
    if (f.sampleRate < 8000 || f.sampleRate > 192000) return false;
    if (f.isFloat) {
        if (f.bitsPerSample != 32) return false;
    } else if (f.bitsPerSample != 16 && f.bitsPerSample != 24 && f.bitsPerSample != 32) {
        return false;
    }
    if (f.validBitsPerSample == 0 || f.validBitsPerSample > f.bitsPerSample) {
        f.validBitsPerSample = f.bitsPerSample;
    }
    if (f.blockAlign == 0) {
        f.blockAlign = static_cast<uint16_t>(f.channels * f.bitsPerSample / 8);
    }
    *out = f;
    return true;
}

inline float ReadSample(const BYTE* p, uint16_t bits, bool isFloat) {
    if (isFloat) {
        float v = 0.0f;
        std::memcpy(&v, p, sizeof(v));
        return v;
    }
    if (bits == 16) {
        int16_t v = 0;
        std::memcpy(&v, p, sizeof(v));
        return static_cast<float>(v) / 32768.0f;
    }
    if (bits == 24) {
        int32_t v = static_cast<int32_t>(
            static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
            (static_cast<uint32_t>(p[2]) << 16));
        if (v & 0x00800000) v |= static_cast<int32_t>(~0x00FFFFFFu);
        return static_cast<float>(v) / 8388608.0f;
    }
    if (bits == 32) {
        int32_t v = 0;
        std::memcpy(&v, p, sizeof(v));
        return static_cast<float>(static_cast<double>(v) / 2147483648.0);
    }
    return 0.0f;
}

inline void WriteSample(BYTE* p, uint16_t bits, bool isFloat, float value) {
    if (!(value == value)) value = 0.0f;  // NaN guard
    value = std::max(-1.0f, std::min(1.0f, value));
    if (isFloat) {
        std::memcpy(p, &value, sizeof(value));
        return;
    }
    switch (bits) {
        case 16: {
            long v = std::lrintf(value * 32767.0f);
            v = std::max(-32768L, std::min(32767L, v));
            int16_t s = static_cast<int16_t>(v);
            std::memcpy(p, &s, sizeof(s));
            break;
        }
        case 24: {
            long v = std::lrintf(value * 8388607.0f);
            v = std::max(-8388608L, std::min(8388607L, v));
            p[0] = static_cast<BYTE>(v & 0xFF);
            p[1] = static_cast<BYTE>((v >> 8) & 0xFF);
            p[2] = static_cast<BYTE>((v >> 16) & 0xFF);
            break;
        }
        case 32: {
            long long v = std::llrint(static_cast<double>(value) * 2147483647.0);
            v = std::max(-2147483648LL, std::min(2147483647LL, v));
            int32_t s = static_cast<int32_t>(v);
            std::memcpy(p, &s, sizeof(s));
            break;
        }
        default:
            break;
    }
}

// Maps stereo canonical channels to an output channel index.
inline float MapChannel(float l, float r, uint16_t channel, uint16_t outChannels) {
    if (outChannels == 1) return 0.5f * (l + r);
    return (channel & 1) ? r : l;
}

// Converts a WASAPI capture mix format into canonical stereo float32 @ 48 kHz.
// Owns the streaming interpolation state across Process() calls.
class CanonicalConverter {
public:
    bool Init(const WAVEFORMATEX* wfx, std::wstring* err = nullptr) {
        if (!ParseWaveFormat(wfx, &fmt_)) {
            if (err) *err = L"Unsupported source audio format";
            return false;
        }
        direct_ = (fmt_.sampleRate == kCanonicalRate);
        Reset();
        return true;
    }

    void Reset() {
        t_ = 0.0;
        prevL_ = 0.0f;
        prevR_ = 0.0f;
        primed_ = false;
    }

    bool valid() const { return fmt_.channels != 0; }
    const PcmFormatInfo& format() const { return fmt_; }

    // Appends canonical stereo float32 interleaved frames to out.
    void Process(const BYTE* input, uint32_t frames, bool silent, std::vector<float>& out) {
        if (!fmt_.channels || frames == 0) return;
        const uint16_t bps = fmt_.bytesPerSample();
        const uint16_t ch = fmt_.channels;
        const uint32_t blockAlign = fmt_.blockAlign ? fmt_.blockAlign : ch * bps;

        auto decodeFrame = [&](uint32_t i, float* l, float* r) {
            if (silent || !input) {
                *l = 0.0f;
                *r = 0.0f;
                return;
            }
            const BYTE* p = input + static_cast<size_t>(i) * blockAlign;
            if (ch == 1) {
                const float v = ReadSample(p, fmt_.bitsPerSample, fmt_.isFloat);
                *l = v;
                *r = v;
            } else {
                *l = ReadSample(p, fmt_.bitsPerSample, fmt_.isFloat);
                *r = ReadSample(p + bps, fmt_.bitsPerSample, fmt_.isFloat);
            }
        };

        if (direct_) {
            out.reserve(out.size() + static_cast<size_t>(frames) * 2);
            for (uint32_t i = 0; i < frames; ++i) {
                float l = 0.0f, r = 0.0f;
                decodeFrame(i, &l, &r);
                out.push_back(l);
                out.push_back(r);
            }
            return;
        }

        const double step = static_cast<double>(fmt_.sampleRate) / kCanonicalRate;
        if (!primed_) {
            prevL_ = 0.0f;
            prevR_ = 0.0f;
            t_ = 0.0;
            primed_ = true;
        }
        for (uint32_t i = 0; i < frames; ++i) {
            float l = 0.0f, r = 0.0f;
            decodeFrame(i, &l, &r);
            while (t_ < 1.0) {
                const float tf = static_cast<float>(t_);
                out.push_back(prevL_ + (l - prevL_) * tf);
                out.push_back(prevR_ + (r - prevR_) * tf);
                t_ += step;
            }
            t_ -= 1.0;
            prevL_ = l;
            prevR_ = r;
        }
    }

private:
    PcmFormatInfo fmt_{};
    bool direct_ = true;
    double t_ = 0.0;
    float prevL_ = 0.0f;
    float prevR_ = 0.0f;
    bool primed_ = false;
};

}  // namespace micinject
