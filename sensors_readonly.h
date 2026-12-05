#pragma once
#include <windows.h>
#include <setupapi.h>
#include <cfgmgr32.h>
#include <wbemidl.h>
#include <shlobj.h>
#include <algorithm>
#include <chrono>
#include <cstring>
#include <cwctype>
#include <iomanip>
#include <optional>
#include <sstream>
#include <string>
#include "diagnostic_rules.h"

namespace companion {
enum class GpuPowerState { Unknown, Awake, Asleep };

struct SensorResult {
    std::optional<double> cpu, gpu;
    bool gpuAsleep = false;
    bool cpuIsAcpiTz00 = false;
    std::wstring gpuSource, monitorStatus, nvmlStatus, nvapiStatus;
};

namespace sensor_detail {
inline std::wstring hex_error(HRESULT code) {
    std::wostringstream out;
    out << L"0x" << std::hex << std::uppercase << static_cast<unsigned long>(code);
    return out.str();
}

inline std::wstring variant_string(IWbemClassObject* object, const wchar_t* name) {
    VARIANT value;
    VariantInit(&value);
    std::wstring result;
    if (SUCCEEDED(object->Get(name, 0, &value, nullptr, nullptr)) && value.vt == VT_BSTR && value.bstrVal)
        result = value.bstrVal;
    VariantClear(&value);
    return result;
}

inline std::optional<double> variant_number(IWbemClassObject* object, const wchar_t* name) {
    VARIANT value, number;
    VariantInit(&value);
    VariantInit(&number);
    std::optional<double> result;
    if (SUCCEEDED(object->Get(name, 0, &value, nullptr, nullptr)) && value.vt != VT_EMPTY && value.vt != VT_NULL &&
        SUCCEEDED(VariantChangeType(&number, &value, 0, VT_R8))) result = temperature(number.dblVal);
    VariantClear(&number);
    VariantClear(&value);
    return result;
}

template<class Function> Function library_function(HMODULE library, const char* name) {
    const FARPROC address = GetProcAddress(library, name);
    static_assert(sizeof(Function) == sizeof(address));
    Function function = nullptr;
    std::memcpy(&function, &address, sizeof(function));
    return function;
}
}

inline void inspect_monitor(SensorResult& sensors) {
    using namespace sensor_detail;
    const HRESULT initialized = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    if (FAILED(initialized)) { sensors.monitorStatus = L"COM unavailable: " + hex_error(initialized); return; }
    IWbemLocator* locator = nullptr;
    IWbemServices* services = nullptr;
    IEnumWbemClassObject* rows = nullptr;
    HRESULT result = CoCreateInstance(CLSID_WbemLocator, nullptr, CLSCTX_INPROC_SERVER, IID_IWbemLocator,
        reinterpret_cast<void**>(&locator));
    if (SUCCEEDED(result)) {
        BSTR ns = SysAllocString(L"ROOT\\LibreHardwareMonitor");
        if (!ns) result = E_OUTOFMEMORY;
        else {
            result = locator->ConnectServer(ns, nullptr, nullptr, nullptr, WBEM_FLAG_CONNECT_USE_MAX_WAIT,
                nullptr, nullptr, &services);
            SysFreeString(ns);
        }
    }
    if (SUCCEEDED(result)) result = CoSetProxyBlanket(services, RPC_C_AUTHN_WINNT, RPC_C_AUTHZ_NONE,
        nullptr, RPC_C_AUTHN_LEVEL_CALL, RPC_C_IMP_LEVEL_IMPERSONATE, nullptr, EOAC_NONE);
    if (SUCCEEDED(result)) {
        BSTR language = SysAllocString(L"WQL");
        BSTR query = SysAllocString(L"SELECT Identifier, Name, Value FROM Sensor WHERE SensorType = 'Temperature'");
        if (!language || !query) result = E_OUTOFMEMORY;
        else result = services->ExecQuery(language, query, WBEM_FLAG_FORWARD_ONLY | WBEM_FLAG_RETURN_IMMEDIATELY,
            nullptr, &rows);
        SysFreeString(language);
        SysFreeString(query);
    }
    if (SUCCEEDED(result)) {
        sensors.monitorStatus = L"Existing provider queried; reading freshness is not verified";
        const auto start = std::chrono::steady_clock::now();
        for (unsigned index = 0; index < 128; ++index) {
            IWbemClassObject* row = nullptr;
            ULONG count = 0;
            result = rows->Next(250, 1, &row, &count);
            if (FAILED(result)) { sensors.monitorStatus = L"Provider enumeration failed: " + hex_error(result); break; }
            if (!count) {
                if (result == WBEM_S_TIMEDOUT) sensors.monitorStatus = L"Provider timed out; partial data only";
                break;
            }
            const auto value = variant_number(row, L"Value");
            const auto kind = sensor_kind(variant_string(row, L"Identifier"));
            if (value && kind == SensorKind::Cpu && absolute_temperature_name(variant_string(row, L"Name")))
                take_hottest(sensors.cpu, *value);
            if (value && kind == SensorKind::Gpu) take_hottest(sensors.gpu, *value);
            row->Release();
            if (std::chrono::steady_clock::now() - start > std::chrono::seconds(2)) {
                sensors.monitorStatus = L"Enumeration budget reached; partial data only";
                break;
            }
        }
    } else if (result == static_cast<HRESULT>(WBEM_E_INVALID_NAMESPACE) || result == static_cast<HRESULT>(WBEM_E_INVALID_CLASS))
        sensors.monitorStatus = L"No existing LibreHardwareMonitor temperature provider";
    else sensors.monitorStatus = L"Provider unavailable: " + hex_error(result);
    if (sensors.gpu) sensors.gpuSource = L"Existing LibreHardwareMonitor provider";
    if (rows) rows->Release();
    if (services) services->Release();
    if (locator) locator->Release();
    CoUninitialize();
}

inline void inspect_nvml(SensorResult& sensors) {
    using namespace sensor_detail;
    wchar_t system[MAX_PATH]{};
    HMODULE library = nullptr;
    if (GetSystemDirectoryW(system, MAX_PATH)) {
        const auto path = std::wstring(system) + L"\\nvml.dll";
        library = LoadLibraryExW(path.c_str(), nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
    }
    if (!library) {
        PWSTR programFiles = nullptr;
        if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_ProgramFiles, 0, nullptr, &programFiles))) {
            const auto path = std::wstring(programFiles) + L"\\NVIDIA Corporation\\NVSMI\\nvml.dll";
            library = LoadLibraryExW(path.c_str(), nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
            CoTaskMemFree(programFiles);
        }
    }
    if (!library) { sensors.nvmlStatus = L"Installed NVML library not found in trusted vendor locations"; return; }
    using Init = int(__cdecl*)();
    using Count = int(__cdecl*)(unsigned*);
    using GetDevice = int(__cdecl*)(unsigned, void**);
    using GetTemperature = int(__cdecl*)(void*, unsigned, unsigned*);
    const auto init = library_function<Init>(library, "nvmlInit_v2");
    const auto shutdown = library_function<Init>(library, "nvmlShutdown");
    const auto count = library_function<Count>(library, "nvmlDeviceGetCount_v2");
    const auto device = library_function<GetDevice>(library, "nvmlDeviceGetHandleByIndex_v2");
    const auto getTemp = library_function<GetTemperature>(library, "nvmlDeviceGetTemperature");
    if (!init || !shutdown || !count || !device || !getTemp) {
        sensors.nvmlStatus = L"Installed NVML does not expose the required temperature interface";
        FreeLibrary(library);
        return;
    }
    const int initialized = init();
    if (initialized != 0) {
        sensors.nvmlStatus = L"NVML initialization failed (code " + std::to_wstring(initialized) + L")";
        FreeLibrary(library);
        return;
    }
    unsigned total = 0;
    const int enumeration = count(&total);
    std::optional<double> hottest;
    if (enumeration == 0) {
        for (unsigned i = 0; i < (std::min)(total, 16u); ++i) {
            void* handle = nullptr;
            unsigned value = 0;
            if (device(i, &handle) == 0 && getTemp(handle, 0, &value) == 0)
                take_hottest(hottest, static_cast<double>(value));
        }
    }
    shutdown();
    FreeLibrary(library);
    if (hottest) {
        sensors.gpu = hottest;
        sensors.gpuSource = L"NVIDIA NVML (hottest accessible GPU)";
        sensors.nvmlStatus = L"Temperature read successfully";
    } else sensors.nvmlStatus = enumeration == 0 ? L"No accessible GPU temperature (device asleep or unsupported is possible)" :
        L"NVML device enumeration failed (code " + std::to_wstring(enumeration) + L")";
}

