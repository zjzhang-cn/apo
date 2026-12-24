#include <windows.h>
#include <objbase.h>
#include <propvarutil.h>
#include <audioclient.h>
#include <avrt.h>
#include <mmdeviceapi.h>

#include <algorithm>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "MicInjectAudio.h"
#include "MicInjectPipeline.h"
#include "MicInjectShared.h"
#include "PassThroughProcessor.h"
#include "RingSink.h"
#include "WavSink.h"

using namespace micinject;

namespace {

const PROPERTYKEY kPkeyDeviceFriendlyName = {
    {0xa45c254e, 0xdf1c, 0x4efd, {0x80, 0x20, 0x67, 0xd1, 0x46, 0xa8, 0x50, 0xe0}}, 14};

constexpr wchar_t kPkeyStreamEffect[] = L"{d04e05a6-594b-4fb6-a80d-01af5eed7d1d},5";
constexpr wchar_t kPkeyModeEffect[] = L"{d04e05a6-594b-4fb6-a80d-01af5eed7d1d},6";

volatile LONG g_stop = 0;

BOOL WINAPI ConsoleCtrlHandler(DWORD type) {
    if (type == CTRL_C_EVENT || type == CTRL_BREAK_EVENT || type == CTRL_CLOSE_EVENT) {
        InterlockedExchange(&g_stop, 1);
        return TRUE;
    }
    return FALSE;
}

void WriteOut(const std::wstring& text) {
    HANDLE h = GetStdHandle(STD_OUTPUT_HANDLE);
    if (!h || h == INVALID_HANDLE_VALUE) return;
    DWORD mode = 0;
    if (GetConsoleMode(h, &mode)) {
        DWORD written = 0;
        WriteConsoleW(h, text.c_str(), static_cast<DWORD>(text.size()), &written, nullptr);
    } else {
        const int len = WideCharToMultiByte(CP_UTF8, 0, text.c_str(), static_cast<int>(text.size()),
                                            nullptr, 0, nullptr, nullptr);
        if (len <= 0) return;
        std::string utf8(static_cast<size_t>(len), '\0');
        WideCharToMultiByte(CP_UTF8, 0, text.c_str(), static_cast<int>(text.size()), utf8.data(),
                            len, nullptr, nullptr);
        DWORD written = 0;
        WriteFile(h, utf8.data(), static_cast<DWORD>(utf8.size()), &written, nullptr);
    }
}

void Out(const wchar_t* fmt, ...) {
    wchar_t buf[2048];
    va_list args;
    va_start(args, fmt);
    _vsnwprintf_s(buf, _TRUNCATE, fmt, args);
    va_end(args);
    WriteOut(buf);
}

std::wstring ToLower(const std::wstring& s) {
    std::wstring r = s;
    std::transform(r.begin(), r.end(), r.begin(),
                   [](wchar_t c) { return static_cast<wchar_t>(towlower(c)); });
    return r;
}

bool ContainsCI(const std::wstring& haystack, const std::wstring& needle) {
    return ToLower(haystack).find(ToLower(needle)) != std::wstring::npos;
}

std::wstring NormalizeGuid(const std::wstring& s) {
    std::wstring r;
    for (wchar_t c : s) {
        if (c == L'{' || c == L'}' || c == L' ' || c == L'\t') continue;
        r.push_back(static_cast<wchar_t>(towupper(c)));
    }
    return r;
}

bool SameClsidString(const std::wstring& a, const std::wstring& b) {
    return !a.empty() && NormalizeGuid(a) == NormalizeGuid(b);
}

std::wstring ExtractEndpointGuid(const std::wstring& id) {
    const size_t close = id.rfind(L'}');
    if (close == std::wstring::npos) return L"";
    const size_t open = id.rfind(L'{', close);
    if (open == std::wstring::npos || open >= close) return L"";
    return id.substr(open, close - open + 1);
}

std::wstring ReadFxString(const std::wstring& endpointGuid, const wchar_t* valueName) {
    const std::wstring subKey =
        L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\MMDevices\\Audio\\Capture\\" + endpointGuid +
        L"\\FxProperties";
    HKEY key = nullptr;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, subKey.c_str(), 0, KEY_READ, &key) != ERROR_SUCCESS) {
        return L"";
    }
    wchar_t buf[256] = {};
    DWORD size = sizeof(buf);
    DWORD type = 0;
    const LONG r = RegQueryValueExW(key, valueName, nullptr, &type, reinterpret_cast<LPBYTE>(buf),
                                    &size);
    RegCloseKey(key);
    if (r != ERROR_SUCCESS || type != REG_SZ) return L"";
    return std::wstring(buf);
}

