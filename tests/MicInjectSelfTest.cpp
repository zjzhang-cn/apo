#include <windows.h>
#include <objbase.h>

#include <audioclient.h>
#include <audiomediatype.h>
#include <audioenginebaseapo.h>
#include <mmdeviceapi.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "MicInjectAudio.h"
#include "MicInjectPipeline.h"
#include "MicInjectShared.h"
#include "PassThroughProcessor.h"
#include "RingSink.h"

using namespace micinject;

namespace {

constexpr double kPi = 3.14159265358979323846;

int g_checks = 0;
int g_failures = 0;

std::string ToUtf8(const std::wstring& w) {
    if (w.empty()) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0,
                                      nullptr, nullptr);
    std::string s(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), s.data(), n, nullptr,
                        nullptr);
    return s;
}

void LogLine(const std::wstring& s) {
    const std::string u = ToUtf8(s) + "\n";
    fwrite(u.data(), 1, u.size(), stdout);
    fflush(stdout);
}

void Check(bool ok, const wchar_t* expr, int line, const std::wstring& detail = L"") {
    ++g_checks;
    if (ok) return;
    ++g_failures;
    std::wstring msg = L"    FAIL: " + std::wstring(expr) + L" @" + std::to_wstring(line);
    if (!detail.empty()) msg += L" | " + detail;
    LogLine(msg);
}

void CheckNear(double actual, double expected, double tol, const wchar_t* expr, int line) {
    ++g_checks;
    if (std::fabs(actual - expected) <= tol) return;
    ++g_failures;
    wchar_t buf[256];
    swprintf_s(buf, L"got %.6f expected %.6f tol %.6f", actual, expected, tol);
    LogLine(L"    FAIL: " + std::wstring(expr) + L" @" + std::to_wstring(line) + L" | " + buf);
}

#define CHECK(cond) Check((cond), L#cond, __LINE__)
#define CHECK_NEAR(actual, expected, tol) CheckNear((actual), (expected), (tol), L#actual, __LINE__)

void TestSection(const wchar_t* name) { LogLine(L"\n=== " + std::wstring(name) + L" ==="); }

std::wstring ExeDir() {
    wchar_t path[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, path, MAX_PATH);
    std::wstring s = path;
    const size_t pos = s.find_last_of(L"\\/");
    return (pos == std::wstring::npos) ? L"" : s.substr(0, pos + 1);
}

bool DeleteIfExists(const std::wstring& path) {
    if (DeleteFileW(path.c_str())) return true;
    return GetLastError() == ERROR_FILE_NOT_FOUND;
}

// ---------------------------------------------------------------- fake media type

class FakeAudioMediaType final : public IAudioMediaType {
public:
    FakeAudioMediaType() { std::memset(&wfx_, 0, sizeof(wfx_)); }

    static FakeAudioMediaType* CreateFloat(uint32_t rate, uint16_t ch, bool extensible) {
        auto* t = new FakeAudioMediaType();
        WAVEFORMATEX& f = t->wfx_.Format;
        f.wFormatTag = extensible ? WAVE_FORMAT_EXTENSIBLE : WAVE_FORMAT_IEEE_FLOAT;
        f.nChannels = ch;
        f.nSamplesPerSec = rate;
        f.wBitsPerSample = 32;
        f.nBlockAlign = static_cast<WORD>(ch * 4);
        f.nAvgBytesPerSec = rate * f.nBlockAlign;
        if (extensible) {
            f.cbSize = 22;
            t->wfx_.Samples.wValidBitsPerSample = 32;
            t->wfx_.dwChannelMask = ch == 1 ? 4 : (ch == 2 ? 3 : 0);
            t->wfx_.SubFormat = kSubtypeIeeeFloat;
        }
        return t;
    }

    static FakeAudioMediaType* CreatePcm(uint16_t bits, uint32_t rate, uint16_t ch) {
        auto* t = new FakeAudioMediaType();
        WAVEFORMATEX& f = t->wfx_.Format;
        f.wFormatTag = WAVE_FORMAT_PCM;
        f.nChannels = ch;
        f.nSamplesPerSec = rate;
        f.wBitsPerSample = bits;
        f.nBlockAlign = static_cast<WORD>(ch * bits / 8);
        f.nAvgBytesPerSec = rate * f.nBlockAlign;
        return t;
    }

    static FakeAudioMediaType* CreateRaw(uint16_t tag, uint32_t rate, uint16_t ch, uint16_t bits,
                                         uint16_t blockAlign) {
        auto* t = new FakeAudioMediaType();
        WAVEFORMATEX& f = t->wfx_.Format;
        f.wFormatTag = tag;
        f.nChannels = ch;
        f.nSamplesPerSec = rate;
        f.wBitsPerSample = bits;
        f.nBlockAlign = blockAlign;
        f.nAvgBytesPerSec = rate * blockAlign;
        return t;
    }

    STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        *ppv = nullptr;
        if (IsEqualIID(riid, IID_IUnknown) || IsEqualIID(riid, __uuidof(IAudioMediaType))) {
            *ppv = static_cast<IAudioMediaType*>(this);
            AddRef();
            return S_OK;
        }
        return E_NOINTERFACE;
    }
    STDMETHODIMP_(ULONG) AddRef() override { return static_cast<ULONG>(InterlockedIncrement(&ref_)); }
    STDMETHODIMP_(ULONG) Release() override {
        const LONG r = InterlockedDecrement(&ref_);
        if (r == 0) {
            delete this;
            return 0;
        }
        return static_cast<ULONG>(r);
    }
    STDMETHODIMP IsCompressedFormat(BOOL* pfCompressed) override {
        if (!pfCompressed) return E_POINTER;
        *pfCompressed = FALSE;
        return S_OK;
    }
    STDMETHODIMP IsEqual(IAudioMediaType* other, DWORD* flags) override {
        if (flags) *flags = 0;
        if (!other) return E_POINTER;
        const WAVEFORMATEX* a = GetAudioFormat();
        const WAVEFORMATEX* b = other->GetAudioFormat();
        if (!b) return S_FALSE;
        const bool same = a->wFormatTag == b->wFormatTag && a->nChannels == b->nChannels &&
                          a->nSamplesPerSec == b->nSamplesPerSec &&
                          a->wBitsPerSample == b->wBitsPerSample &&
                          a->nBlockAlign == b->nBlockAlign;
        return same ? S_OK : S_FALSE;
    }
    const WAVEFORMATEX* STDMETHODCALLTYPE GetAudioFormat() override { return &wfx_.Format; }
    STDMETHODIMP GetUncompressedAudioFormat(UNCOMPRESSEDAUDIOFORMAT* out) override {
        if (!out) return E_POINTER;
        PcmFormatInfo f{};
        ParseWaveFormat(&wfx_.Format, &f);
        std::memset(out, 0, sizeof(*out));
        out->dwSamplesPerFrame = f.channels;
        out->dwBytesPerSampleContainer = f.bytesPerSample();
        out->dwValidBitsPerSample = f.validBitsPerSample;
        out->fFramesPerSecond = static_cast<float>(f.sampleRate);
        return S_OK;
    }

private:
    static constexpr GUID kSubtypeIeeeFloat = {
        0x00000003, 0x0000, 0x0010, {0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71}};
    WAVEFORMATEXTENSIBLE wfx_{};
    LONG ref_ = 1;
};

// ---------------------------------------------------------------- helpers

double ComputeRmsStereo(const std::vector<float>& stereo) {
    if (stereo.empty()) return 0.0;
    double sum = 0.0;
    for (float v : stereo) sum += static_cast<double>(v) * v;
    return std::sqrt(sum / static_cast<double>(stereo.size()));
}

double ComputeRmsMono(const std::vector<float>& mono, double scale = 1.0) {
    if (mono.empty()) return 0.0;
    double sum = 0.0;
    for (float v : mono) {
        const double s = static_cast<double>(v) * scale;
        sum += s * s;
    }
    return std::sqrt(sum / static_cast<double>(mono.size()));
}

std::vector<float> ExtractLeft(const std::vector<float>& stereo, size_t startFrame = 0) {
    std::vector<float> out;
    for (size_t i = startFrame; i * 2 + 1 < stereo.size(); ++i) out.push_back(stereo[i * 2]);
    return out;
}

double EstimateFrequency(const std::vector<float>& mono, uint32_t sampleRate,
                         size_t startFrame = 0) {
    if (mono.size() <= startFrame + 1 || sampleRate == 0) return 0.0;
    int positiveCrossings = 0;
    for (size_t i = startFrame + 1; i < mono.size(); ++i) {
        if (mono[i - 1] < 0.0f && mono[i] >= 0.0f) ++positiveCrossings;
    }
    const double seconds = static_cast<double>(mono.size() - startFrame) / sampleRate;
    return seconds > 0.0 ? static_cast<double>(positiveCrossings) / seconds : 0.0;
}

// ---------------------------------------------------------------- tests: audio helpers

void TestAudioHelpers() {
    TestSection(L"Audio helpers");

    // Parse plain + extensible formats.
    {
        auto* f = FakeAudioMediaType::CreateFloat(48000, 2, true);
        PcmFormatInfo info{};
        CHECK(ParseWaveFormat(f->GetAudioFormat(), &info));
        CHECK(info.isFloat && info.channels == 2 && info.sampleRate == 48000 &&
              info.bitsPerSample == 32 && info.blockAlign == 8);
        f->Release();
    }
    {
        auto* f = FakeAudioMediaType::CreatePcm(24, 44100, 1);
        PcmFormatInfo info{};
        CHECK(ParseWaveFormat(f->GetAudioFormat(), &info));
        CHECK(!info.isFloat && info.bitsPerSample == 24 && info.blockAlign == 3);
        f->Release();
    }
    {
        auto* f = FakeAudioMediaType::CreateRaw(WAVE_FORMAT_ADPCM, 16000, 1, 4, 10);
        PcmFormatInfo info{};
        CHECK(!ParseWaveFormat(f->GetAudioFormat(), &info));
        f->Release();
    }

    // Sample round trips.
    const float values[] = {0.0f, 0.5f, -0.5f, 0.999f, -0.999f, 0.12345f};
    for (float v : values) {
        BYTE buf[4] = {};
        WriteSample(buf, 16, false, v);
        CHECK_NEAR(ReadSample(buf, 16, false), v, 0.0001);
        WriteSample(buf, 24, false, v);
        CHECK_NEAR(ReadSample(buf, 24, false), v, 0.000001);
        WriteSample(buf, 32, false, v);
        CHECK_NEAR(ReadSample(buf, 32, false), v, 0.000001);
        WriteSample(buf, 32, true, v);
        CHECK_NEAR(ReadSample(buf, 32, true), v, 0.0);
    }
    {
        BYTE buf[2] = {};
        WriteSample(buf, 16, false, 2.0f);
        CHECK_NEAR(ReadSample(buf, 16, false), 0.99997, 0.0001);  // clipped
    }

    // Direct path: 48k mono float -> canonical stereo duplicate.
    {
        auto* f = FakeAudioMediaType::CreateFloat(48000, 1, false);
        CanonicalConverter conv;
        CHECK(conv.Init(f->GetAudioFormat()));
        std::vector<float> in(100);
        for (int i = 0; i < 100; ++i) in[i] = 0.1f * i / 100.0f;
        std::vector<float> out;
        conv.Process(reinterpret_cast<const BYTE*>(in.data()), 100, false, out);
        CHECK(out.size() == 200);
        bool equal = true;
        for (int i = 0; i < 100; ++i) {
            equal = equal && std::fabs(out[i * 2] - in[i]) < 1e-9f &&
                    std::fabs(out[i * 2 + 1] - in[i]) < 1e-9f;
        }
        CHECK(equal);
        f->Release();
    }

    // 16k mono PCM16 sine -> 48k stereo float sine (3x length, frequency preserved).
    {
        auto* f = FakeAudioMediaType::CreatePcm(16, 16000, 1);
        CanonicalConverter conv;
        CHECK(conv.Init(f->GetAudioFormat()));
        const int inFrames = 1600;  // 100 ms
        std::vector<int16_t> pcm(inFrames);
        for (int i = 0; i < inFrames; ++i) {
            pcm[i] = static_cast<int16_t>(
                std::lrint(0.5 * 32767.0 * std::sin(2.0 * kPi * 440.0 * i / 16000.0)));
        }
        std::vector<float> out;
        conv.Process(reinterpret_cast<const BYTE*>(pcm.data()), inFrames, false, out);
        CHECK(out.size() / 2 == 4800);
        std::vector<float> left = ExtractLeft(out, 100);
        CHECK_NEAR(ComputeRmsStereo(left), 0.3536, 0.04);
        CHECK_NEAR(EstimateFrequency(left, 48000), 440.0, 30.0);
        bool monoDup = true;
        for (size_t i = 0; i < out.size() / 2; ++i) {
            monoDup = monoDup && out[i * 2] == out[i * 2 + 1];
        }
        CHECK(monoDup);
        f->Release();
    }

    // 96k stereo float -> 48k stereo float (half length).
    {
        auto* f = FakeAudioMediaType::CreateFloat(96000, 2, false);
        CanonicalConverter conv;
        CHECK(conv.Init(f->GetAudioFormat()));
        const int inFrames = 9600;  // 100 ms
        std::vector<float> in(static_cast<size_t>(inFrames) * 2);
        for (int i = 0; i < inFrames; ++i) {
            const float v = static_cast<float>(0.4 * std::sin(2.0 * kPi * 440.0 * i / 96000.0));
            in[i * 2] = v;
            in[i * 2 + 1] = v;
        }
        std::vector<float> out;
        conv.Process(reinterpret_cast<const BYTE*>(in.data()), inFrames, false, out);
        CHECK(std::abs(static_cast<long long>(out.size() / 2) - 4800) <= 2);
        std::vector<float> left = ExtractLeft(out, 100);
        CHECK_NEAR(ComputeRmsStereo(left), 0.2828, 0.04);
        CHECK_NEAR(EstimateFrequency(left, 48000), 440.0, 30.0);
        f->Release();
    }

    // 24-bit decode path.
    {
        auto* f = FakeAudioMediaType::CreatePcm(24, 48000, 1);
        CanonicalConverter conv;
        CHECK(conv.Init(f->GetAudioFormat()));
        BYTE frame[3] = {};
        // 0.25 in 24-bit signed = 0x200000
        frame[0] = 0x00;
        frame[1] = 0x00;
        frame[2] = 0x20;
        std::vector<float> out;
        conv.Process(frame, 1, false, out);
        CHECK(out.size() == 2);
        CHECK_NEAR(out[0], 0.25, 1e-6);
        f->Release();
    }
}

