#pragma once

#include <windows.h>
#include <aclapi.h>
#include <sddl.h>

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>

// Shared-memory ring buffer protocol between MicInjector.exe (producer)
// and MicInjectApo.dll (consumer loaded inside audiodg.exe).

namespace micinject {

inline constexpr uint32_t kRingMagic = 0x5243494Du;  // 'MICR'
inline constexpr uint32_t kRingVersion = 1;
inline constexpr uint32_t kRingSampleRate = 48000;
inline constexpr uint32_t kRingChannels = 2;
inline constexpr uint32_t kRingFrames = 32768;  // ~0.68 s of canonical frames
inline constexpr uint32_t kHeaderBytes = 4096;
inline constexpr uint32_t kMaxBacklogFrames = 24000;     // ~0.5 s before consumer catches up
inline constexpr uint32_t kTargetLatencyFrames = 1440;   // ~30 ms jitter cushion on (re)start
inline constexpr DWORD kHeartbeatTimeoutMs = 500;
inline constexpr DWORD kHeartbeatIntervalMs = 100;

inline constexpr LONG kProducerFlagActive = 0x1;

// Fixed project GUID: {8F3A6C21-5B47-4D9E-A21C-7D640E9B3F51}
inline constexpr GUID kApoClsid = {
    0x8f3a6c21, 0x5b47, 0x4d9e, {0xa2, 0x1c, 0x7d, 0x64, 0x0e, 0x9b, 0x3f, 0x51}};
inline constexpr wchar_t kApoClsidString[] = L"{8F3A6C21-5B47-4D9E-A21C-7D640E9B3F51}";
inline constexpr wchar_t kApoFriendlyName[] = L"MicInject Capture APO";

enum ApoInjectState : int32_t {
    kApoStateNoInstance = 0,  // no locked APO instance
    kApoStateWaiting = 1,     // locked, ring missing or producer offline -> passthrough
    kApoStateInjecting = 2,   // injected frames from ring
    kApoStateUnderrun = 3,    // producer online but no frames available -> silence
    kApoStateError = 4,
};

struct RingHeader {
    uint32_t magic;
    uint32_t version;
    uint32_t headerBytes;
    uint32_t ringFrames;
    uint32_t sampleRate;
    uint32_t channels;
    volatile LONG producerFlags;
    volatile LONG generation;
    volatile LONG64 writePos;          // total canonical frames written (monotonic)
    volatile LONG64 heartbeatMs;       // GetTickCount64 of last producer activity
    wchar_t sourceName[64];
    // Diagnostics written by APO instances.
    volatile LONG apoInstances;
    volatile LONG apoState;
    volatile LONG64 apoHeartbeatMs;
    volatile LONG64 apoConsumedFrames;
    volatile LONG64 apoUnderruns;
    volatile LONG64 reserved64[3];
};
static_assert(sizeof(RingHeader) <= kHeaderBytes, "RingHeader must fit in header area");
static_assert(offsetof(RingHeader, writePos) % 8 == 0, "writePos must be 8-byte aligned");
static_assert(offsetof(RingHeader, apoUnderruns) % 8 == 0, "apoUnderruns must be 8-byte aligned");

inline constexpr uint64_t RingTotalBytes() {
    return static_cast<uint64_t>(kHeaderBytes) +
           static_cast<uint64_t>(kRingFrames) * kRingChannels * sizeof(float);
}

inline int64_t LoadI64(volatile LONG64* p) {
    return static_cast<int64_t>(InterlockedCompareExchange64(p, 0, 0));
}
inline void StoreI64(volatile LONG64* p, int64_t v) {
    InterlockedExchange64(p, static_cast<LONG64>(v));
}
inline int32_t LoadI32(volatile LONG* p) {
    return static_cast<int32_t>(InterlockedCompareExchange(p, 0, 0));
}
inline void StoreI32(volatile LONG* p, int32_t v) {
    InterlockedExchange(p, static_cast<LONG>(v));
}

inline std::wstring GetMicInjectDir() {
    wchar_t buf[MAX_PATH] = {};
    DWORD n = GetEnvironmentVariableW(L"ProgramData", buf, MAX_PATH);
    std::wstring dir = (n > 0 && n < MAX_PATH) ? buf : L"C:\\ProgramData";
    while (!dir.empty() && dir.back() == L'\\') dir.pop_back();
    dir += L"\\MicInject";
    return dir;
}
inline std::wstring GetRingPath() { return GetMicInjectDir() + L"\\ring.bin"; }
inline std::wstring GetApoLogPath() { return GetMicInjectDir() + L"\\apo.log"; }

inline std::wstring FormatWinError(DWORD code) {
    wchar_t* msg = nullptr;
    DWORD n = FormatMessageW(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM |
                                 FORMAT_MESSAGE_IGNORE_INSERTS,
                             nullptr, code, 0, reinterpret_cast<wchar_t*>(&msg), 0, nullptr);
    std::wstring s;
    if (n && msg) {
        s.assign(msg, n);
        while (!s.empty() && (s.back() == L'\r' || s.back() == L'\n' || s.back() == L' ')) s.pop_back();
    } else {
        wchar_t tmp[32];
        swprintf_s(tmp, L"error %lu", code);
        s = tmp;
    }
    if (msg) LocalFree(msg);
    return s;
}

inline void SetWinError(std::wstring* err, const wchar_t* what, const std::wstring& path, DWORD code) {
    if (!err) return;
    *err = std::wstring(what) + L" '" + path + L"' failed: " + FormatWinError(code) +
           L" (code " + std::to_wstring(code) + L")";
}

// Creates the shared directory with a DACL that lets LOCAL SERVICE (audiodg) and
// interactive users read/write the mapping file.
inline bool EnsureRingDirectory(std::wstring* err) {
    const std::wstring dir = GetMicInjectDir();
    const wchar_t* sddl =
        L"D:P(A;OICI;FA;;;SY)(A;OICI;FA;;;BA)(A;OICI;FA;;;LS)(A;OICI;FA;;;IU)";
    PSECURITY_DESCRIPTOR sd = nullptr;
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(sddl, SDDL_REVISION_1, &sd, nullptr)) {
        if (err) *err = L"ConvertStringSecurityDescriptorW failed: " + FormatWinError(GetLastError());
        return false;
    }
    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.lpSecurityDescriptor = sd;
    sa.bInheritHandle = FALSE;
    BOOL ok = CreateDirectoryW(dir.c_str(), &sa);
    DWORD e = GetLastError();
    LocalFree(sd);
    if (!ok && e != ERROR_ALREADY_EXISTS) {
        SetWinError(err, L"CreateDirectoryW", dir, e);
        return false;
    }
    if (!ok) {
        // Directory already exists; make sure the ACL grants the required access
        // (best effort - requires ownership or WRITE_DAC, otherwise ignored).
        PSECURITY_DESCRIPTOR sd2 = nullptr;
        if (ConvertStringSecurityDescriptorToSecurityDescriptorW(sddl, SDDL_REVISION_1, &sd2,
                                                                nullptr)) {
            BOOL present = FALSE, defaulted = FALSE;
            PACL dacl = nullptr;
            if (GetSecurityDescriptorDacl(sd2, &present, &dacl, &defaulted) && present) {
                SetNamedSecurityInfoW(const_cast<LPWSTR>(dir.c_str()), SE_FILE_OBJECT,
                                      DACL_SECURITY_INFORMATION | PROTECTED_DACL_SECURITY_INFORMATION,
                                      nullptr, nullptr, dacl, nullptr);
            }
            LocalFree(sd2);
        }
    }
    return true;
}