DWORD ReadRegDword(const std::wstring& subKey, const wchar_t* valueName, bool* exists) {
    if (exists) *exists = false;
    HKEY key = nullptr;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, subKey.c_str(), 0, KEY_READ, &key) != ERROR_SUCCESS) {
        return 0;
    }
    DWORD value = 0;
    DWORD size = sizeof(value);
    DWORD type = 0;
    const LONG r = RegQueryValueExW(key, valueName, nullptr, &type, reinterpret_cast<LPBYTE>(&value),
                                    &size);
    RegCloseKey(key);
    if (r == ERROR_SUCCESS && type == REG_DWORD) {
        if (exists) *exists = true;
        return value;
    }
    return 0;
}

struct EndpointInfo {
    int index = 0;
    std::wstring id;
    std::wstring guid;
    std::wstring name;
    std::wstring formatText;
    PcmFormatInfo fmt{};
    bool sfxInstalled = false;
    bool mfxInstalled = false;
    std::wstring sfxClsid;
    std::wstring mfxClsid;
};

bool EnumerateCaptureEndpoints(std::vector<EndpointInfo>& out, std::wstring* err) {
    out.clear();
    IMMDeviceEnumerator* enumerator = nullptr;
    HRESULT hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                                  IID_PPV_ARGS(&enumerator));
    if (FAILED(hr) || !enumerator) {
        if (err) *err = L"CoCreateInstance(MMDeviceEnumerator) failed";
        return false;
    }
    IMMDeviceCollection* collection = nullptr;
    hr = enumerator->EnumAudioEndpoints(eCapture, DEVICE_STATE_ACTIVE, &collection);
    if (FAILED(hr) || !collection) {
        enumerator->Release();
        if (err) *err = L"EnumAudioEndpoints(eCapture) failed";
        return false;
    }
    UINT count = 0;
    collection->GetCount(&count);
    for (UINT i = 0; i < count; ++i) {
        IMMDevice* device = nullptr;
        if (FAILED(collection->Item(i, &device)) || !device) continue;

        EndpointInfo info{};
        info.index = static_cast<int>(out.size());
        LPWSTR id = nullptr;
        if (SUCCEEDED(device->GetId(&id)) && id) {
            info.id = id;
            CoTaskMemFree(id);
        }
        info.guid = ExtractEndpointGuid(info.id);

        IPropertyStore* store = nullptr;
        if (SUCCEEDED(device->OpenPropertyStore(STGM_READ, &store)) && store) {
            PROPVARIANT pv;
            PropVariantInit(&pv);
            if (SUCCEEDED(store->GetValue(kPkeyDeviceFriendlyName, &pv))) {
                if (pv.vt == VT_LPWSTR && pv.pwszVal) {
                    info.name = pv.pwszVal;
                } else if (pv.vt == VT_BSTR && pv.bstrVal) {
                    info.name = pv.bstrVal;
                }
            }
            PropVariantClear(&pv);
            store->Release();
        }
        if (info.name.empty()) info.name = L"(未命名麦克风)";

        IAudioClient* client = nullptr;
        if (SUCCEEDED(device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
                                       reinterpret_cast<void**>(&client))) &&
            client) {
            WAVEFORMATEX* mix = nullptr;
            if (SUCCEEDED(client->GetMixFormat(&mix)) && mix) {
                PcmFormatInfo fmt{};
                if (ParseWaveFormat(mix, &fmt)) {
                    info.fmt = fmt;
                    wchar_t buf[160];
                    swprintf_s(buf, L"%u Hz, %u ch, %u-bit %s", fmt.sampleRate, fmt.channels,
                               fmt.bitsPerSample, fmt.isFloat ? L"float" : L"pcm");
                    info.formatText = buf;
                } else {
                    wchar_t buf[160];
                    swprintf_s(buf, L"%u Hz, %u ch, %u-bit (unsupported)", mix->nSamplesPerSec,
                               mix->nChannels, mix->wBitsPerSample);
                    info.formatText = buf;
                }
                CoTaskMemFree(mix);
            }
            client->Release();
        }

        if (!info.guid.empty()) {
            info.sfxClsid = ReadFxString(info.guid, kPkeyStreamEffect);
            info.mfxClsid = ReadFxString(info.guid, kPkeyModeEffect);
            info.sfxInstalled = SameClsidString(info.sfxClsid, kApoClsidString);
            info.mfxInstalled = SameClsidString(info.mfxClsid, kApoClsidString);
        }
        out.push_back(info);
        device->Release();
    }
    collection->Release();
    enumerator->Release();
    return true;
}