// ---------------------------------------------------------------- tests: ring buffer

void TestRingBuffer() {
    TestSection(L"Ring buffer");

    const std::wstring path = GetMicInjectDir() + L"\\selftest-ring.bin";
    DeleteIfExists(path);

    std::wstring err;
    RingSink sink(true);
    CHECK(sink.Open(&err, L"selftest-source", path));
    if (!sink.isOpen()) {
        LogLine(L"    detail: " + err);
        return;
    }
    RingHeader* h = sink.header();
    CHECK(h != nullptr);
    CHECK(LoadI64(&h->writePos) == 0);
    CHECK(LoadI32(&h->apoInstances) == 0);

    // Write more than one ring capacity and verify wrap-around contents.
    const uint32_t total = kRingFrames + 1000;
    std::vector<float> chunk(2 * 512);
    for (uint32_t done = 0; done < total;) {
        const uint32_t n = std::min<uint32_t>(512, total - done);
        for (uint32_t i = 0; i < n; ++i) {
            const float v = static_cast<float>(done + i);
            chunk[i * 2] = v;
            chunk[i * 2 + 1] = -v;
        }
        CHECK(sink.Write(chunk.data(), n));
        done += n;
    }
    CHECK(LoadI64(&h->writePos) == static_cast<int64_t>(total));
    CHECK(sink.framesWritten() == total);

    // Consumer view via separate mapping.
    RingMapping consumer;
    CHECK(consumer.OpenForConsumer(path));
    if (consumer.valid()) {
        const float* data = consumer.data();
        bool dataOk = true;
        for (uint32_t k = 0; k < 300; ++k) {
            const uint64_t frame = total - 1 - k;
            const uint32_t idx = static_cast<uint32_t>(frame & (kRingFrames - 1));
            dataOk = dataOk && data[idx * 2] == static_cast<float>(frame) &&
                     data[idx * 2 + 1] == -static_cast<float>(frame);
        }
        CHECK(dataOk);
        CHECK(LoadI64(&consumer.header()->writePos) == static_cast<int64_t>(total));
        CHECK(wcsncmp(consumer.header()->sourceName, L"selftest-source", 15) == 0);
    }
    const LONG genBefore = LoadI32(&h->generation);
    sink.Close();
    CHECK((LoadI32(&consumer.header()->producerFlags) & kProducerFlagActive) == 0);

    // Reopen without reset: write position continues monotonically.
    RingSink sink2(false);
    CHECK(sink2.Open(&err, L"selftest-source-2", path));
    if (sink2.isOpen()) {
        CHECK(LoadI32(&sink2.header()->generation) == genBefore + 1);
        CHECK(LoadI64(&sink2.header()->writePos) == static_cast<int64_t>(total));
        const float two[2] = {1.0f, 1.0f};
        CHECK(sink2.Write(two, 1));
        CHECK(LoadI64(&sink2.header()->writePos) == static_cast<int64_t>(total + 1));
        sink2.Close();
    }
    consumer.Close();
    DeleteIfExists(path);
}

// ---------------------------------------------------------------- tests: pipeline extension

