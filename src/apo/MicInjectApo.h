#pragma once

#include <windows.h>
#include <objbase.h>

#include <audiomediatype.h>
#include <audioenginebaseapo.h>
#include <audioengineextensionapo.h>
#include <mmdeviceapi.h>

#include "MicInjectAudio.h"
#include "MicInjectShared.h"

namespace micinject {

void ApoLog(const wchar_t* fmt, ...);

// Capture stream-effect APO injected on the target microphone endpoint.
// Loaded by audiodg.exe; reads the shared-memory ring buffer filled by MicInjector.exe
// and replaces the capture stream with the injected audio. Falls back to passing the
// original microphone audio through when no live producer is present.
class MicInjectApo final : public IAudioProcessingObject,
                           public IAudioProcessingObjectRT,
                           public IAudioProcessingObjectConfiguration,
                           public IAudioSystemEffects2 {
public:
    explicit MicInjectApo(IUnknown* outer = nullptr);
    ~MicInjectApo();

    // IUnknown (delegating: forwards to the controlling outer unknown when aggregated)
    STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override;
    STDMETHODIMP_(ULONG) AddRef() override;
    STDMETHODIMP_(ULONG) Release() override;

    // Non-delegating IUnknown used as the aggregated inner identity.
    HRESULT NonDelegatingQueryInterface(REFIID riid, void** ppv);
    ULONG NonDelegatingAddRef();
    ULONG NonDelegatingRelease();

    // IAudioProcessingObject
    STDMETHODIMP Reset() override;
    STDMETHODIMP GetLatency(HNSTIME* pTime) override;
    STDMETHODIMP GetRegistrationProperties(APO_REG_PROPERTIES** ppRegProps) override;
    STDMETHODIMP Initialize(UINT32 cbDataSize, BYTE* pbyData) override;
    STDMETHODIMP IsInputFormatSupported(IAudioMediaType* pOppositeFormat,
                                        IAudioMediaType* pRequestedInputFormat,
                                        IAudioMediaType** ppSupportedInputFormat) override;
    STDMETHODIMP IsOutputFormatSupported(IAudioMediaType* pInputFormat,
                                         IAudioMediaType* pRequestedOutputFormat,
                                         IAudioMediaType** ppSupportedOutputFormat) override;
    STDMETHODIMP GetInputChannelCount(UINT32* pu32ChannelCount) override;

    // IAudioProcessingObjectConfiguration
    STDMETHODIMP LockForProcess(UINT32 u32NumInputConnections,
                                APO_CONNECTION_DESCRIPTOR** ppInputConnections,
                                UINT32 u32NumOutputConnections,
                                APO_CONNECTION_DESCRIPTOR** ppOutputConnections) override;
    STDMETHODIMP UnlockForProcess() override;

    // IAudioProcessingObjectRT
    STDMETHODIMP_(void) APOProcess(UINT32 u32NumInputConnections,
                                   APO_CONNECTION_PROPERTY** ppInputConnections,
                                   UINT32 u32NumOutputConnections,
                                   APO_CONNECTION_PROPERTY** ppOutputConnections) override;
    STDMETHODIMP_(UINT32) CalcInputFrames(UINT32 u32OutputFrameCount) override;
    STDMETHODIMP_(UINT32) CalcOutputFrames(UINT32 u32InputFrameCount) override;

    // IAudioSystemEffects2
    STDMETHODIMP GetEffectsList(LPGUID* ppEffectsIds, UINT* pcEffects, HANDLE Event) override;

private:
    class NonDelegatingUnknown final : public IUnknown {
    public:
        explicit NonDelegatingUnknown(MicInjectApo* owner) : owner_(owner) {}
        STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
            return owner_->NonDelegatingQueryInterface(riid, ppv);
        }
        STDMETHODIMP_(ULONG) AddRef() override { return owner_->NonDelegatingAddRef(); }
        STDMETHODIMP_(ULONG) Release() override { return owner_->NonDelegatingRelease(); }

    private:
        MicInjectApo* owner_;
    };

    void AttachRing();
    void DetachRing();
    void SetState(int32_t state);
    void ProcessPassthrough(APO_CONNECTION_PROPERTY* in, APO_CONNECTION_PROPERTY* out,
                            UINT32 frames);

    IUnknown* outer_ = nullptr;  // non-owning; audiodg creates the APO via COM aggregation
    NonDelegatingUnknown nonDelegating_{this};
    LONG refCount_ = 1;
    bool initialized_ = false;
    bool locked_ = false;
    PcmFormatInfo inFmt_{};
    PcmFormatInfo outFmt_{};

    RingMapping mapping_;
    bool ringAttached_ = false;
    uint64_t lastOpenAttemptMs_ = 0;

    // Per-stream injection cursor state (canonical 48 kHz stereo ring, fractional position
    // allows conversion to any output sample rate with linear interpolation).
    bool cursorValid_ = false;
    uint64_t cursor_ = 0;
    double srcPos_ = 0.0;
    LONG lastGeneration_ = 0;
};

}  // namespace micinject