int ResolveEndpoint(const std::vector<EndpointInfo>& endpoints, const std::wstring& spec,
                    EndpointInfo* out, std::wstring* err) {
    if (spec.empty()) {
        if (err) *err = L"未指定麦克风";
        return -1;
    }
    const bool numeric =
        std::all_of(spec.begin(), spec.end(), [](wchar_t c) { return iswdigit(c) != 0; });
    if (numeric) {
        const int idx = _wtoi(spec.c_str());
        if (idx >= 0 && idx < static_cast<int>(endpoints.size())) {
            *out = endpoints[static_cast<size_t>(idx)];
            return 0;
        }
        if (err) *err = L"序号超出范围: " + spec;
        return -1;
    }
    if (spec.front() == L'{') {
        const std::wstring norm = NormalizeGuid(spec);
        for (const auto& ep : endpoints) {
            if (NormalizeGuid(ep.guid) == norm) {
                *out = ep;
                return 0;
            }
        }
    }
    std::vector<size_t> exact;
    std::vector<size_t> partial;
    const std::wstring lowerSpec = ToLower(spec);
    for (size_t i = 0; i < endpoints.size(); ++i) {
        const std::wstring lowerName = ToLower(endpoints[i].name);
        if (lowerName == lowerSpec) {
            exact.push_back(i);
        } else if (lowerName.find(lowerSpec) != std::wstring::npos) {
            partial.push_back(i);
        }
    }
    std::vector<size_t> chosen;
    if (!exact.empty()) {
        chosen = exact;
    } else if (partial.size() == 1) {
        chosen = partial;
    }
    if (chosen.size() == 1) {
        *out = endpoints[chosen[0]];
        return 0;
    }
    if (err) {
        if (chosen.empty() && partial.empty()) {
            *err = L"未找到匹配的麦克风: \"" + spec + L"\"";
        } else {
            *err = L"匹配到多个麦克风，请使用序号或完整名称: ";
            const auto& list = chosen.empty() ? partial : chosen;
            for (size_t i = 0; i < list.size(); ++i) {
                if (i) *err += L"; ";
                *err += L"[" + std::to_wstring(endpoints[list[i]].index) + L"] " +
                        endpoints[list[i]].name;
            }
        }
    }
    return -1;
}

std::wstring ApoStateName(int32_t state) {
    switch (state) {
        case kApoStateNoInstance: return L"无APO实例";
        case kApoStateWaiting: return L"等待/透传";
        case kApoStateInjecting: return L"注入中";
        case kApoStateUnderrun: return L"欠载(静音)";
        case kApoStateError: return L"错误";
        default: return L"未知";
    }
}

std::wstring JsonEscape(const std::wstring& s) {
    std::wstring out;
    out.reserve(s.size() + 8);
    for (wchar_t c : s) {
        switch (c) {
            case L'"': out += L"\\\""; break;
            case L'\\': out += L"\\\\"; break;
            case L'\n': out += L"\\n"; break;
            case L'\r': out += L"\\r"; break;
            case L'\t': out += L"\\t"; break;
            default:
                if (c < 0x20) {
                    wchar_t buf[8];
                    swprintf_s(buf, L"\\u%04x", static_cast<unsigned>(c));
                    out += buf;
                } else {
                    out.push_back(c);
                }
                break;
        }
    }
    return out;
}

bool WriteUtf8File(const std::wstring& path, const std::wstring& text, std::wstring* err) {
    HANDLE h = CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        SetWinError(err, L"CreateFileW", path, GetLastError());
        return false;
    }
    const int len = WideCharToMultiByte(CP_UTF8, 0, text.c_str(), static_cast<int>(text.size()),
                                        nullptr, 0, nullptr, nullptr);
    std::string utf8(static_cast<size_t>(len), '\0');
    if (len > 0) {
        WideCharToMultiByte(CP_UTF8, 0, text.c_str(), static_cast<int>(text.size()), utf8.data(),
                            len, nullptr, nullptr);
    }
    DWORD written = 0;
    const BOOL ok = WriteFile(h, utf8.data(), static_cast<DWORD>(utf8.size()), &written, nullptr);
    CloseHandle(h);
    if (!ok) {
        SetWinError(err, L"WriteFile", path, GetLastError());
        return false;
    }
    return true;
}