// File-backed shared mapping. A file (instead of a session-local named section) is
// used so that audiodg.exe in session 0 can open the same buffer by path.
class RingMapping {
public:
    RingMapping() = default;
    ~RingMapping() { Close(); }
    RingMapping(const RingMapping&) = delete;
    RingMapping& operator=(const RingMapping&) = delete;

    bool OpenForProducer(std::wstring* err, const std::wstring& sourceName, bool resetHeader,
                         const std::wstring& pathOverride = L"") {
        Close();
        const std::wstring path = pathOverride.empty() ? GetRingPath() : pathOverride;
        if (!EnsureRingDirectory(err)) return false;

        file_ = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE,
                            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                            OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (file_ == INVALID_HANDLE_VALUE) {
            SetWinError(err, L"CreateFileW", path, GetLastError());
            return false;
        }
        const uint64_t total = RingTotalBytes();
        LARGE_INTEGER sz{};
        if (!GetFileSizeEx(file_, &sz)) {
            DWORD e = GetLastError();
            Close();
            SetWinError(err, L"GetFileSizeEx", path, e);
            return false;
        }
        if (static_cast<uint64_t>(sz.QuadPart) < total) {
            LARGE_INTEGER newSize{};
            newSize.QuadPart = static_cast<LONGLONG>(total);
            if (!SetFilePointerEx(file_, newSize, nullptr, FILE_BEGIN) || !SetEndOfFile(file_)) {
                DWORD e = GetLastError();
                Close();
                SetWinError(err, L"SetEndOfFile", path, e);
                return false;
            }
        }
        if (!MapView(total, err, path)) return false;

        const bool valid = header_->magic == kRingMagic && header_->version == kRingVersion &&
                           header_->headerBytes == kHeaderBytes &&
                           header_->ringFrames == kRingFrames &&
                           header_->sampleRate == kRingSampleRate &&
                           header_->channels == kRingChannels;
        if (!valid || resetHeader) {
            InitializeHeader(sourceName);
        } else {
            wcsncpy_s(header_->sourceName, sourceName.c_str(), _TRUNCATE);
            InterlockedIncrement(&header_->generation);
        }
        return true;
    }