class CollectSink final : public IAudioSink {
public:
    bool Write(const float* interleaved, uint32_t frames) override {
        std::lock_guard<std::mutex> lock(mutex_);
        data_.insert(data_.end(), interleaved, interleaved + static_cast<size_t>(frames) * 2);
        return true;
    }
    size_t frames() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return data_.size() / 2;
    }
    std::vector<float> data() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return data_;
    }

private:
    mutable std::mutex mutex_;
    std::vector<float> data_;
};

// Simulates a future async processor (e.g. ASR -> translation -> TTS): Push() only
// queues on the capture thread, output is emitted later in a burst from a worker.
class DelayedBurstProcessor final : public IAudioProcessor {
public:
    bool Start(const AudioFormat& format, IAudioSink* downstream, const ProcessorOptions& options,
               std::wstring* err) override {
        (void)format;
        (void)options;
        (void)err;
        downstream_ = downstream;
        return downstream_ != nullptr;
    }
    void Push(const float* interleaved, uint32_t frames, int64_t ptsFrames) override {
        (void)ptsFrames;
        std::lock_guard<std::mutex> lock(mutex_);
        queue_.insert(queue_.end(), interleaved,
                      interleaved + static_cast<size_t>(frames) * 2);
    }
    void Flush() override {
        worker_ = std::thread([this]() {
            std::this_thread::sleep_for(std::chrono::milliseconds(60));
            std::vector<float> data;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                data.swap(queue_);
            }
            if (downstream_ && !data.empty()) {
                downstream_->Write(data.data(), static_cast<uint32_t>(data.size() / 2));
            }
        });
    }
    void Stop() override {
        if (worker_.joinable()) worker_.join();
        downstream_ = nullptr;
    }

private:
    IAudioSink* downstream_ = nullptr;
    std::mutex mutex_;
    std::vector<float> queue_;
    std::thread worker_;
};

std::unique_ptr<IAudioProcessor> CreateDelayedBurstProcessor() {
    return std::make_unique<DelayedBurstProcessor>();
}

bool CollectSinkCheck(const CollectSink& sink, size_t frames, float value);

void TestPipelineExtension() {
    TestSection(L"Pipeline extension interface");

    RegisterBuiltinProcessors();
    RegisterProcessor(L"test-burst", &CreateDelayedBurstProcessor);

    std::wstring err;
    std::unique_ptr<IAudioProcessor> unknown = CreateProcessor(L"does-not-exist", &err);
    CHECK(unknown == nullptr);
    CHECK(!err.empty());

    // Built-in pass-through.
    {
        std::unique_ptr<IAudioProcessor> proc = CreateProcessor(L"none", &err);
        CHECK(proc != nullptr);
        CollectSink sink;
        AudioFormat fmt{};
        CHECK(proc->Start(fmt, &sink, ProcessorOptions{}, &err));
        std::vector<float> data(100 * 2, 0.125f);
        proc->Push(data.data(), 100, 0);
        CHECK(sink.frames() == 100);
        proc->Flush();
        proc->Stop();
        CHECK(CollectSinkCheck(sink, 100, 0.125f));
    }

    // Async burst processor: output only appears after Flush() worker completes.
    {
        std::unique_ptr<IAudioProcessor> proc = CreateProcessor(L"test-burst", &err);
        CHECK(proc != nullptr);
        CollectSink sink;
        AudioFormat fmt{};
        CHECK(proc->Start(fmt, &sink, ProcessorOptions{{L"k", L"v"}}, &err));
        std::vector<float> data(80 * 2, 0.25f);
        proc->Push(data.data(), 80, 0);
        CHECK(sink.frames() == 0);  // queued, not synchronous
        proc->Flush();
        proc->Stop();
        CHECK(CollectSinkCheck(sink, 80, 0.25f));
    }
}

bool CollectSinkCheck(const CollectSink& sink, size_t frames, float value) {
    if (sink.frames() != frames) return false;
    const std::vector<float> d = sink.data();
    for (float v : d) {
        if (std::fabs(v - value) > 1e-6f) return false;
    }
    return true;
}

// ---------------------------------------------------------------- tests: APO COM

struct ApoInstance {
    IUnknown* unk = nullptr;
    IAudioProcessingObject* apo = nullptr;
    IAudioProcessingObjectConfiguration* cfg = nullptr;
    IAudioProcessingObjectRT* rt = nullptr;

    void Release() {
        if (rt) {
            rt->Release();
            rt = nullptr;
        }
        if (cfg) {
            cfg->Release();
            cfg = nullptr;
        }
        if (apo) {
            apo->Release();
            apo = nullptr;
        }
        if (unk) {
            unk->Release();
            unk = nullptr;
        }
    }
    ~ApoInstance() { Release(); }
};

bool CreateApoInstance(IClassFactory* factory, ApoInstance* out) {
    IUnknown* unk = nullptr;
    HRESULT hr = factory->CreateInstance(nullptr, IID_IUnknown, reinterpret_cast<void**>(&unk));
    if (FAILED(hr) || !unk) return false;
    out->unk = unk;
    hr = unk->QueryInterface(__uuidof(IAudioProcessingObject),
                             reinterpret_cast<void**>(&out->apo));
    if (FAILED(hr) || !out->apo) return false;
    hr = unk->QueryInterface(__uuidof(IAudioProcessingObjectConfiguration),
                             reinterpret_cast<void**>(&out->cfg));
    if (FAILED(hr) || !out->cfg) return false;
    hr = unk->QueryInterface(__uuidof(IAudioProcessingObjectRT),
                             reinterpret_cast<void**>(&out->rt));
    if (FAILED(hr) || !out->rt) return false;
    return true;
}

HRESULT InitApo(IAudioProcessingObject* apo) {
    APOInitBaseStruct init{};
    init.cbSize = sizeof(init);
    init.clsid = kApoClsid;
    return apo->Initialize(sizeof(init), reinterpret_cast<BYTE*>(&init));
}