bool WriteListJson(const std::wstring& path, const std::vector<EndpointInfo>& endpoints,
                   std::wstring* err) {
    std::wstring json = L"[\n";
    for (size_t i = 0; i < endpoints.size(); ++i) {
        const auto& ep = endpoints[i];
        json += L"  {\n";
        json += L"    \"index\": " + std::to_wstring(ep.index) + L",\n";
        json += L"    \"name\": \"" + JsonEscape(ep.name) + L"\",\n";
        json += L"    \"id\": \"" + JsonEscape(ep.id) + L"\",\n";
        json += L"    \"endpointGuid\": \"" + JsonEscape(ep.guid) + L"\",\n";
        json += L"    \"format\": \"" + JsonEscape(ep.formatText) + L"\",\n";
        json += L"    \"sampleRate\": " + std::to_wstring(ep.fmt.sampleRate) + L",\n";
        json += L"    \"channels\": " + std::to_wstring(ep.fmt.channels) + L",\n";
        json += std::wstring(L"    \"apoInstalled\": ") + (ep.sfxInstalled ? L"true" : L"false") + L",\n";
        json += L"    \"mfxApoInstalled\": " + std::wstring(ep.mfxInstalled ? L"true" : L"false") + L",\n";
        json += L"    \"sfxClsid\": \"" + JsonEscape(ep.sfxClsid) + L"\",\n";
        json += L"    \"mfxClsid\": \"" + JsonEscape(ep.mfxClsid) + L"\"\n";
        json += (i + 1 < endpoints.size()) ? L"  },\n" : L"  }\n";
    }
    json += L"]\n";
    return WriteUtf8File(path, json, err);
}

void PrintEndpointList(const std::vector<EndpointInfo>& endpoints) {
    if (endpoints.empty()) {
        Out(L"未发现可用的采集设备（麦克风）。\n");
        return;
    }
    for (const auto& ep : endpoints) {
        Out(L"[%d] %s\n", ep.index, ep.name.c_str());
        Out(L"    格式: %s\n", ep.formatText.empty() ? L"(未知)" : ep.formatText.c_str());
        Out(L"    APO : SFX=%s MFX=%s%s\n", ep.sfxInstalled ? L"MicInject" : L"-",
            ep.mfxInstalled ? L"MicInject" : L"-",
            (ep.sfxInstalled || ep.mfxInstalled) ? L"" : L"  (未安装)");
        Out(L"    ID  : %s\n", ep.id.c_str());
    }
}

void PrintUsage() {
    Out(L"MicInject — 从指定麦克风采集，经 Microsoft APO 注入到另一个麦克风\n\n");
    Out(L"用法:\n");
    Out(L"  MicInjector --list [-json <文件>]          列出采集设备（--list-json 写 UTF-8 JSON）\n");
    Out(L"  MicInjector --source <名称|序号|GUID> [选项] 开始采集并写入共享环形缓冲\n\n");
    Out(L"选项:\n");
    Out(L"  --target <名称|序号>       目标麦克风（仅用于校验 APO 是否已安装并显示状态）\n");
    Out(L"  --processor <名称>         处理链（默认 none=透传；预留扩展，如后续 translate）\n");
    Out(L"  --processor-opt <k=v>      传给处理器的选项，可重复\n");
    Out(L"  --record <out.wav>         把实际注入的音频（48k/立体声/float32）另存为 WAV\n");
    Out(L"  --capture-only             只采集（可配合 --record）不写环形缓冲，用于诊断目标麦克风/APO\n");
    Out(L"  --duration <秒>            运行指定秒数后自动退出（默认 0 = 运行到 Ctrl+C）\n");
    Out(L"  --verbose                  每 2 秒打印采集与 APO 状态\n");
    Out(L"  --help                     显示本帮助\n\n");
    Out(L"示例:\n");
    Out(L"  MicInjector --list\n");
    Out(L"  MicInjector --source \"Microphone (Realtek(R) Audio)\" --target \"插孔麦克风 (Realtek(R) Audio)\" --verbose\n");
}