    // Consumer side: open existing mapping only. Never creates the file.
    bool OpenForConsumer(const std::wstring& pathOverride = L"") {
        Close();
        const std::wstring path = pathOverride.empty() ? GetRingPath() : pathOverride;
        file_ = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE,
                            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                            OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (file_ == INVALID_HANDLE_VALUE) return false;
        const uint64_t total = RingTotalBytes();
        LARGE_INTEGER sz{};
        if (!GetFileSizeEx(file_, &sz) || static_cast<uint64_t>(sz.QuadPart) < total) {
            Close();
            return false;
        }
        if (!MapView(total, nullptr, path)) return false;
        if (header_->magic != kRingMagic || header_->version != kRingVersion ||
            header_->headerBytes != kHeaderBytes || header_->ringFrames != kRingFrames ||
            header_->sampleRate != kRingSampleRate || header_->channels != kRingChannels) {
            Close();
            return false;
        }
        return true;
    }

    void Close() {
        if (view_) {
            UnmapViewOfFile(view_);
            view_ = nullptr;
        }
        if (mapping_) {
            CloseHandle(mapping_);
            mapping_ = nullptr;
        }
        if (file_ != INVALID_HANDLE_VALUE) {
            CloseHandle(file_);
            file_ = INVALID_HANDLE_VALUE;
        }
        header_ = nullptr;
        data_ = nullptr;
    }

    bool valid() const { return header_ != nullptr; }
    RingHeader* header() const { return header_; }
    float* data() const { return data_; }

private:
    bool MapView(uint64_t total, std::wstring* err, const std::wstring& path) {
        mapping_ = CreateFileMappingW(file_, nullptr, PAGE_READWRITE, 0, static_cast<DWORD>(total),
                                      nullptr);
        if (!mapping_) {
            DWORD e = GetLastError();
            Close();
            SetWinError(err, L"CreateFileMappingW", path, e);
            return false;
        }
        view_ = MapViewOfFile(mapping_, FILE_MAP_ALL_ACCESS, 0, 0, static_cast<SIZE_T>(total));
        if (!view_) {
            DWORD e = GetLastError();
            Close();
            SetWinError(err, L"MapViewOfFile", path, e);
            return false;
        }
        header_ = reinterpret_cast<RingHeader*>(view_);
        data_ = reinterpret_cast<float*>(reinterpret_cast<BYTE*>(view_) + kHeaderBytes);
        return true;
    }

    void InitializeHeader(const std::wstring& sourceName) {
        std::memset(header_, 0, kHeaderBytes);
        header_->version = kRingVersion;
        header_->headerBytes = kHeaderBytes;
        header_->ringFrames = kRingFrames;
        header_->sampleRate = kRingSampleRate;
        header_->channels = kRingChannels;
        wcsncpy_s(header_->sourceName, sourceName.c_str(), _TRUNCATE);
        header_->generation = 1;
        StoreI64(&header_->heartbeatMs, static_cast<int64_t>(GetTickCount64()));
        MemoryBarrier();
        header_->magic = kRingMagic;
        MemoryBarrier();
    }

    HANDLE file_ = INVALID_HANDLE_VALUE;
    HANDLE mapping_ = nullptr;
    void* view_ = nullptr;
    RingHeader* header_ = nullptr;
    float* data_ = nullptr;
};

}  // namespace micinject