inline void inspect_nvapi(SensorResult& sensors) {
    using namespace sensor_detail;
    if (sensors.gpu && sensors.gpuSource.find(L"NVML") != std::wstring::npos) {
        sensors.nvapiStatus = L"Not queried; NVML provided GPU temperature";
        return;
    }
    wchar_t system[MAX_PATH]{};
    if (!GetSystemDirectoryW(system, MAX_PATH)) {
        sensors.nvapiStatus = L"Windows system directory unavailable";
        return;
    }
    const auto path = std::wstring(system) + L"\\nvapi64.dll";
    HMODULE library = LoadLibraryExW(path.c_str(), nullptr,
        LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!library) {
        sensors.nvapiStatus = L"Installed NVIDIA NVAPI library unavailable";
        return;
    }
    struct ThermalSensor { int controller, minimum, maximum, current, target; };
    struct ThermalSettings { unsigned version, count; ThermalSensor sensor[3]; };
    static_assert(sizeof(ThermalSettings) == 68, "NVIDIA thermal ABI size");
    using Query = void* (__cdecl*)(unsigned);
    using Initialize = int(__cdecl*)();
    using Enumerate = int(__cdecl*)(void**, unsigned*);
    using ReadThermal = int(__cdecl*)(void*, unsigned, ThermalSettings*);
    const auto query = library_function<Query>(library, "nvapi_QueryInterface");
    Initialize initialize = nullptr, unload = nullptr;
    Enumerate enumerate = nullptr;
    ReadThermal thermal = nullptr;
    auto resolve = [&](auto& target, unsigned identifier) {
        if (query) { const auto address = query(identifier); std::memcpy(&target, &address, sizeof(target)); }
    };
    resolve(initialize, 0x0150e828u);
    resolve(unload, 0xd22bdd7eu);
    resolve(enumerate, 0xe5ac921fu);
    resolve(thermal, 0xe3640a56u);
    if (!initialize || !unload || !enumerate || !thermal) {
        sensors.nvapiStatus = L"Required NVIDIA NVAPI interface unavailable";
        FreeLibrary(library);
        return;
    }
    const int initialized = initialize();
    if (initialized != 0) {
        sensors.nvapiStatus = L"NVAPI initialization failed (code " + std::to_wstring(initialized) + L")";
        FreeLibrary(library);
        return;
    }
    void* handles[64]{};
    unsigned count = 0;
    const int enumerated = enumerate(handles, &count);
    std::optional<double> hottest;
    if (enumerated == 0) {
        for (unsigned index = 0; index < (std::min)(count, 64u); ++index) {
            ThermalSettings settings{};
            settings.version = static_cast<unsigned>(sizeof(settings)) | (2u << 16);
            if (thermal(handles[index], 15u, &settings) != 0) continue;
            for (unsigned sensor = 0; sensor < (std::min)(settings.count, 3u); ++sensor) {
                if (settings.sensor[sensor].target == 1)
                    take_hottest(hottest, settings.sensor[sensor].current);
            }
        }
    }
    unload();
    FreeLibrary(library);
    if (hottest) {
        sensors.gpu = hottest;
        sensors.gpuSource = L"NVIDIA NVAPI (hottest accessible GPU core)";
        sensors.nvapiStatus = L"Temperature read successfully";
    } else sensors.nvapiStatus = enumerated == 0 ? L"No valid GPU core temperature returned" :
        L"NVAPI device enumeration failed (code " + std::to_wstring(enumerated) + L")";
}

