#include "MicInjectApo.h"

#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstring>

// Implemented in MicInjectApoDll.cpp
extern volatile LONG g_cDllRefCount;
extern volatile LONG g_cDllObjectCount;

namespace micinject {

void ApoLog(const wchar_t* fmt, ...) {
    wchar_t msg[1024];
    va_list args;
    va_start(args, fmt);
    _vsnwprintf_s(msg, _TRUNCATE, fmt, args);
    va_end(args);

    SYSTEMTIME st{};
    GetLocalTime(&st);
    wchar_t line[1280];
    swprintf_s(line, L"%04u-%02u-%02u %02u:%02u:%02u.%03u [pid %lu] %s\r\n", st.wYear, st.wMonth,
               st.wDay, st.wHour, st.wMinute, st.wSecond, st.wMilliseconds, GetCurrentProcessId(),
               msg);

    const int len = WideCharToMultiByte(CP_UTF8, 0, line, -1, nullptr, 0, nullptr, nullptr);
    if (len <= 1) return;
    std::string utf8(static_cast<size_t>(len - 1), '\0');
    WideCharToMultiByte(CP_UTF8, 0, line, -1, utf8.data(), len - 1, nullptr, nullptr);

    FILE* f = nullptr;
    if (_wfopen_s(&f, GetApoLogPath().c_str(), L"ab") != 0 || !f) return;
    fwrite(utf8.data(), 1, utf8.size(), f);
    fclose(f);
}

namespace {

bool ParseMediaType(IAudioMediaType* mediaType, PcmFormatInfo* out) {
    if (!mediaType || !out) return false;
    const WAVEFORMATEX* wfx = mediaType->GetAudioFormat();
    return wfx != nullptr && ParseWaveFormat(wfx, out);
}

}  // namespace

MicInjectApo::MicInjectApo(IUnknown* outer) : outer_(outer) {
    InterlockedIncrement(&g_cDllObjectCount);
}

MicInjectApo::~MicInjectApo() {
    if (locked_) {
        UnlockForProcess();
    }
    mapping_.Close();
    InterlockedDecrement(&g_cDllObjectCount);
}

// Delegating IUnknown: audiodg aggregates the APO and controls the outer identity.
STDMETHODIMP MicInjectApo::QueryInterface(REFIID riid, void** ppv) {
    if (outer_) return outer_->QueryInterface(riid, ppv);
    return NonDelegatingQueryInterface(riid, ppv);
}

STDMETHODIMP_(ULONG) MicInjectApo::AddRef() {
    if (outer_) return outer_->AddRef();
    return NonDelegatingAddRef();
}

STDMETHODIMP_(ULONG) MicInjectApo::Release() {
    if (outer_) return outer_->Release();
    return NonDelegatingRelease();
}

HRESULT MicInjectApo::NonDelegatingQueryInterface(REFIID riid, void** ppv) {
    if (!ppv) return E_POINTER;
    *ppv = nullptr;
    if (IsEqualIID(riid, IID_IUnknown)) {
        // The non-delegating identity, returned to the aggregating outer unknown / class
        // factory. Must not forward to the outer unknown.
        *ppv = static_cast<IUnknown*>(&nonDelegating_);
    } else if (IsEqualIID(riid, __uuidof(IAudioProcessingObject))) {
        *ppv = static_cast<IAudioProcessingObject*>(this);
    } else if (IsEqualIID(riid, __uuidof(IAudioProcessingObjectRT))) {
        *ppv = static_cast<IAudioProcessingObjectRT*>(this);
    } else if (IsEqualIID(riid, __uuidof(IAudioProcessingObjectConfiguration))) {
        *ppv = static_cast<IAudioProcessingObjectConfiguration*>(this);
    } else if (IsEqualIID(riid, __uuidof(IAudioSystemEffects))) {
        *ppv = static_cast<IAudioSystemEffects*>(static_cast<IAudioSystemEffects2*>(this));
    } else if (IsEqualIID(riid, __uuidof(IAudioSystemEffects2))) {
        *ppv = static_cast<IAudioSystemEffects2*>(this);
    } else {
        return E_NOINTERFACE;
    }
    reinterpret_cast<IUnknown*>(*ppv)->AddRef();
    return S_OK;
}

ULONG MicInjectApo::NonDelegatingAddRef() {
    return static_cast<ULONG>(InterlockedIncrement(&refCount_));
}

ULONG MicInjectApo::NonDelegatingRelease() {
    const LONG remaining = InterlockedDecrement(&refCount_);
    if (remaining == 0) {
        delete this;
        return 0;
    }
    return static_cast<ULONG>(remaining);
}

STDMETHODIMP MicInjectApo::Reset() {
    cursorValid_ = false;
    cursor_ = 0;
    srcPos_ = 0.0;
    return S_OK;
}

STDMETHODIMP MicInjectApo::GetLatency(HNSTIME* pTime) {
    if (!pTime) return E_POINTER;
    *pTime = 0;
    return S_OK;
}

STDMETHODIMP MicInjectApo::GetRegistrationProperties(APO_REG_PROPERTIES** ppRegProps) {
    if (!ppRegProps) return E_POINTER;
    *ppRegProps = nullptr;
    auto* props = static_cast<APO_REG_PROPERTIES*>(CoTaskMemAlloc(sizeof(APO_REG_PROPERTIES)));
    if (!props) return E_OUTOFMEMORY;
    std::memset(props, 0, sizeof(*props));
    props->clsid = kApoClsid;
    props->Flags = APO_FLAG_DEFAULT;
    wcsncpy_s(props->szFriendlyName, kApoFriendlyName, _TRUNCATE);
    wcsncpy_s(props->szCopyrightInfo, L"MicInject", _TRUNCATE);
    props->u32MajorVersion = 1;
    props->u32MinorVersion = 0;
    props->u32MinInputConnections = 1;
    props->u32MaxInputConnections = 1;
    props->u32MinOutputConnections = 1;
    props->u32MaxOutputConnections = 1;
    props->u32MaxInstances = 0xFFFFFFFFu;
    props->u32NumAPOInterfaces = 1;
    props->iidAPOInterfaceList[0] = __uuidof(IAudioProcessingObject);
    *ppRegProps = props;
    return S_OK;
}

STDMETHODIMP MicInjectApo::Initialize(UINT32 cbDataSize, BYTE* pbyData) {
    if (!pbyData || cbDataSize < sizeof(APOInitBaseStruct)) return E_INVALIDARG;
    const auto* base = reinterpret_cast<const APOInitBaseStruct*>(pbyData);
    if (!IsEqualGUID(base->clsid, kApoClsid)) {
        ApoLog(L"Initialize: invalid APO CLSID");
        return APOERR_INVALID_APO_CLSID;
    }
    bool discoveryOnly = false;
    if (cbDataSize == sizeof(APOInitSystemEffects2)) {
        discoveryOnly =
            reinterpret_cast<const APOInitSystemEffects2*>(pbyData)->InitializeForDiscoveryOnly != FALSE;
    } else if (cbDataSize == sizeof(APOInitSystemEffects3)) {
        discoveryOnly =
            reinterpret_cast<const APOInitSystemEffects3*>(pbyData)->InitializeForDiscoveryOnly != FALSE;
    }
    if (discoveryOnly) {
        return S_OK;
    }
    if (initialized_) return APOERR_ALREADY_INITIALIZED;
    initialized_ = true;
    ApoLog(L"Initialize OK (cbDataSize=%u, pid=%lu)", cbDataSize, GetCurrentProcessId());
    return S_OK;
}

STDMETHODIMP MicInjectApo::IsInputFormatSupported(IAudioMediaType* pOppositeFormat,
                                                  IAudioMediaType* pRequestedInputFormat,
                                                  IAudioMediaType** ppSupportedInputFormat) {
    (void)pOppositeFormat;
    if (!ppSupportedInputFormat) return E_POINTER;
    *ppSupportedInputFormat = nullptr;
    if (!pRequestedInputFormat) return S_OK;
    PcmFormatInfo fmt{};
    if (!ParseMediaType(pRequestedInputFormat, &fmt)) return APOERR_FORMAT_NOT_SUPPORTED;
    *ppSupportedInputFormat = pRequestedInputFormat;
    pRequestedInputFormat->AddRef();
    return S_OK;
}

STDMETHODIMP MicInjectApo::IsOutputFormatSupported(IAudioMediaType* pInputFormat,
                                                   IAudioMediaType* pRequestedOutputFormat,
                                                   IAudioMediaType** ppSupportedOutputFormat) {
    (void)pInputFormat;
    if (!ppSupportedOutputFormat) return E_POINTER;
    *ppSupportedOutputFormat = nullptr;
    if (!pRequestedOutputFormat) return S_OK;
    PcmFormatInfo fmt{};
    if (!ParseMediaType(pRequestedOutputFormat, &fmt)) return APOERR_FORMAT_NOT_SUPPORTED;
    *ppSupportedOutputFormat = pRequestedOutputFormat;
    pRequestedOutputFormat->AddRef();
    return S_OK;
}

STDMETHODIMP MicInjectApo::GetInputChannelCount(UINT32* pu32ChannelCount) {
    if (!pu32ChannelCount) return E_POINTER;
    *pu32ChannelCount = inFmt_.channels ? inFmt_.channels : kCanonicalChannels;
    return S_OK;
}

STDMETHODIMP MicInjectApo::LockForProcess(UINT32 u32NumInputConnections,
                                          APO_CONNECTION_DESCRIPTOR** ppInputConnections,
                                          UINT32 u32NumOutputConnections,
                                          APO_CONNECTION_DESCRIPTOR** ppOutputConnections) {
    if (!initialized_) return APOERR_NOT_INITIALIZED;
    if (locked_) return APOERR_APO_LOCKED;
    if (u32NumInputConnections != 1 || u32NumOutputConnections != 1) {
        return APOERR_NUM_CONNECTIONS_INVALID;
    }
    if (!ppInputConnections || !ppOutputConnections || !ppInputConnections[0] ||
        !ppOutputConnections[0]) {
        return E_POINTER;
    }
    PcmFormatInfo inFmt{}, outFmt{};
    if (!ParseMediaType(ppInputConnections[0]->pFormat, &inFmt) ||
        !ParseMediaType(ppOutputConnections[0]->pFormat, &outFmt)) {
        ApoLog(L"LockForProcess: unsupported connection format");
        return APOERR_INVALID_CONNECTION_FORMAT;
    }
    if (inFmt.channels != outFmt.channels || inFmt.sampleRate != outFmt.sampleRate ||
        inFmt.blockAlign != outFmt.blockAlign) {
        ApoLog(L"LockForProcess: input/output formats mismatch");
        return APOERR_INVALID_CONNECTION_FORMAT;
    }
    inFmt_ = inFmt;
    outFmt_ = outFmt;
    cursorValid_ = false;
    cursor_ = 0;
    srcPos_ = 0.0;

    if (!mapping_.valid()) {
        if (mapping_.OpenForConsumer()) AttachRing();
    }
    locked_ = true;
    ApoLog(L"LockForProcess: %u Hz, %u ch, %u-bit %s, blockAlign=%u, ring=%s", outFmt_.sampleRate,
           outFmt_.channels, outFmt_.bitsPerSample, outFmt_.isFloat ? L"float" : L"pcm",
           outFmt_.blockAlign, mapping_.valid() ? L"attached" : L"missing");
    return S_OK;
}

STDMETHODIMP MicInjectApo::UnlockForProcess() {
    if (!locked_) return S_OK;
    locked_ = false;
    DetachRing();
    mapping_.Close();
    cursorValid_ = false;
    ApoLog(L"UnlockForProcess");
    return S_OK;
}

STDMETHODIMP_(void) MicInjectApo::APOProcess(UINT32 u32NumInputConnections,
                                             APO_CONNECTION_PROPERTY** ppInputConnections,
                                             UINT32 u32NumOutputConnections,
                                             APO_CONNECTION_PROPERTY** ppOutputConnections) {
    if (!locked_ || u32NumInputConnections < 1 || u32NumOutputConnections < 1 ||
        !ppInputConnections || !ppOutputConnections) {
        return;
    }
    APO_CONNECTION_PROPERTY* in = ppInputConnections[0];
    APO_CONNECTION_PROPERTY* out = ppOutputConnections[0];
    if (!in || !out || !out->pBuffer) return;

    const UINT32 frames = in->u32ValidFrameCount;
    out->u32ValidFrameCount = frames;
    out->u32BufferFlags = BUFFER_VALID;
    if (frames == 0) return;

    const uint64_t now = GetTickCount64();
    if (!mapping_.valid() && now - lastOpenAttemptMs_ >= 300) {
        lastOpenAttemptMs_ = now;
        if (mapping_.OpenForConsumer()) AttachRing();
    }

    bool useInject = false;
    uint64_t writePos = 0;
    if (mapping_.valid()) {
        RingHeader* h = mapping_.header();
        const int64_t beat = LoadI64(&h->heartbeatMs);
        const LONG flags = LoadI32(&h->producerFlags);
        const bool active = (flags & kProducerFlagActive) != 0;
        const bool fresh =
            active && beat > 0 && now >= static_cast<uint64_t>(beat) &&
            now - static_cast<uint64_t>(beat) <= kHeartbeatTimeoutMs;
        if (fresh) {
            useInject = true;
            writePos = static_cast<uint64_t>(LoadI64(&h->writePos));
        }
    }

    if (!useInject) {
        ProcessPassthrough(in, out, frames);
        cursorValid_ = false;
        if (mapping_.valid()) {
            StoreI64(&mapping_.header()->apoHeartbeatMs, static_cast<int64_t>(now));
            SetState(kApoStateWaiting);
        }
        return;
    }

    RingHeader* h = mapping_.header();
    const float* ring = mapping_.data();
    const LONG generation = LoadI32(&h->generation);
    const uint64_t snapshot = writePos;

    // Bootstrap a jitter cushion only on first use / producer restart / generation change /
    // backlog overflow. After an underrun the cursor stays at the snapshot so buffered
    // history is never replayed while the producer is only silent (e.g. a translator
    // waiting for model output).
    if (!cursorValid_ || generation != lastGeneration_ || snapshot < cursor_ ||
        snapshot - cursor_ > kMaxBacklogFrames) {
        lastGeneration_ = generation;
        cursor_ = snapshot > kTargetLatencyFrames ? snapshot - kTargetLatencyFrames : 0;
        srcPos_ = static_cast<double>(cursor_);
        cursorValid_ = true;
    }

    const double step = static_cast<double>(kCanonicalRate) / outFmt_.sampleRate;
    const uint16_t outCh = outFmt_.channels;
    const uint16_t outBps = outFmt_.bytesPerSample();
    BYTE* outBytes = reinterpret_cast<BYTE*>(out->pBuffer);
    bool underrun = false;

    auto readFrame = [&](uint64_t idx, float& l, float& r) -> bool {
        if (idx >= snapshot) return false;
        const uint32_t ri = static_cast<uint32_t>(idx & (kRingFrames - 1));
        l = ring[static_cast<size_t>(ri) * kRingChannels + 0];
        r = ring[static_cast<size_t>(ri) * kRingChannels + 1];
        return true;
    };
    auto writeZeroFrame = [&](UINT32 i) {
        BYTE* dst = outBytes + static_cast<size_t>(i) * outFmt_.blockAlign;
        for (uint16_t c = 0; c < outCh; ++c) {
            WriteSample(dst + static_cast<size_t>(c) * outBps, outFmt_.bitsPerSample,
                        outFmt_.isFloat, 0.0f);
        }
    };

    for (UINT32 i = 0; i < frames; ++i) {
        const uint64_t i0 = static_cast<uint64_t>(srcPos_);
        const float frac = static_cast<float>(srcPos_ - static_cast<double>(i0));
        float l0 = 0.0f, r0 = 0.0f, l1 = 0.0f, r1 = 0.0f;
        if (!readFrame(i0, l0, r0)) {
            // Producer online but no frame at this position yet: emit silence for the
            // remainder of this buffer and park the cursor at the write head.
            underrun = true;
            for (UINT32 j = i; j < frames; ++j) writeZeroFrame(j);
            break;
        }
        if (frac > 1e-6f) {
            // A single missing lookahead frame near the write head: hold the previous
            // sample instead of inserting an audible gap.
            if (!readFrame(i0 + 1, l1, r1)) {
                l1 = l0;
                r1 = r0;
            }
        } else {
            l1 = l0;
            r1 = r0;
        }
        const float l = l0 + (l1 - l0) * frac;
        const float r = r0 + (r1 - r0) * frac;
        BYTE* dst = outBytes + static_cast<size_t>(i) * outFmt_.blockAlign;
        for (uint16_t c = 0; c < outCh; ++c) {
            WriteSample(dst + static_cast<size_t>(c) * outBps, outFmt_.bitsPerSample,
                        outFmt_.isFloat, MapChannel(l, r, c, outCh));
        }
        srcPos_ += step;
    }

    if (underrun) {
        cursor_ = snapshot;
        srcPos_ = static_cast<double>(snapshot);
        StoreI64(&h->apoUnderruns, LoadI64(&h->apoUnderruns) + 1);
    } else {
        cursor_ = static_cast<uint64_t>(srcPos_);
    }
    StoreI64(&h->apoHeartbeatMs, static_cast<int64_t>(now));
    StoreI64(&h->apoConsumedFrames, static_cast<int64_t>(cursor_));
    SetState(underrun ? kApoStateUnderrun : kApoStateInjecting);
}

STDMETHODIMP_(UINT32) MicInjectApo::CalcInputFrames(UINT32 u32OutputFrameCount) {
    return u32OutputFrameCount;
}

STDMETHODIMP_(UINT32) MicInjectApo::CalcOutputFrames(UINT32 u32InputFrameCount) {
    return u32InputFrameCount;
}

STDMETHODIMP MicInjectApo::GetEffectsList(LPGUID* ppEffectsIds, UINT* pcEffects, HANDLE Event) {
    (void)Event;
    if (ppEffectsIds) *ppEffectsIds = nullptr;
    if (pcEffects) *pcEffects = 0;
    return S_OK;
}

void MicInjectApo::AttachRing() {
    if (!mapping_.valid() || ringAttached_) return;
    InterlockedIncrement(&mapping_.header()->apoInstances);
    ringAttached_ = true;
    SetState(kApoStateWaiting);
    ApoLog(L"Ring attached (%s)", GetRingPath().c_str());
}

void MicInjectApo::DetachRing() {
    if (!mapping_.valid() || !ringAttached_) return;
    RingHeader* h = mapping_.header();
    const LONG remaining = InterlockedDecrement(&h->apoInstances);
    ringAttached_ = false;
    if (remaining <= 0) {
        InterlockedExchange(&h->apoInstances, 0);
        SetState(kApoStateNoInstance);
    }
}

void MicInjectApo::SetState(int32_t state) {
    if (mapping_.valid()) InterlockedExchange(&mapping_.header()->apoState, state);
}

void MicInjectApo::ProcessPassthrough(APO_CONNECTION_PROPERTY* in, APO_CONNECTION_PROPERTY* out,
                                      UINT32 frames) {
    BYTE* dst = reinterpret_cast<BYTE*>(out->pBuffer);
    const BYTE* src = reinterpret_cast<const BYTE*>(in->pBuffer);
    const bool silent = (in->u32BufferFlags == BUFFER_SILENT) || !src;
    if (silent) {
        std::memset(dst, 0, static_cast<size_t>(frames) * outFmt_.blockAlign);
        return;
    }
    if (inFmt_.isFloat == outFmt_.isFloat && inFmt_.bitsPerSample == outFmt_.bitsPerSample &&
        inFmt_.blockAlign == outFmt_.blockAlign) {
        if (src != dst) {
            std::memcpy(dst, src, static_cast<size_t>(frames) * outFmt_.blockAlign);
        }
        return;
    }
    const uint16_t inBps = inFmt_.bytesPerSample();
    const uint16_t outBps = outFmt_.bytesPerSample();
    const uint16_t channels = outFmt_.channels;
    for (UINT32 i = 0; i < frames; ++i) {
        const BYTE* s = src + static_cast<size_t>(i) * inFmt_.blockAlign;
        BYTE* d = dst + static_cast<size_t>(i) * outFmt_.blockAlign;
        for (uint16_t c = 0; c < channels; ++c) {
            const float v =
                ReadSample(s + static_cast<size_t>(c) * inBps, inFmt_.bitsPerSample, inFmt_.isFloat);
            WriteSample(d + static_cast<size_t>(c) * outBps, outFmt_.bitsPerSample,
                        outFmt_.isFloat, v);
        }
    }
}

}  // namespace micinject
