#pragma once
#include <windows.h>
#include <wbemidl.h>
#include <cwchar>
#include <string_view>
#include "gamezone_readonly.h"
#include "manual_rules.h"

namespace companion {
// Guarded Lenovo GameZone SetFanCooling (method ID 13) experiment for 80NV / CDCN54WW only.
// Kept separate from gamezone_readonly.h so diagnostics remain strictly read-only.
inline unsigned set_gamezone_cooling(std::wstring_view model, std::wstring_view bios, bool enable) {
    if (!manual_target(model, bios)) return ERROR_NOT_SUPPORTED;
    using namespace gamezone_detail;
    Apartment apartment;
    if (FAILED(apartment.status)) return static_cast<unsigned>(apartment.status);

    Pointer<IWbemLocator> locator;
    Pointer<IWbemServices> services;
    HRESULT hr = CoCreateInstance(CLSID_WbemLocator, nullptr, CLSCTX_INPROC_SERVER, IID_IWbemLocator,
        reinterpret_cast<void**>(locator.receive()));
    if (FAILED(hr)) return static_cast<unsigned>(hr);

    Text space(L"ROOT\\WMI"), className(L"LENOVO_GAMEZONE_DATA");
    if (!space.value || !className.value) return static_cast<unsigned>(E_OUTOFMEMORY);

    hr = locator->ConnectServer(space.value, nullptr, nullptr, nullptr,
        WBEM_FLAG_CONNECT_USE_MAX_WAIT, nullptr, nullptr, services.receive());
    if (FAILED(hr)) return static_cast<unsigned>(hr);

    hr = CoSetProxyBlanket(services.value, RPC_C_AUTHN_WINNT, RPC_C_AUTHZ_NONE, nullptr,
        RPC_C_AUTHN_LEVEL_CALL, RPC_C_IMP_LEVEL_IMPERSONATE, nullptr, EOAC_NONE);
    if (FAILED(hr)) return static_cast<unsigned>(hr);

    Pointer<IWbemClassObject> definition;
    hr = services->GetObject(className.value, 0, nullptr, definition.receive(), nullptr);
    if (FAILED(hr)) return static_cast<unsigned>(hr);

    Pointer<IWbemQualifierSet> qualifiers;
    hr = definition->GetQualifierSet(qualifiers.receive());
    if (FAILED(hr)) return static_cast<unsigned>(hr);

    VARIANT guid;
    VariantInit(&guid);
    hr = qualifiers->Get(L"Guid", 0, &guid, nullptr);
    const bool guidMatches = SUCCEEDED(hr) && guid.vt == VT_BSTR && guid.bstrVal &&
        _wcsicmp(guid.bstrVal, L"{887B54E3-DDDC-4B2C-8B88-68A26A8835D0}") == 0;
    VariantClear(&guid);

    // Exact setter allowlist: only SetFanCooling (WmiMethodId 13) may be invoked here.
    if (!guidMatches || !method_matches(definition.value, L"SetFanCooling", 13))
        return static_cast<unsigned>(WBEM_E_INVALID_METHOD);

    Pointer<IWbemClassObject> inClass;
    hr = definition->GetMethod(L"SetFanCooling", 0, inClass.receive(), nullptr);
    if (FAILED(hr) || !inClass.value)
        return static_cast<unsigned>(FAILED(hr) ? hr : WBEM_E_INVALID_METHOD);

    Pointer<IWbemClassObject> inParams;
    hr = inClass->SpawnInstance(0, inParams.receive());
    if (FAILED(hr) || !inParams.value)
        return static_cast<unsigned>(FAILED(hr) ? hr : E_UNEXPECTED);

    VARIANT arg;
    VariantInit(&arg);
    arg.vt = VT_I4;
    arg.lVal = enable ? 1 : 0;
    hr = inParams->Put(L"Data", 0, &arg, 0);
    if (FAILED(hr)) {
        arg.vt = VT_UI4;
        arg.ulVal = enable ? 1u : 0u;
        hr = inParams->Put(L"Data", 0, &arg, 0);
    }
    VariantClear(&arg);
    if (FAILED(hr)) return static_cast<unsigned>(hr);

    Pointer<IEnumWbemClassObject> rows;
    Text language(L"WQL"), query(L"SELECT * FROM LENOVO_GAMEZONE_DATA");
    if (!language.value || !query.value) return static_cast<unsigned>(E_OUTOFMEMORY);

    hr = services->ExecQuery(language.value, query.value,
        WBEM_FLAG_FORWARD_ONLY | WBEM_FLAG_RETURN_IMMEDIATELY, nullptr, rows.receive());
    if (FAILED(hr)) return static_cast<unsigned>(hr);

    IWbemClassObject* objects[2]{};
    ULONG count = 0;
    hr = rows->Next(1500, 2, objects, &count);
    Pointer<IWbemClassObject> instance, extra;
    instance.value = objects[0];
    extra.value = objects[1];
    if (hr == WBEM_S_TIMEDOUT) return ERROR_TIMEOUT;
    if (FAILED(hr)) return static_cast<unsigned>(hr);
    if (count != 1 || !instance.value) return static_cast<unsigned>(WBEM_E_NOT_FOUND);

    VARIANT path;
    VariantInit(&path);
    hr = instance->Get(L"__PATH", 0, &path, nullptr, nullptr);
    if (FAILED(hr) || path.vt != VT_BSTR || !path.bstrVal) {
        VariantClear(&path);
        return static_cast<unsigned>(FAILED(hr) ? hr : WBEM_E_INVALID_OBJECT_PATH);
    }

    Text methodName(L"SetFanCooling");
    if (!methodName.value) {
        VariantClear(&path);
        return static_cast<unsigned>(E_OUTOFMEMORY);
    }

    Pointer<IWbemCallResult> call;
    hr = services->ExecMethod(path.bstrVal, methodName.value, WBEM_FLAG_RETURN_IMMEDIATELY,
        nullptr, inParams.value, nullptr, call.receive());
    VariantClear(&path);
    if (FAILED(hr)) return static_cast<unsigned>(hr);
    if (!call.value) return static_cast<unsigned>(E_UNEXPECTED);

    Pointer<IWbemClassObject> output;
    hr = call->GetResultObject(3000, output.receive());
    if (hr == WBEM_S_TIMEDOUT) return ERROR_TIMEOUT;
    if (FAILED(hr)) return static_cast<unsigned>(hr);
    return ERROR_SUCCESS;
}
}