inline GpuPowerState nvidia_gpu_power_state() {
    static constexpr GUID DisplayClass{
        0x4d36e968u, 0xe325u, 0x11ceu, {0xbf, 0xc1, 0x08, 0x00, 0x2b, 0xe1, 0x03, 0x18}};
    const HDEVINFO devices = SetupDiGetClassDevsW(&DisplayClass, nullptr, nullptr, DIGCF_PRESENT);
    if (devices == INVALID_HANDLE_VALUE) return GpuPowerState::Unknown;
    GpuPowerState state = GpuPowerState::Unknown;
    for (DWORD index = 0; index < 32; ++index) {
        SP_DEVINFO_DATA info{};
        info.cbSize = sizeof(info);
        if (!SetupDiEnumDeviceInfo(devices, index, &info)) break;
        wchar_t hwIds[1024]{};
        DWORD kind = 0, bytes = 0;
        if (!SetupDiGetDeviceRegistryPropertyW(devices, &info, SPDRP_HARDWAREID, &kind,
            reinterpret_cast<BYTE*>(hwIds), sizeof(hwIds) - sizeof(wchar_t), &bytes))
            continue;
        const std::size_t chars = (std::min)(static_cast<std::size_t>(bytes / sizeof(wchar_t)), std::size_t{1023});
        std::wstring lowerIds(hwIds, chars);
        for (auto& ch : lowerIds) ch = static_cast<wchar_t>(std::towlower(ch));
        if (lowerIds.find(L"ven_10de") == std::wstring::npos) continue;

        CM_POWER_DATA power{};
        DWORD powerBytes = 0;
        if (SetupDiGetDeviceRegistryPropertyW(devices, &info, SPDRP_DEVICE_POWER_DATA, nullptr,
            reinterpret_cast<BYTE*>(&power), sizeof(power), &powerBytes) &&
            powerBytes >= sizeof(CM_POWER_DATA)) {
            if (power.PD_MostRecentPowerState == PowerDeviceD0) {
                state = GpuPowerState::Awake;
                break;
            }
            state = GpuPowerState::Asleep;
        }
    }
    SetupDiDestroyDeviceInfoList(devices);
    return state;
}

