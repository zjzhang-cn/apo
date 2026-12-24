#include <windows.h>
#include <objbase.h>

#include <new>
#include <string>

#include "MicInjectApo.h"
#include "MicInjectShared.h"

volatile LONG g_cDllRefCount = 0;
volatile LONG g_cDllObjectCount = 0;

namespace {

HMODULE g_hModule = nullptr;

class MicInjectClassFactory final : public IClassFactory {
public:
    MicInjectClassFactory() { InterlockedIncrement(&g_cDllRefCount); }
    ~MicInjectClassFactory() { InterlockedDecrement(&g_cDllRefCount); }

    STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        *ppv = nullptr;
        if (IsEqualIID(riid, IID_IUnknown) || IsEqualIID(riid, IID_IClassFactory)) {
            *ppv = static_cast<IClassFactory*>(this);
            AddRef();
            return S_OK;
        }
        return E_NOINTERFACE;
    }
    STDMETHODIMP_(ULONG) AddRef() override {
        return static_cast<ULONG>(InterlockedIncrement(&refCount_));
    }
    STDMETHODIMP_(ULONG) Release() override {
        const LONG remaining = InterlockedDecrement(&refCount_);
        if (remaining == 0) {
            delete this;
            return 0;
        }
        return static_cast<ULONG>(remaining);
    }
    STDMETHODIMP CreateInstance(IUnknown* pUnkOuter, REFIID riid, void** ppv) override {
        if (ppv) *ppv = nullptr;
        if (!ppv) return E_POINTER;
        // audiodg creates APOs via COM aggregation and asks for IID_IUnknown.
        if (pUnkOuter && !IsEqualIID(riid, IID_IUnknown)) return CLASS_E_NOAGGREGATION;
        auto* obj = new (std::nothrow) micinject::MicInjectApo(pUnkOuter);
        if (!obj) return E_OUTOFMEMORY;
        const HRESULT hr = obj->NonDelegatingQueryInterface(riid, ppv);
        obj->NonDelegatingRelease();
        return hr;
    }
    STDMETHODIMP LockServer(BOOL fLock) override {
        InterlockedExchangeAdd(&g_cDllRefCount, fLock ? 1 : -1);
        return S_OK;
    }

private:
    LONG refCount_ = 1;
};

LONG RegSetStringValue(HKEY root, const wchar_t* subKey, const wchar_t* valueName,
                       const std::wstring& data) {
    HKEY key = nullptr;
    LONG r = RegCreateKeyExW(root, subKey, 0, nullptr, 0, KEY_WRITE, nullptr, &key, nullptr);
    if (r != ERROR_SUCCESS) return r;
    r = RegSetValueExW(key, valueName, 0, REG_SZ,
                       reinterpret_cast<const BYTE*>(data.c_str()),
                       static_cast<DWORD>((data.size() + 1) * sizeof(wchar_t)));
    RegCloseKey(key);
    return r;
}

LONG RegSetDwordValue(HKEY root, const wchar_t* subKey, const wchar_t* valueName, DWORD data) {
    HKEY key = nullptr;
    LONG r = RegCreateKeyExW(root, subKey, 0, nullptr, 0, KEY_WRITE, nullptr, &key, nullptr);
    if (r != ERROR_SUCCESS) return r;
    r = RegSetValueExW(key, valueName, 0, REG_DWORD, reinterpret_cast<const BYTE*>(&data),
                       sizeof(data));
    RegCloseKey(key);
    return r;
}

}  // namespace

BOOL APIENTRY DllMain(HMODULE hModule, DWORD reason, LPVOID reserved) {
    (void)reserved;
    if (reason == DLL_PROCESS_ATTACH) {
        g_hModule = hModule;
        DisableThreadLibraryCalls(hModule);
    }
    return TRUE;
}

STDAPI DllGetClassObject(REFCLSID rclsid, REFIID riid, LPVOID* ppv) {
    if (!ppv) return E_POINTER;
    *ppv = nullptr;
    if (!IsEqualGUID(rclsid, micinject::kApoClsid)) return CLASS_E_CLASSNOTAVAILABLE;
    auto* factory = new (std::nothrow) MicInjectClassFactory();
    if (!factory) return E_OUTOFMEMORY;
    const HRESULT hr = factory->QueryInterface(riid, ppv);
    factory->Release();
    return hr;
}