struct CliOptions {
    bool list = false;
    std::wstring listJson;
    std::wstring source;
    std::wstring target;
    std::wstring processor = L"none";
    std::vector<std::wstring> processorOpts;
    std::wstring record;
    int durationSec = 0;
    bool captureOnly = false;
    bool verbose = false;
    bool help = false;
};

bool ParseArgs(int argc, wchar_t** argv, CliOptions* opts, std::wstring* err) {
    for (int i = 1; i < argc; ++i) {
        std::wstring arg = argv[i];
        std::wstring value;
        bool hasInlineValue = false;
        if (arg.rfind(L"--", 0) == 0) {
            const size_t eq = arg.find(L'=');
            if (eq != std::wstring::npos) {
                value = arg.substr(eq + 1);
                arg = arg.substr(0, eq);
                hasInlineValue = true;
            }
        }
        auto takeValue = [&](std::wstring* dst) -> bool {
            if (hasInlineValue) {
                *dst = value;
                return true;
            }
            if (i + 1 >= argc) {
                if (err) *err = L"选项缺少参数: " + arg;
                return false;
            }
            *dst = argv[++i];
            return true;
        };
        if (arg == L"--help" || arg == L"-h") {
            opts->help = true;
        } else if (arg == L"--list") {
            opts->list = true;
        } else if (arg == L"--list-json" || arg == L"--list-json-output") {
            if (!takeValue(&opts->listJson)) return false;
        } else if (arg == L"--source") {
            if (!takeValue(&opts->source)) return false;
        } else if (arg == L"--target") {
            if (!takeValue(&opts->target)) return false;
        } else if (arg == L"--processor") {
            if (!takeValue(&opts->processor)) return false;
        } else if (arg == L"--processor-opt") {
            std::wstring kv;
            if (!takeValue(&kv)) return false;
            opts->processorOpts.push_back(kv);
        } else if (arg == L"--record") {
            if (!takeValue(&opts->record)) return false;
        } else if (arg == L"--capture-only") {
            opts->captureOnly = true;
        } else if (arg == L"--duration") {
            std::wstring v;
            if (!takeValue(&v)) return false;
            opts->durationSec = _wtoi(v.c_str());
        } else if (arg == L"--verbose") {
            opts->verbose = true;
        } else {
            if (err) *err = L"未知参数: " + arg;
            return false;
        }
    }
    return true;
}