// Strictly scoped to verified Y700 80NV / CDCN54WW TZ00 (TZ01 is a ~4.5 C stub).
inline std::optional<double> query_tz00_wmi(const wchar_t* nsName, const wchar_t* wql,
                                            const wchar_t* nameProp, const wchar_t* tempProp, long timeoutMs) {
    using namespace sensor_detail;
    const HRESULT initialized = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    if (FAILED(initialized)) return std::nullopt;
    IWbemLocator* locator = nullptr;
    IWbemServices* services = nullptr;
    IEnumWbemClassObject* rows = nullptr;
    std::optional<double> reading;
    HRESULT result = CoCreateInstance(CLSID_WbemLocator, nullptr, CLSCTX_INPROC_SERVER, IID_IWbemLocator,
        reinterpret_cast<void**>(&locator));
    if (SUCCEEDED(result)) {
        BSTR ns = SysAllocString(nsName);
        if (!ns) result = E_OUTOFMEMORY;
        else {
            result = locator->ConnectServer(ns, nullptr, nullptr, nullptr, WBEM_FLAG_CONNECT_USE_MAX_WAIT,
                nullptr, nullptr, &services);
            SysFreeString(ns);
        }
    }
    if (SUCCEEDED(result)) result = CoSetProxyBlanket(services, RPC_C_AUTHN_WINNT, RPC_C_AUTHZ_NONE,
        nullptr, RPC_C_AUTHN_LEVEL_CALL, RPC_C_IMP_LEVEL_IMPERSONATE, nullptr, EOAC_NONE);
    if (SUCCEEDED(result)) {
        BSTR language = SysAllocString(L"WQL");
        BSTR query = SysAllocString(wql);
        if (!language || !query) result = E_OUTOFMEMORY;
        else result = services->ExecQuery(language, query, WBEM_FLAG_FORWARD_ONLY | WBEM_FLAG_RETURN_IMMEDIATELY,
            nullptr, &rows);
        SysFreeString(language);
        SysFreeString(query);
    }
    if (SUCCEEDED(result)) {
        for (unsigned index = 0; index < 32; ++index) {
            IWbemClassObject* row = nullptr;
            ULONG count = 0;
            result = rows->Next(timeoutMs, 1, &row, &count);
            if (FAILED(result) || !count) break;
            std::wstring name = variant_string(row, nameProp);
            for (auto& ch : name) ch = static_cast<wchar_t>(std::towlower(ch));
            if (name.find(L"tz00") != std::wstring::npos) {
                VARIANT value, num;
                VariantInit(&value);
                VariantInit(&num);
                if (SUCCEEDED(row->Get(tempProp, 0, &value, nullptr, nullptr)) &&
                    value.vt != VT_EMPTY && value.vt != VT_NULL &&
                    SUCCEEDED(VariantChangeType(&num, &value, 0, VT_R8))) {
                    reading = temperature(num.dblVal / 10.0 - 273.15);
                }
                VariantClear(&num);
                VariantClear(&value);
                row->Release();
                break;
            }
            row->Release();
        }
    }
    if (rows) rows->Release();
    if (services) services->Release();
    if (locator) locator->Release();
    CoUninitialize();
    return reading;
}

inline std::optional<double> read_y700_acpi_tz00() {
    if (const auto acpi = query_tz00_wmi(
            L"ROOT\\WMI",
            L"SELECT InstanceName, CurrentTemperature FROM MSAcpi_ThermalZoneTemperature",
            L"InstanceName", L"CurrentTemperature", 2000)) {
        return acpi;
    }
    return query_tz00_wmi(
        L"ROOT\\CIMV2",
        L"SELECT Name, HighPrecisionTemperature FROM Win32_PerfFormattedData_Counters_ThermalZoneInformation",
        L"Name", L"HighPrecisionTemperature", 2500);
}

inline SensorResult read_readonly_sensors(bool allowGpuWake = false, bool allowY700Tz00 = false) {
    SensorResult sensors;
    inspect_monitor(sensors);
    if (!sensors.cpu && allowY700Tz00) {
        if (const auto tz = read_y700_acpi_tz00()) {
            sensors.cpu = tz;
            sensors.cpuIsAcpiTz00 = true;
        }
    }
    if (!allowGpuWake && nvidia_gpu_power_state() == GpuPowerState::Asleep) {
        sensors.gpuAsleep = true;
        sensors.nvmlStatus = L"Skipped; NVIDIA GPU is asleep (Optimus D3)";
        sensors.nvapiStatus = L"Skipped; NVIDIA GPU is asleep (Optimus D3)";
        return sensors;
    }
    inspect_nvml(sensors);
    inspect_nvapi(sensors);
    return sensors;
}
}