HRESULT LockApo(IAudioProcessingObjectConfiguration* cfg, IAudioMediaType* fmt,
                uint32_t maxFrames = 2048) {
    APO_CONNECTION_DESCRIPTOR inDesc{};
    inDesc.Type = APO_CONNECTION_BUFFER_TYPE_ALLOCATED;
    inDesc.u32MaxFrameCount = maxFrames;
    inDesc.pFormat = fmt;
    inDesc.u32Signature = APO_CONNECTION_DESCRIPTOR_SIGNATURE;
    APO_CONNECTION_DESCRIPTOR outDesc = inDesc;
    APO_CONNECTION_DESCRIPTOR* ins[1] = {&inDesc};
    APO_CONNECTION_DESCRIPTOR* outs[1] = {&outDesc};
    return cfg->LockForProcess(1, ins, 1, outs);
}

UINT32 RunApoProcessRaw(IAudioProcessingObjectRT* rt, const BYTE* inBuf, BYTE* outBuf,
                        uint32_t frames) {
    APO_CONNECTION_PROPERTY inProp{};
    inProp.pBuffer = reinterpret_cast<UINT_PTR>(inBuf);
    inProp.u32ValidFrameCount = frames;
    inProp.u32BufferFlags = BUFFER_VALID;
    inProp.u32Signature = APO_CONNECTION_PROPERTY_SIGNATURE;
    APO_CONNECTION_PROPERTY outProp{};
    outProp.pBuffer = reinterpret_cast<UINT_PTR>(outBuf);
    outProp.u32ValidFrameCount = 0;
    outProp.u32BufferFlags = BUFFER_INVALID;
    outProp.u32Signature = APO_CONNECTION_PROPERTY_SIGNATURE;
    APO_CONNECTION_PROPERTY* ins[1] = {&inProp};
    APO_CONNECTION_PROPERTY* outs[1] = {&outProp};
    rt->APOProcess(1, ins, 1, outs);
    return outProp.u32ValidFrameCount;
}

// Sine generator writing canonical 48k stereo frames into the ring.
struct SineFeed {
    RingSink* ring = nullptr;
    uint64_t index = 0;
    double freq = 440.0;
    float amplitude = 0.5f;

    void Write(uint32_t frames) {
        std::vector<float> buf(static_cast<size_t>(frames) * 2);
        for (uint32_t i = 0; i < frames; ++i) {
            const double t = static_cast<double>(index + i) / kCanonicalRate;
            const float v = static_cast<float>(amplitude * std::sin(2.0 * kPi * freq * t));
            buf[i * 2] = v;
            buf[i * 2 + 1] = v;
        }
        index += frames;
        ring->Write(buf.data(), frames);
    }
};

class MockAggregateOuter final : public IUnknown {
public:
    STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        *ppv = nullptr;
        if (IsEqualIID(riid, IID_IUnknown)) {
            *ppv = static_cast<IUnknown*>(this);
            AddRef();
            return S_OK;
        }
        if (inner_) return inner_->QueryInterface(riid, ppv);
        return E_NOINTERFACE;
    }
    STDMETHODIMP_(ULONG) AddRef() override {
        InterlockedIncrement(&outerAddRefs_);
        return static_cast<ULONG>(InterlockedIncrement(&refs_));
    }
    STDMETHODIMP_(ULONG) Release() override {
        const LONG r = InterlockedDecrement(&refs_);
        if (r == 0) {
            delete this;
            return 0;
        }
        return static_cast<ULONG>(r);
    }

    IUnknown* inner_ = nullptr;
    LONG refs_ = 1;
    LONG outerAddRefs_ = 0;
};

void TestApoAggregation(IClassFactory* factory) {
    TestSection(L"APO COM aggregation (audiodg create path)");

    auto* outer = new MockAggregateOuter();
    IUnknown* inner = nullptr;
    const HRESULT hr = factory->CreateInstance(outer, IID_IUnknown,
                                               reinterpret_cast<void**>(&inner));
    CHECK(SUCCEEDED(hr) && inner != nullptr);
    if (!inner) {
        outer->Release();
        return;
    }
    outer->inner_ = inner;

    // The aggregated object's non-delegating IUnknown identity is the inner unknown itself.
    IUnknown* innerId = nullptr;
    CHECK(SUCCEEDED(inner->QueryInterface(IID_IUnknown, reinterpret_cast<void**>(&innerId))) &&
          innerId == inner);
    if (innerId) innerId->Release();

    // Interface AddRef/Release on the inner object must go through the controlling outer.
    const LONG outerRefsBefore = outer->refs_;
    IAudioProcessingObject* apo = nullptr;
    CHECK(SUCCEEDED(inner->QueryInterface(__uuidof(IAudioProcessingObject),
                                           reinterpret_cast<void**>(&apo))) &&
          apo != nullptr);
    CHECK(outer->refs_ == outerRefsBefore + 1);
    CHECK(outer->outerAddRefs_ > 0);
    if (apo) apo->Release();
    CHECK(outer->refs_ == outerRefsBefore);

    // The outer's QueryInterface forwards to the inner non-delegating QI.
    IAudioProcessingObjectRT* rt = nullptr;
    CHECK(SUCCEEDED(outer->QueryInterface(__uuidof(IAudioProcessingObjectRT),
                                           reinterpret_cast<void**>(&rt))) &&
          rt != nullptr);
    if (rt) rt->Release();

    void* nonIUnknown = reinterpret_cast<void*>(static_cast<uintptr_t>(1));
    CHECK(factory->CreateInstance(outer, __uuidof(IAudioProcessingObject), &nonIUnknown) ==
              CLASS_E_NOAGGREGATION &&
          nonIUnknown == nullptr);

    // Releasing the non-delegating identity destroys the inner object.
    inner->Release();
    CHECK(outer->refs_ == outerRefsBefore);
    outer->inner_ = nullptr;
    outer->Release();
}