ProcessorOptions ParseProcessorOptions(const std::vector<std::wstring>& raw) {
    ProcessorOptions opts;
    for (const auto& item : raw) {
        const size_t eq = item.find(L'=');
        if (eq == std::wstring::npos) {
            opts[item] = L"";
        } else {
            opts[item.substr(0, eq)] = item.substr(eq + 1);
        }
    }
    return opts;
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
    SetConsoleOutputCP(CP_UTF8);
    CliOptions opts;
    std::wstring argErr;
    if (!ParseArgs(argc, argv, &opts, &argErr)) {
        Out(L"参数错误: %s\n\n", argErr.c_str());
        PrintUsage();
        return 2;
    }
    if (opts.help || argc <= 1) {
        PrintUsage();
        return (argc <= 1) ? 2 : 0;
    }

    HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    if (FAILED(hr)) {
        Out(L"CoInitializeEx 失败: 0x%08X\n", hr);
        return 1;
    }

    std::vector<EndpointInfo> endpoints;
    std::wstring err;
    if (!EnumerateCaptureEndpoints(endpoints, &err)) {
        Out(L"枚举音频设备失败: %s\n", err.c_str());
        CoUninitialize();
        return 1;
    }

    if (opts.list || !opts.listJson.empty()) {
        if (opts.list) PrintEndpointList(endpoints);
        if (!opts.listJson.empty()) {
            if (WriteListJson(opts.listJson, endpoints, &err)) {
                Out(L"已写出设备列表 (UTF-8 JSON): %s\n", opts.listJson.c_str());
            } else {
                Out(L"写 JSON 失败: %s\n", err.c_str());
            }
        }
        if (opts.source.empty()) {
            CoUninitialize();
            return 0;
        }
    }

    if (opts.source.empty()) {
        Out(L"缺少 --source 参数。使用 --list 查看设备列表。\n");
        CoUninitialize();
        return 2;
    }

    EndpointInfo sourceEp;
    if (ResolveEndpoint(endpoints, opts.source, &sourceEp, &err) != 0) {
        Out(L"源麦克风错误: %s\n", err.c_str());
        CoUninitialize();
        return 1;
    }

    bool haveTarget = false;
    EndpointInfo targetEp;
    if (!opts.target.empty()) {
        if (ResolveEndpoint(endpoints, opts.target, &targetEp, &err) != 0) {
            Out(L"目标麦克风错误: %s\n", err.c_str());
            CoUninitialize();
            return 1;
        }
        haveTarget = true;
    }

    Out(L"源麦克风  : [%d] %s\n", sourceEp.index, sourceEp.name.c_str());
    Out(L"源格式    : %s\n", sourceEp.formatText.c_str());
    if (haveTarget) {
        Out(L"目标麦克风: [%d] %s\n", targetEp.index, targetEp.name.c_str());
        if (targetEp.sfxInstalled) {
            Out(L"目标 APO  : 已安装 (SFX)\n");
        } else if (targetEp.mfxInstalled) {
            Out(L"目标 APO  : 已安装 (MFX)\n");
        } else {
            Out(L"警告: 目标麦克风尚未挂载 MicInject APO，当前音频不会被注入到目标麦克风。\n");
            Out(L"      请以管理员运行: powershell -ExecutionPolicy Bypass -File scripts\\install-apo.ps1 -Target \"%s\" -Dev\n",
                targetEp.name.c_str());
        }
    }
    if (targetEp.sfxInstalled || targetEp.mfxInstalled) {
        bool exists = false;
        const DWORD dev = ReadRegDword(L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Audio",
                                       L"DisableProtectedAudioDG", &exists);
        if (!(exists && dev == 1)) {
            Out(L"提示: 未检测到 DisableProtectedAudioDG=1；未签名开发版 APO 可能无法被 audiodg 加载（安装脚本 -Dev 可设置）。\n");
        }
    }

    // --- Build pipeline: RingSink (+ WavSink) -> TeeSink -> processor ---
    RingSink ring;
    if (!opts.captureOnly) {
        if (!ring.Open(&err, sourceEp.name)) {
            Out(L"打开共享环形缓冲失败: %s\n", err.c_str());
            Out(L"提示: 若权限不足，请先以管理员运行一次安装脚本或手工创建 %s 并授予 LOCAL SERVICE 写权限。\n",
                GetMicInjectDir().c_str());
            CoUninitialize();
            return 1;
        }
        Out(L"共享缓冲  : %s\n", GetRingPath().c_str());
    } else {
        Out(L"采集模式  : 仅采集（不写共享环形缓冲）\n");
    }

    WavSink wav;
    TeeSink tee;
    if (!opts.captureOnly) tee.Add(&ring);
    if (!opts.record.empty()) {
        if (!wav.Open(opts.record, &err)) {
            Out(L"打开录音文件失败: %s\n", err.c_str());
            ring.Close();
            CoUninitialize();
            return 1;
        }
        tee.Add(&wav);
        Out(L"录制文件  : %s\n", opts.record.c_str());
    }

    RegisterBuiltinProcessors();
    std::wstring procName = ToLower(opts.processor);
    std::unique_ptr<IAudioProcessor> processor = CreateProcessor(procName, &err);
    if (!processor) {
        Out(L"创建处理器失败: %s\n", err.c_str());
        CoUninitialize();
        return 1;
    }
    ProcessorOptions procOpts = ParseProcessorOptions(opts.processorOpts);
    AudioFormat canonicalFormat{};
    if (!processor->Start(canonicalFormat, &tee, procOpts, &err)) {
        Out(L"启动处理器失败: %s\n", err.c_str());
        ring.Close();
        wav.Close();
        CoUninitialize();
        return 1;
    }
    Out(L"处理器    : %s (格式 %u Hz / %u ch / float32)\n", procName.c_str(),
        canonicalFormat.sampleRate, canonicalFormat.channels);

    // --- Open WASAPI capture on source device ---
    IMMDeviceEnumerator* enumerator = nullptr;
    hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&enumerator));
    if (FAILED(hr) || !enumerator) {
        Out(L"MMDeviceEnumerator 创建失败: 0x%08X\n", hr);
        processor->Stop();
        ring.Close();
        wav.Close();
        CoUninitialize();
        return 1;
    }
    IMMDevice* device = nullptr;
    hr = enumerator->GetDevice(sourceEp.id.c_str(), &device);
    enumerator->Release();
    if (FAILED(hr) || !device) {
        Out(L"打开源设备失败: 0x%08X\n", hr);
        processor->Stop();
        ring.Close();
        wav.Close();
        CoUninitialize();
        return 1;
    }
    IAudioClient* audioClient = nullptr;
    hr = device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
                          reinterpret_cast<void**>(&audioClient));
    if (FAILED(hr) || !audioClient) {
        Out(L"激活 IAudioClient 失败: 0x%08X\n", hr);
        device->Release();
        processor->Stop();
        ring.Close();
        wav.Close();
        CoUninitialize();
        return 1;
    }
    WAVEFORMATEX* mixFormat = nullptr;
    hr = audioClient->GetMixFormat(&mixFormat);
    if (FAILED(hr) || !mixFormat) {
        Out(L"GetMixFormat 失败: 0x%08X\n", hr);
        audioClient->Release();
        device->Release();
        processor->Stop();
        ring.Close();
        wav.Close();
        CoUninitialize();
        return 1;
    }
    CanonicalConverter converter;
    if (!converter.Init(mixFormat, &err)) {
        Out(L"不支持的源格式: %s\n", err.c_str());
        CoTaskMemFree(mixFormat);
        audioClient->Release();
        device->Release();
        processor->Stop();
        ring.Close();
        wav.Close();
        CoUninitialize();
        return 1;
    }
    const REFERENCE_TIME bufferDuration = 1000000;  // 100 ms
    hr = audioClient->Initialize(AUDCLNT_SHAREMODE_SHARED, 0, bufferDuration, 0, mixFormat, nullptr);
    CoTaskMemFree(mixFormat);
    if (FAILED(hr)) {
        Out(L"IAudioClient::Initialize 失败: 0x%08X\n", hr);
        audioClient->Release();
        device->Release();
        processor->Stop();
        ring.Close();
        wav.Close();
        CoUninitialize();
        return 1;
    }
    IAudioCaptureClient* capture = nullptr;
    hr = audioClient->GetService(IID_PPV_ARGS(&capture));
    if (FAILED(hr) || !capture) {
        Out(L"获取 IAudioCaptureClient 失败: 0x%08X\n", hr);
        audioClient->Release();
        device->Release();
        processor->Stop();
        ring.Close();
        wav.Close();
        CoUninitialize();
        return 1;
    }
    hr = audioClient->Start();
    if (FAILED(hr)) {
        Out(L"启动采集失败: 0x%08X\n", hr);
        capture->Release();
        audioClient->Release();
        device->Release();
        processor->Stop();
        ring.Close();
        wav.Close();
        CoUninitialize();
        return 1;
    }

    SetConsoleCtrlHandler(ConsoleCtrlHandler, TRUE);
    DWORD taskIndex = 0;
    HANDLE mmcss = AvSetMmThreadCharacteristicsW(L"Pro Audio", &taskIndex);

    Out(L"开始采集，按 Ctrl+C 结束%s\n", opts.durationSec > 0 ? L"（或等待 --duration 到期）" : L"");

    const uint64_t startMs = GetTickCount64();
    uint64_t ptsFrames = 0;
    uint64_t capturedFrames = 0;
    double sumSq = 0.0;
    uint64_t sqCount = 0;
    float peak = 0.0f;
    uint64_t lastPrintMs = startMs;
    std::vector<float> canonical;

    auto printStats = [&](bool force) {
        const uint64_t now = GetTickCount64();
        if (!force && now - lastPrintMs < 2000) return;
        lastPrintMs = now;
        double rms = sqCount ? std::sqrt(sumSq / static_cast<double>(sqCount)) : 0.0;
        if (opts.captureOnly) {
            Out(L"[stats] 已采集=%llu帧(%.1fs) RMS=%.4f 峰值=%.3f | 仅采集模式\n",
                static_cast<unsigned long long>(capturedFrames),
                static_cast<double>(capturedFrames) / kCanonicalRate, rms, peak);
            return;
        }
        RingHeader* h = ring.header();
        const int32_t state = h ? LoadI32(&h->apoState) : -1;
        const int64_t beat = h ? LoadI64(&h->apoHeartbeatMs) : 0;
        const int64_t age = (beat > 0 && now >= static_cast<uint64_t>(beat))
                                ? static_cast<int64_t>(now - static_cast<uint64_t>(beat))
                                : -1;
        const int64_t consumed = h ? LoadI64(&h->apoConsumedFrames) : 0;
        const int64_t underruns = h ? LoadI64(&h->apoUnderruns) : 0;
        const int32_t instances = h ? LoadI32(&h->apoInstances) : 0;
        Out(L"[stats] 已采集=%llu帧(%.1fs) RMS=%.4f 峰值=%.3f | 环=%llu帧 | APO: 实例=%d 状态=%s 心跳=%lldms 已消费=%lld 欠载=%lld\n",
            static_cast<unsigned long long>(capturedFrames),
            static_cast<double>(capturedFrames) / kCanonicalRate, rms, peak,
            static_cast<unsigned long long>(ring.framesWritten()), instances,
            ApoStateName(state).c_str(), static_cast<long long>(age),
            static_cast<long long>(consumed), static_cast<long long>(underruns));
    };

    while (!g_stop) {
        if (opts.durationSec > 0 &&
            GetTickCount64() - startMs >= static_cast<uint64_t>(opts.durationSec) * 1000ULL) {
            break;
        }
        UINT32 packetSize = 0;
        hr = capture->GetNextPacketSize(&packetSize);
        if (FAILED(hr)) {
            Out(L"GetNextPacketSize 失败: 0x%08X\n", hr);
            break;
        }
        if (packetSize == 0) {
            ring.TouchHeartbeat();
            if (opts.verbose) printStats(false);
            Sleep(2);
            continue;
        }
        while (packetSize > 0 && !g_stop) {
            BYTE* data = nullptr;
            UINT32 frames = 0;
            DWORD flags = 0;
            hr = capture->GetBuffer(&data, &frames, &flags, nullptr, nullptr);
            if (FAILED(hr)) {
                Out(L"IAudioCaptureClient::GetBuffer 失败: 0x%08X\n", hr);
                break;
            }
            if (frames > 0) {
                canonical.clear();
                converter.Process(data, frames, (flags & AUDCLNT_BUFFERFLAGS_SILENT) != 0, canonical);
                capture->ReleaseBuffer(frames);
                if (!canonical.empty()) {
                    const uint32_t outFrames = static_cast<uint32_t>(canonical.size() / kCanonicalChannels);
                    for (float v : canonical) {
                        sumSq += static_cast<double>(v) * v;
                        ++sqCount;
                        const float a = std::fabs(v);
                        if (a > peak) peak = a;
                    }
                    processor->Push(canonical.data(), outFrames, static_cast<int64_t>(ptsFrames));
                    ptsFrames += outFrames;
                    capturedFrames += outFrames;
                }
            } else {
                capture->ReleaseBuffer(0);
            }
            hr = capture->GetNextPacketSize(&packetSize);
            if (FAILED(hr)) break;
        }
        ring.TouchHeartbeat();
        if (opts.verbose) printStats(false);
    }

    SetConsoleCtrlHandler(ConsoleCtrlHandler, FALSE);
    processor->Flush();
    processor->Stop();
    audioClient->Stop();
    capture->Release();
    audioClient->Release();
    device->Release();
    if (mmcss) AvRevertMmThreadCharacteristics(mmcss);

    const uint64_t totalFrames = capturedFrames;
    const double rms = sqCount ? std::sqrt(sumSq / static_cast<double>(sqCount)) : 0.0;
    const uint64_t wavFrames = wav.framesWritten();
    ring.Close();
    wav.Close();

    Out(L"\n已停止。\n");
    Out(L"  采集帧数: %llu (%.2f s)  RMS=%.4f  峰值=%.3f\n",
        static_cast<unsigned long long>(totalFrames),
        static_cast<double>(totalFrames) / kCanonicalRate, rms, peak);
    if (!opts.record.empty()) {
        Out(L"  录制帧数: %llu -> %s\n", static_cast<unsigned long long>(wavFrames),
            opts.record.c_str());
    }
    if (haveTarget) {
        Out(L"  目标麦克风: %s (SFX=%s, MFX=%s)\n", targetEp.name.c_str(),
            targetEp.sfxInstalled ? L"已安装" : L"未安装",
            targetEp.mfxInstalled ? L"已安装" : L"未安装");
    }
    CoUninitialize();
    return 0;
}