STDAPI DllCanUnloadNow() {
    return (g_cDllObjectCount == 0 && g_cDllRefCount == 0) ? S_OK : S_FALSE;
}

STDAPI DllRegisterServer() {
    wchar_t modulePath[MAX_PATH] = {};
    if (GetModuleFileNameW(g_hModule, modulePath, MAX_PATH) == 0) return HRESULT_FROM_WIN32(GetLastError());
    const std::wstring clsid = micinject::kApoClsidString;

    const std::wstring clsidKey = L"SOFTWARE\\Classes\\CLSID\\" + clsid;
    const std::wstring inprocKey = clsidKey + L"\\InprocServer32";
    const std::wstring apoKey = L"SOFTWARE\\Classes\\AudioEngine\\AudioProcessingObjects\\" + clsid;

    LONG r = RegSetStringValue(HKEY_LOCAL_MACHINE, clsidKey.c_str(), nullptr,
                               micinject::kApoFriendlyName);
    if (r == ERROR_SUCCESS) {
        r = RegSetStringValue(HKEY_LOCAL_MACHINE, inprocKey.c_str(), nullptr, modulePath);
    }
    if (r == ERROR_SUCCESS) {
        r = RegSetStringValue(HKEY_LOCAL_MACHINE, inprocKey.c_str(), L"ThreadingModel", L"Both");
    }
    if (r == ERROR_SUCCESS) {
        r = RegSetStringValue(HKEY_LOCAL_MACHINE, apoKey.c_str(), L"FriendlyName",
                              micinject::kApoFriendlyName);
    }
    if (r == ERROR_SUCCESS) {
        r = RegSetStringValue(HKEY_LOCAL_MACHINE, apoKey.c_str(), L"Copyright", L"MicInject");
    }
    if (r == ERROR_SUCCESS) r = RegSetDwordValue(HKEY_LOCAL_MACHINE, apoKey.c_str(), L"MajorVersion", 1);
    if (r == ERROR_SUCCESS) r = RegSetDwordValue(HKEY_LOCAL_MACHINE, apoKey.c_str(), L"MinorVersion", 0);
    if (r == ERROR_SUCCESS) {
        r = RegSetDwordValue(HKEY_LOCAL_MACHINE, apoKey.c_str(), L"Flags",
                             static_cast<DWORD>(APO_FLAG_DEFAULT));
    }
    if (r == ERROR_SUCCESS) r = RegSetDwordValue(HKEY_LOCAL_MACHINE, apoKey.c_str(), L"MinInputConnections", 1);
    if (r == ERROR_SUCCESS) r = RegSetDwordValue(HKEY_LOCAL_MACHINE, apoKey.c_str(), L"MaxInputConnections", 1);
    if (r == ERROR_SUCCESS) r = RegSetDwordValue(HKEY_LOCAL_MACHINE, apoKey.c_str(), L"MinOutputConnections", 1);
    if (r == ERROR_SUCCESS) r = RegSetDwordValue(HKEY_LOCAL_MACHINE, apoKey.c_str(), L"MaxOutputConnections", 1);
    if (r == ERROR_SUCCESS) r = RegSetDwordValue(HKEY_LOCAL_MACHINE, apoKey.c_str(), L"MaxInstances", 0xFFFFFFFFu);
    if (r == ERROR_SUCCESS) r = RegSetDwordValue(HKEY_LOCAL_MACHINE, apoKey.c_str(), L"NumAPOInterfaces", 1);
    if (r == ERROR_SUCCESS) {
        r = RegSetStringValue(HKEY_LOCAL_MACHINE, apoKey.c_str(), L"APOInterface0",
                              L"{FD7F2B29-24D0-4B5C-B177-592C39F9CA10}");
    }
    return HRESULT_FROM_WIN32(r);
}

STDAPI DllUnregisterServer() {
    const std::wstring clsid = micinject::kApoClsidString;
    const std::wstring clsidKey = L"SOFTWARE\\Classes\\CLSID\\" + clsid;
    const std::wstring apoKey = L"SOFTWARE\\Classes\\AudioEngine\\AudioProcessingObjects\\" + clsid;
    RegDeleteTreeW(HKEY_LOCAL_MACHINE, apoKey.c_str());
    RegDeleteTreeW(HKEY_LOCAL_MACHINE, clsidKey.c_str());
    return S_OK;
}