void TestApoComBasics(IClassFactory* factory) {
    TestSection(L"APO COM basics / format negotiation");

    ApoInstance inst;
    CHECK(CreateApoInstance(factory, &inst));
    if (!inst.unk) return;

    // QI coverage.
    void* p = nullptr;
    CHECK(SUCCEEDED(inst.unk->QueryInterface(__uuidof(IAudioSystemEffects), &p)) && p);
    if (p) static_cast<IUnknown*>(p)->Release();
    p = nullptr;
    CHECK(SUCCEEDED(inst.unk->QueryInterface(__uuidof(IAudioSystemEffects2), &p)) && p);
    if (p) static_cast<IUnknown*>(p)->Release();
    p = nullptr;
    GUID bogus = {0x12345678, 0x1234, 0x1234, {1, 2, 3, 4, 5, 6, 7, 8}};
    CHECK(inst.unk->QueryInterface(bogus, &p) == E_NOINTERFACE && p == nullptr);

    APO_REG_PROPERTIES* props = nullptr;
    CHECK(SUCCEEDED(inst.apo->GetRegistrationProperties(&props)) && props != nullptr);
    if (props) {
        CHECK(IsEqualGUID(props->clsid, kApoClsid));
        CHECK(props->Flags == APO_FLAG_DEFAULT);
        CHECK(props->u32MinInputConnections == 1 && props->u32MaxInputConnections == 1);
        CHECK(props->u32MinOutputConnections == 1 && props->u32MaxOutputConnections == 1);
        CHECK(props->u32NumAPOInterfaces == 1);
        CHECK(IsEqualIID(props->iidAPOInterfaceList[0], __uuidof(IAudioProcessingObject)));
        CHECK(wcscmp(props->szFriendlyName, kApoFriendlyName) == 0);
        CoTaskMemFree(props);
    }

    HNSTIME latency = 123;
    CHECK(SUCCEEDED(inst.apo->GetLatency(&latency)) && latency == 0);
    UINT32 channels = 0;
    CHECK(SUCCEEDED(inst.apo->GetInputChannelCount(&channels)) && channels == 2);

    // Lock before initialize must fail.
    {
        auto* fmt = FakeAudioMediaType::CreateFloat(48000, 2, false);
        CHECK(LockApo(inst.cfg, fmt) == APOERR_NOT_INITIALIZED);
        fmt->Release();
    }

    CHECK(InitApo(inst.apo) == S_OK);
    CHECK(InitApo(inst.apo) == APOERR_ALREADY_INITIALIZED);

    // Format negotiation.
    {
        auto* float48 = FakeAudioMediaType::CreateFloat(48000, 2, true);
        IAudioMediaType* supported = nullptr;
        CHECK(inst.apo->IsInputFormatSupported(nullptr, float48, &supported) == S_OK &&
              supported == float48);
        if (supported) supported->Release();
        supported = nullptr;
        CHECK(inst.apo->IsOutputFormatSupported(nullptr, float48, &supported) == S_OK &&
              supported == float48);
        if (supported) supported->Release();

        auto* pcm16 = FakeAudioMediaType::CreatePcm(16, 16000, 1);
        supported = nullptr;
        CHECK(inst.apo->IsInputFormatSupported(nullptr, pcm16, &supported) == S_OK &&
              supported == pcm16);
        if (supported) supported->Release();

        auto* bad = FakeAudioMediaType::CreateRaw(WAVE_FORMAT_ADPCM, 16000, 1, 4, 10);
        supported = reinterpret_cast<IAudioMediaType*>(static_cast<uintptr_t>(1));
        CHECK(inst.apo->IsInputFormatSupported(nullptr, bad, &supported) ==
              APOERR_FORMAT_NOT_SUPPORTED);
        CHECK(supported == nullptr);
        supported = nullptr;
        CHECK(inst.apo->IsOutputFormatSupported(nullptr, bad, &supported) ==
              APOERR_FORMAT_NOT_SUPPORTED);
        supported = nullptr;
        CHECK(inst.apo->IsInputFormatSupported(nullptr, nullptr, &supported) == S_OK &&
              supported == nullptr);
        bad->Release();
        pcm16->Release();
        float48->Release();
    }

    // Invalid connection counts.
    {
        auto* fmt = FakeAudioMediaType::CreateFloat(48000, 2, false);
        APO_CONNECTION_DESCRIPTOR d{};
        d.pFormat = fmt;
        APO_CONNECTION_DESCRIPTOR* ins[2] = {&d, &d};
        APO_CONNECTION_DESCRIPTOR* outs[1] = {&d};
        CHECK(inst.cfg->LockForProcess(2, ins, 1, outs) == APOERR_NUM_CONNECTIONS_INVALID);
        fmt->Release();
    }

    // Discovery-only initialization on a fresh instance must not break later real init.
    {
        ApoInstance disc;
        CHECK(CreateApoInstance(factory, &disc));
        if (disc.apo) {
            APOInitSystemEffects2 init{};
            std::memset(&init, 0, sizeof(init));
            init.APOInit.cbSize = sizeof(APOInitSystemEffects2);
            init.APOInit.clsid = kApoClsid;
            init.InitializeForDiscoveryOnly = TRUE;
            CHECK(disc.apo->Initialize(sizeof(init), reinterpret_cast<BYTE*>(&init)) == S_OK);
            CHECK(InitApo(disc.apo) == S_OK);
        }
    }

    // Unlock without lock is benign.
    CHECK(inst.cfg->UnlockForProcess() == S_OK);
}

void TestApoInjectionFloat48(IClassFactory* factory) {
    TestSection(L"APO injection: float32 48k stereo + underrun + stale passthrough");

    const std::wstring ringPath = GetRingPath();
    DeleteIfExists(ringPath);

    std::wstring err;
    RingSink ring(true);
    CHECK(ring.Open(&err, L"selftest"));
    if (!ring.isOpen()) {
        LogLine(L"    detail: " + err);
        return;
    }
    RingHeader* h = ring.header();
    SineFeed feed;
    feed.ring = &ring;

    ApoInstance inst;
    CHECK(CreateApoInstance(factory, &inst));
    auto* floatFmt = FakeAudioMediaType::CreateFloat(48000, 2, false);
    CHECK(inst.apo && InitApo(inst.apo) == S_OK);
    CHECK(inst.cfg && LockApo(inst.cfg, floatFmt) == S_OK);
    CHECK(LoadI32(&h->apoInstances) == 1);

    const uint32_t kFrames = 480;  // 10 ms
    std::vector<float> inBuf(kFrames * 2);
    std::vector<float> outBuf(kFrames * 2);
    std::fill(inBuf.begin(), inBuf.end(), 0.25f);
    std::fill(outBuf.begin(), outBuf.end(), -1.0f);

    feed.Write(kTargetLatencyFrames + kFrames * 8);
    std::vector<float> collected;
    bool allValid = true;
    for (int call = 0; call < 12; ++call) {
        feed.Write(kFrames);
        const UINT32 valid = RunApoProcessRaw(
            inst.rt, reinterpret_cast<const BYTE*>(inBuf.data()),
            reinterpret_cast<BYTE*>(outBuf.data()), kFrames);
        allValid = allValid && valid == kFrames;
        collected.insert(collected.end(), outBuf.begin(), outBuf.end());
    }
    CHECK(allValid);
    {
        const double rms = ComputeRmsStereo(collected);
        CHECK(rms > 0.32 && rms < 0.39);
        const std::vector<float> left = ExtractLeft(collected);
        CHECK_NEAR(EstimateFrequency(left, 48000), 440.0, 25.0);
        double sentinelDiff = 0.0;
        for (float v : collected) sentinelDiff = std::max(sentinelDiff, std::fabs(v - 0.25));
        CHECK(sentinelDiff > 0.1);  // input sentinel was not passed through
        CHECK(LoadI32(&h->apoState) == kApoStateInjecting);
        CHECK(LoadI64(&h->apoConsumedFrames) > 0);
        CHECK(LoadI64(&h->apoUnderruns) == 0);
    }

    // Underrun: producer still "online" (fresh heartbeat) but no new frames -> silence.
    std::fill(outBuf.begin(), outBuf.end(), -1.0f);
    for (int call = 0; call < 6; ++call) {
        StoreI64(&h->heartbeatMs, static_cast<int64_t>(GetTickCount64()));
        RunApoProcessRaw(inst.rt, reinterpret_cast<const BYTE*>(inBuf.data()),
                         reinterpret_cast<BYTE*>(outBuf.data()), kFrames);
    }
    {
        const double rms = ComputeRmsStereo(outBuf);
        CHECK(rms < 1e-6);  // silence, not target mic input
        CHECK(LoadI32(&h->apoState) == kApoStateUnderrun);
        CHECK(LoadI64(&h->apoUnderruns) >= 1);
    }

    // Resume producing: injection recovers.
    feed.Write(kTargetLatencyFrames + kFrames * 2);
    std::vector<float> resumed;
    for (int call = 0; call < 3; ++call) {
        feed.Write(kFrames);
        RunApoProcessRaw(inst.rt, reinterpret_cast<const BYTE*>(inBuf.data()),
                         reinterpret_cast<BYTE*>(outBuf.data()), kFrames);
        resumed.insert(resumed.end(), outBuf.begin(), outBuf.end());
    }
    CHECK(ComputeRmsStereo(resumed) > 0.32 && ComputeRmsStereo(resumed) < 0.39);
    CHECK(LoadI32(&h->apoState) == kApoStateInjecting);

    // Stale producer -> transparent passthrough of the original target mic input.
    {
        StoreI64(&h->heartbeatMs, static_cast<int64_t>(GetTickCount64()) - 5000);
        InterlockedAnd(&h->producerFlags, ~kProducerFlagActive);
        std::fill(outBuf.begin(), outBuf.end(), -1.0f);
        const UINT32 valid = RunApoProcessRaw(
            inst.rt, reinterpret_cast<const BYTE*>(inBuf.data()),
            reinterpret_cast<BYTE*>(outBuf.data()), kFrames);
        CHECK(valid == kFrames);
        bool passthroughExact = true;
        for (float v : outBuf) passthroughExact = passthroughExact && v == 0.25f;
        CHECK(passthroughExact);
        CHECK(LoadI32(&h->apoState) == kApoStateWaiting);
    }

    // Producer back online -> injection again.
    {
        InterlockedOr(&h->producerFlags, kProducerFlagActive);
        feed.Write(kTargetLatencyFrames + kFrames * 2);
        feed.Write(kFrames);
        RunApoProcessRaw(inst.rt, reinterpret_cast<const BYTE*>(inBuf.data()),
                         reinterpret_cast<BYTE*>(outBuf.data()), kFrames);
        CHECK(ComputeRmsStereo(outBuf) > 0.32 && ComputeRmsStereo(outBuf) < 0.39);
        CHECK(LoadI32(&h->apoState) == kApoStateInjecting);
    }

    inst.Release();
    CHECK(LoadI32(&h->apoInstances) == 0);
    floatFmt->Release();
    ring.Close();
    DeleteIfExists(ringPath);
}

void TestApoInjectionPcm16_16k(IClassFactory* factory) {
    TestSection(L"APO injection: PCM16 16k mono output (resample + channel map)");

    std::wstring err;
    RingSink ring(false);
    CHECK(ring.Open(&err, L"selftest"));
    if (!ring.isOpen()) return;
    SineFeed feed;
    feed.ring = &ring;

    ApoInstance inst;
    CHECK(CreateApoInstance(factory, &inst));
    auto* pcm16 = FakeAudioMediaType::CreatePcm(16, 16000, 1);
    CHECK(inst.apo && InitApo(inst.apo) == S_OK);
    CHECK(inst.cfg && LockApo(inst.cfg, pcm16) == S_OK);

    const uint32_t kOutFrames = 160;  // 10 ms @ 16 kHz
    std::vector<int16_t> inPcm(kOutFrames, 0);
    std::vector<int16_t> outPcm(kOutFrames, 0);
    const std::vector<float> inFloat(kOutFrames, 0.25f);
    (void)inFloat;

    feed.Write(kTargetLatencyFrames + 480 * 6);
    std::vector<float> outMono;
    bool allValid = true;
    for (int call = 0; call < 12; ++call) {
        feed.Write(480);
        const UINT32 valid = RunApoProcessRaw(
            inst.rt, reinterpret_cast<const BYTE*>(inPcm.data()),
            reinterpret_cast<BYTE*>(outPcm.data()), kOutFrames);
        allValid = allValid && valid == kOutFrames;
        for (int16_t s : outPcm) outMono.push_back(static_cast<float>(s) / 32768.0f);
    }
    CHECK(allValid);
    const std::vector<float> tail(outMono.begin() + 160, outMono.end());
    const double rms = ComputeRmsMono(tail);
    CHECK(rms > 0.31 && rms < 0.40);
    const double freq = EstimateFrequency(outMono, 16000, 160);
    CHECK_NEAR(freq, 440.0, 30.0);

    inst.Release();
    pcm16->Release();
    ring.Close();
}

void TestApoInjectionFloat44k(IClassFactory* factory) {
    TestSection(L"APO injection: float32 44.1k stereo output (runtime resample)");

    std::wstring err;
    RingSink ring(false);
    CHECK(ring.Open(&err, L"selftest"));
    if (!ring.isOpen()) return;
    SineFeed feed;
    feed.ring = &ring;
    feed.freq = 1000.0;

    ApoInstance inst;
    CHECK(CreateApoInstance(factory, &inst));
    auto* fmt = FakeAudioMediaType::CreateFloat(44100, 2, false);
    CHECK(inst.apo && InitApo(inst.apo) == S_OK);
    CHECK(inst.cfg && LockApo(inst.cfg, fmt) == S_OK);

    const uint32_t kOutFrames = 441;  // 10 ms @ 44.1 kHz
    std::vector<float> inBuf(kOutFrames * 2, 0.25f);
    std::vector<float> outBuf(kOutFrames * 2, 0.0f);

    feed.Write(kTargetLatencyFrames + 480 * 8);
    std::vector<float> collected;
    bool allValid = true;
    for (int call = 0; call < 15; ++call) {
        feed.Write(480);
        const UINT32 valid = RunApoProcessRaw(
            inst.rt, reinterpret_cast<const BYTE*>(inBuf.data()),
            reinterpret_cast<BYTE*>(outBuf.data()), kOutFrames);
        allValid = allValid && valid == kOutFrames;
        collected.insert(collected.end(), outBuf.begin(), outBuf.end());
    }
    CHECK(allValid);
    const double rms = ComputeRmsStereo(collected);
    CHECK(rms > 0.32 && rms < 0.39);
    const std::vector<float> left = ExtractLeft(collected);
    CHECK_NEAR(EstimateFrequency(left, 44100), 1000.0, 40.0);
    CHECK(LoadI32(&ring.header()->apoState) == kApoStateInjecting);

    inst.Release();
    fmt->Release();
    ring.Close();
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
    SetConsoleOutputCP(CP_UTF8);

    std::wstring dllPath;
    if (argc > 1 && argv[1][0]) {
        dllPath = argv[1];
    } else {
        dllPath = ExeDir() + L"MicInjectApo.dll";
    }

    HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    if (FAILED(hr)) {
        LogLine(L"CoInitializeEx failed");
        return 2;
    }

    LogLine(L"MicInjectSelfTest");
    LogLine(L"APO DLL: " + dllPath);

    TestAudioHelpers();
    TestRingBuffer();
    TestPipelineExtension();

    TestSection(L"Load APO DLL");
    HMODULE dll = LoadLibraryW(dllPath.c_str());
    CHECK(dll != nullptr);
    if (!dll) {
        LogLine(L"    LoadLibrary failed, error " + std::to_wstring(GetLastError()));
    } else {
        using DllGetClassObjectFn = HRESULT(STDAPICALLTYPE*)(REFCLSID, REFIID, void**);
        auto getClassObject = reinterpret_cast<DllGetClassObjectFn>(
            reinterpret_cast<void*>(GetProcAddress(dll, "DllGetClassObject")));
        CHECK(getClassObject != nullptr);
        IClassFactory* factory = nullptr;
        if (getClassObject) {
            const HRESULT hrc = getClassObject(kApoClsid, IID_IClassFactory,
                                               reinterpret_cast<void**>(&factory));
            CHECK(SUCCEEDED(hrc) && factory != nullptr);
        }
        if (factory) {
            IClassFactory* badFactory = reinterpret_cast<IClassFactory*>(static_cast<uintptr_t>(1));
            GUID bogusClsid = {0x11111111, 0x2222, 0x3333, {4, 5, 6, 7, 8, 9, 10, 11}};
            CHECK(getClassObject(bogusClsid, IID_IClassFactory,
                                 reinterpret_cast<void**>(&badFactory)) ==
                      CLASS_E_CLASSNOTAVAILABLE &&
                  badFactory == nullptr);

            TestApoComBasics(factory);
            TestApoAggregation(factory);
            TestApoInjectionFloat48(factory);
            TestApoInjectionPcm16_16k(factory);
            TestApoInjectionFloat44k(factory);

            factory->Release();
        }

        // Clean up real ring file created by the APO tests.
        DeleteIfExists(GetRingPath());
        using DllCanUnloadNowFn = HRESULT(STDAPICALLTYPE*)();
        auto canUnload = reinterpret_cast<DllCanUnloadNowFn>(
            reinterpret_cast<void*>(GetProcAddress(dll, "DllCanUnloadNow")));
        if (canUnload) CHECK(canUnload() == S_OK);
        FreeLibrary(dll);
    }

    CoUninitialize();

    LogLine(L"");
    wchar_t summary[128];
    swprintf_s(summary, L"Checks: %d, Failures: %d", g_checks, g_failures);
    LogLine(summary);
    return g_failures == 0 ? 0 : 1;
}
