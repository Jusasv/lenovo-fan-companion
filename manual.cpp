// MIT; see LICENSE and THIRD_PARTY_NOTICES.md. Native Y700 cooling companion (Preview 0.4).
#include <windows.h>
#include <dwmapi.h>
#include <shellapi.h>
#include <uxtheme.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <cwchar>
#include <iomanip>
#include <memory>
#include <optional>
#include <sstream>
#include <string>
#include "gamezone_cooling.h"
#include "gamezone_readonly.h"
#include "manual_rules.h"
#include "sensors_readonly.h"

namespace {
constexpr int Normal = 101, Boost = 102, Stop = 103, Open = 104, Exit = 105, Hide = 106, CopyHistory = 107;
constexpr int HistoryEdit = 108, Turbo = 109, Quiet = 110, ResetStats = 111, RefreshTelemetry = 112;
constexpr int QuietDec = 113, QuietInc = 114, TurboDec = 115, TurboInc = 116;
constexpr UINT Completed = WM_APP + 1, TrayEvent = WM_APP + 2, RequestExit = WM_APP + 3;
constexpr UINT CommandFinished = WM_APP + 4, PhaseChanged = WM_APP + 5, TelemetryUpdated = WM_APP + 6;
constexpr UINT_PTR SmokeTimer = 1, PendingTimer = 2, TelemetryTimer = 3, ResumeTimer = 4;
constexpr wchar_t WindowClass[] = L"LenovoFanCompanion.Manual";

// Dark slate palette (pure native Win32, zero external UI framework).
constexpr COLORREF BgWindow = RGB(15, 20, 26);
constexpr COLORREF BgCard = RGB(23, 31, 40);
constexpr COLORREF BgInput = RGB(13, 18, 24);
constexpr COLORREF BorderCard = RGB(40, 54, 70);
constexpr COLORREF BarTrack = RGB(31, 43, 56);
constexpr COLORREF TextPrimary = RGB(238, 244, 250);
constexpr COLORREF TextSecondary = RGB(144, 164, 184);
constexpr COLORREF TextMuted = RGB(104, 124, 144);
constexpr COLORREF AccentTeal = RGB(45, 212, 191);
constexpr COLORREF AccentAmber = RGB(245, 158, 11);
constexpr COLORREF AccentBlue = RGB(56, 189, 248);
constexpr COLORREF AccentRed = RGB(248, 113, 113);

struct TelemetrySnapshot {
    std::optional<unsigned> fan1, fan2;
    std::optional<double> cpu, gpu;
    bool gpuAsleep = false;
    bool cpuIsAcpiTz00 = false;
    std::wstring gpuSource;
    HRESULT rpmError = S_OK;
    bool queried = false;
};

HWND mainWindow{}, normalButton{}, turboButton{}, quietButton{}, boostButton{}, stopButton{}, historyWindow{};
HWND hideButton{}, copyButton{}, resetButton{}, refreshButton{}, exitButton{};
HWND quietDecBtn{}, quietIncBtn{}, turboDecBtn{}, turboIncBtn{};
HANDLE stopEvent{};
bool active = false, activeSilent = false, closeAfter = false, eligible = false;
companion::AutoPowerState autoState;
bool autoEndedByClick = false; // Shown again when the click's own command finishes.
companion::ManualAction activeAction = companion::ManualAction::Normal;
companion::ManualRecovery recovery;
companion::AutoPolicy autoPolicy;
companion::TelemetryStats stats;
companion::SessionHistory history;
unsigned phase = 2;
HFONT bodyFont{}, headingFont{}, subFont{}, labelFont{}, valueFont{}, buttonFont{}, monoFont{};
HBRUSH inputBrush{};
HICON appIcon{};
NOTIFYICONDATAW tray{};
bool trayAvailable = false;
UINT taskbarCreated{};
std::wstring lastStatus;
std::wstring detectedModel, detectedBios;
TelemetrySnapshot lastTelemetry;
std::atomic_bool telemetryPolling{false};
std::atomic_bool appClosing{false};
bool smokeTest = false;
bool recoverySmoke = false;
int recoverySmokePhase = 0;
std::atomic_bool simulatedNormalFailure{true};
std::atomic_bool simulatedTurboOffFailure{true};
std::atomic_uint commandAttempts{0};

int dpi_scale(HWND window, int value) {
    const UINT dpi = window ? GetDpiForWindow(window) : GetDpiForSystem();
    return MulDiv(value, static_cast<int>(dpi), 96);
}

std::wstring hex_code(unsigned code) {
    std::wostringstream out;
    out << L"0x" << std::hex << std::uppercase << code;
    return out.str();
}

std::wstring format_temp(double value) {
    std::wostringstream out;
    out << std::fixed << std::setprecision(1) << value << L" \u00B0C";
    return out.str();
}

std::wstring format_temp_short(double value) {
    std::wostringstream out;
    out << std::fixed << std::setprecision(1) << value << L"\u00B0";
    return out.str();
}

std::wstring history_text() {
    std::wstring text;
    for (const auto& entry : history.entries()) text += entry + L"\r\n";
    return text;
}

void record(const std::wstring& text) {
    SYSTEMTIME time{};
    GetLocalTime(&time);
    wchar_t stamp[16]{};
    swprintf_s(stamp, L"%02u:%02u:%02u  ", static_cast<unsigned>(time.wHour),
        static_cast<unsigned>(time.wMinute), static_cast<unsigned>(time.wSecond));
    history.add(stamp + text);
    if (historyWindow) {
        SetWindowTextW(historyWindow, history_text().c_str());
        SendMessageW(historyWindow, EM_SETSEL, static_cast<WPARAM>(-1), static_cast<LPARAM>(-1));
        SendMessageW(historyWindow, EM_SCROLLCARET, 0, 0);
    }
}

std::wstring error_text(unsigned error) {
    if (error == ERROR_ACCESS_DENIED || error == static_cast<unsigned>(E_ACCESSDENIED) ||
        error == static_cast<unsigned>(WBEM_E_ACCESS_DENIED))
        return L"Access denied by Windows / WMI.";
    if (error == ERROR_SHARING_VIOLATION) return L"Driver busy; close other fan utilities.";
    if (error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND) return L"Lenovo driver interface not found.";
    if (error == ERROR_TIMEOUT) return L"Provider timed out waiting for result.";
    if (error == ERROR_NOT_SUPPORTED) return L"Model/BIOS outside verified 80NV / CDCN54WW scope.";
    if (error == static_cast<unsigned>(WBEM_E_INVALID_METHOD)) return L"Expected GameZone WMI method or GUID did not match.";
    if (error == static_cast<unsigned>(WBEM_E_NOT_FOUND)) return L"Lenovo GameZone WMI instance not found.";
    if (error >= 0x80000000u) return L"WMI / COM error " + hex_code(error) + L".";
    wchar_t message[256]{};
    FormatMessageW(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, nullptr, error, 0, message, 256, nullptr);
    std::wstring text(message);
    while (!text.empty() && (text.back() == L'\r' || text.back() == L'\n' || text.back() == L' ')) text.pop_back();
    return text.empty() ? L"Windows did not accept the command." : text;
}

std::wstring button_text(HWND button) {
    wchar_t text[128]{};
    GetWindowTextW(button, text, 128);
    return text;
}

void copy_history() {
    if (!OpenClipboard(mainWindow)) { record(L"Clipboard busy. Try Copy history again."); return; }
    const auto text = L"Lenovo Fan Companion 0.5.3 | Session history (local time)\r\nDriver/WMI acceptance is not measured fan speed.\r\n" + history_text();
    HGLOBAL storage = GlobalAlloc(GMEM_MOVEABLE, (text.size() + 1) * sizeof(wchar_t));
    bool copied = false;
    if (storage) {
        void* memory = GlobalLock(storage);
        if (memory) {
            std::memcpy(memory, text.c_str(), (text.size() + 1) * sizeof(wchar_t));
            GlobalUnlock(storage);
            if (EmptyClipboard() && SetClipboardData(CF_UNICODETEXT, storage)) { storage = nullptr; copied = true; }
        }
        if (storage) GlobalFree(storage);
    }
    CloseClipboard();
    if (!copied) record(L"History could not be copied. Try again.");
    else record(L"Session history copied to clipboard.");
}

HICON make_icon() {
    BITMAPINFO bitmap{};
    bitmap.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bitmap.bmiHeader.biWidth = 32;
    bitmap.bmiHeader.biHeight = -32;
    bitmap.bmiHeader.biPlanes = 1;
    bitmap.bmiHeader.biBitCount = 32;
    bitmap.bmiHeader.biCompression = BI_RGB;
    void* memory = nullptr;
    HBITMAP color = CreateDIBSection(nullptr, &bitmap, DIB_RGB_COLORS, &memory, nullptr, 0);
    if (!color || !memory) { if (color) DeleteObject(color); return nullptr; }
    auto* pixels = static_cast<DWORD*>(memory);
    for (int y = 0; y < 32; ++y) for (int x = 0; x < 32; ++x) {
        const double dx = x - 15.5, dy = y - 15.5;
        bool blade = dx * dx + dy * dy < 7;
        for (int part = 0; part < 3; ++part) {
            const double angle = part * 2.0943951024;
            const double u = dx * std::cos(angle) + dy * std::sin(angle) - 6;
            const double v = -dx * std::sin(angle) + dy * std::cos(angle);
            if (u * u / 25 + v * v / 10 < 1) blade = true;
        }
        pixels[y * 32 + x] = dx * dx + dy * dy > 235 ? 0u : (blade ? 0xfff0fdfau : 0xff0f766eu);
    }
    const BYTE maskBits[128]{};
    HBITMAP mask = CreateBitmap(32, 32, 1, 1, maskBits);
    ICONINFO info{};
    info.fIcon = TRUE;
    info.hbmColor = color;
    info.hbmMask = mask;
    HICON icon = mask ? CreateIconIndirect(&info) : nullptr;
    if (mask) DeleteObject(mask);
    DeleteObject(color);
    return icon;
}

void load_settings() {
    if (smokeTest) return;
    DWORD value = 0, size = sizeof(value);
    if (RegGetValueW(HKEY_CURRENT_USER, L"Software\\LenovoFanCompanion", L"QuietEnterC",
        RRF_RT_REG_DWORD, nullptr, &value, &size) == ERROR_SUCCESS) {
        autoPolicy.thresholds.quietEnterC = static_cast<int>(value);
    }
    size = sizeof(value);
    if (RegGetValueW(HKEY_CURRENT_USER, L"Software\\LenovoFanCompanion", L"TurboEnterC",
        RRF_RT_REG_DWORD, nullptr, &value, &size) == ERROR_SUCCESS) {
        autoPolicy.thresholds.turboEnterC = static_cast<int>(value);
    }
    autoPolicy.thresholds.clamp();
}

void save_settings() {
    if (smokeTest) return;
    HKEY key = nullptr;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, L"Software\\LenovoFanCompanion", 0, nullptr, 0,
        KEY_SET_VALUE, nullptr, &key, nullptr) == ERROR_SUCCESS) {
        const DWORD q = static_cast<DWORD>(autoPolicy.thresholds.quietEnterC);
        const DWORD t = static_cast<DWORD>(autoPolicy.thresholds.turboEnterC);
        RegSetValueExW(key, L"QuietEnterC", 0, REG_DWORD, reinterpret_cast<const BYTE*>(&q), sizeof(q));
        RegSetValueExW(key, L"TurboEnterC", 0, REG_DWORD, reinterpret_cast<const BYTE*>(&t), sizeof(t));
        RegCloseKey(key);
    }
}

void update_tip() {
    std::wstring tip = L"Lenovo Fan Companion";
    tip += companion::tray_mode_tag(autoState, recovery.turboActive);
    if (lastTelemetry.fan1 && lastTelemetry.fan2) {
        tip += L" | " + std::to_wstring(*lastTelemetry.fan1) + L"/" + std::to_wstring(*lastTelemetry.fan2) + L" RPM";
    }
    if (const auto hottest = companion::QuietPolicy::hottest_temp(lastTelemetry.cpu, lastTelemetry.gpu)) {
        tip += L" | " + format_temp_short(*hottest);
    }
    wcsncpy_s(tray.szTip, tip.c_str(), _TRUNCATE);
    if (trayAvailable) Shell_NotifyIconW(NIM_MODIFY, &tray);
}

void status(const std::wstring& text) {
    lastStatus = text;
    update_tip();
    if (mainWindow) InvalidateRect(mainWindow, nullptr, FALSE);
}

bool should_poll_telemetry() {
    if (smokeTest || !eligible || !mainWindow || appClosing.load()) return false;
    return IsWindowVisible(mainWindow) != FALSE || autoState.enabled;
}

DWORD WINAPI telemetry_worker(void*) {
    auto* snapshot = new TelemetrySnapshot();
    const auto fans = companion::read_gamezone_fans(detectedModel, detectedBios);
    snapshot->fan1 = fans.first;
    snapshot->fan2 = fans.second;
    snapshot->rpmError = fans.error;
    const bool verifiedY700 = companion::manual_target(detectedModel, detectedBios);
    const auto sensors = companion::read_readonly_sensors(false, verifiedY700);
    snapshot->cpu = sensors.cpu;
    snapshot->gpu = sensors.gpu;
    snapshot->gpuAsleep = sensors.gpuAsleep;
    snapshot->cpuIsAcpiTz00 = sensors.cpuIsAcpiTz00;
    snapshot->gpuSource = sensors.gpuSource;
    snapshot->queried = true;
    if (appClosing.load() || !mainWindow || !PostMessageW(mainWindow, TelemetryUpdated, 0, reinterpret_cast<LPARAM>(snapshot))) {
        delete snapshot;
        telemetryPolling.store(false);
    }
    return 0;
}

void request_telemetry_refresh() {
    if (smokeTest || !eligible || appClosing.load()) return;
    if (telemetryPolling.exchange(true)) return;
    HANDLE thread = CreateThread(nullptr, 0, telemetry_worker, nullptr, 0, nullptr);
    if (thread) CloseHandle(thread);
    else telemetryPolling.store(false);
}

void sync_telemetry_timer() {
    if (!mainWindow) return;
    if (should_poll_telemetry()) {
        SetTimer(mainWindow, TelemetryTimer, 2000, nullptr);
        request_telemetry_refresh();
    } else {
        KillTimer(mainWindow, TelemetryTimer);
    }
}

void show_window() {
    ShowWindow(mainWindow, SW_RESTORE);
    SetForegroundWindow(mainWindow);
    sync_telemetry_timer();
}

void hide_window() {
    ShowWindow(mainWindow, SW_HIDE);
    sync_telemetry_timer();
}

bool add_tray() {
    tray.cbSize = sizeof(tray);
    tray.hWnd = mainWindow;
    tray.uID = 1;
    tray.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP | NIF_SHOWTIP;
    tray.uCallbackMessage = TrayEvent;
    tray.hIcon = appIcon ? appIcon : LoadIconW(nullptr, IDI_APPLICATION);
    update_tip();
    trayAvailable = Shell_NotifyIconW(NIM_ADD, &tray) != FALSE;
    if (trayAvailable) {
        tray.uVersion = NOTIFYICON_VERSION_4;
        Shell_NotifyIconW(NIM_SETVERSION, &tray);
    }
    return trayAvailable;
}

void tray_menu() {
    HMENU menu = CreatePopupMenu();
    if (!menu) return;
    const UINT normalFlags = eligible && !active ? MF_ENABLED : MF_GRAYED;
    const bool turboOffAvail = recovery.can_turbo_off(eligible, active);
    const UINT turboFlags = (turboOffAvail || recovery.can_turbo(eligible, active)) ? MF_ENABLED : MF_GRAYED;
    const wchar_t* turboLabel = recovery.turboOffRequired ? L"Retry Turbo Off"
                              : (recovery.turboActive ? L"Turbo: ON (turn off)" : L"Turbo: OFF (turn on)");
    const UINT quietFlags = (eligible && !active && !recovery.needs_recovery() && (autoState.enabled || !recovery.turboActive)) ? MF_ENABLED : MF_GRAYED;
    const UINT boostFlags = recovery.can_boost(eligible, active) ? MF_ENABLED : MF_GRAYED;

    AppendMenuW(menu, MF_STRING, Open, L"Open Lenovo Fan Companion");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING | normalFlags, Normal, L"Normal cooling");
    AppendMenuW(menu, MF_STRING | turboFlags | (recovery.turboActive ? MF_CHECKED : 0u), Turbo, turboLabel);
    AppendMenuW(menu, MF_STRING | quietFlags | (autoState.enabled ? MF_CHECKED : 0u), Quiet,
        autoState.enabled ? L"Auto mode: ON (turn off)" : L"Auto mode: OFF (turn on)");
    AppendMenuW(menu, MF_STRING | boostFlags, Boost, L"Boost test (3 sec)");
    AppendMenuW(menu, MF_STRING | (active ? MF_ENABLED : MF_GRAYED), Stop, L"Stop test / restore");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, Exit, L"Exit");
    SetMenuDefaultItem(menu, Open, FALSE);
    POINT position{};
    GetCursorPos(&position);
    SetForegroundWindow(mainWindow);
    const auto action = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON,
        position.x, position.y, 0, mainWindow, nullptr);
    DestroyMenu(menu);
    if (action) PostMessageW(mainWindow, WM_COMMAND, action, 0);
    PostMessageW(mainWindow, WM_NULL, 0, 0);
    Shell_NotifyIconW(NIM_SETFOCUS, &tray);
}

std::wstring registry_text(const wchar_t* key) {
    wchar_t value[256]{};
    DWORD size = sizeof(value);
    if (RegGetValueW(HKEY_LOCAL_MACHINE, L"HARDWARE\\DESCRIPTION\\System\\BIOS", key,
        RRF_RT_REG_SZ, nullptr, value, &size) != ERROR_SUCCESS) return {};
    return value;
}

unsigned send_mode(unsigned mode) {
    ++commandAttempts;
    if (smokeTest) {
        if (recoverySmoke) return mode == 0 && simulatedNormalFailure.load() ? ERROR_GEN_FAILURE : ERROR_SUCCESS;
        return ERROR_ACCESS_DENIED;
    }
    // No state query: the reference query calibrates by changing mode.
    HANDLE driver = CreateFileW(L"\\\\.\\EnergyDrv", GENERIC_WRITE, 0, nullptr,
        OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (driver == INVALID_HANDLE_VALUE) return GetLastError();
    DWORD input[3]{6, 1, mode}, returned = 0;
    const BOOL accepted = DeviceIoControl(driver, 0x831020C0u, input, sizeof(input),
        nullptr, 0, &returned, nullptr);
    const DWORD error = accepted ? ERROR_SUCCESS : GetLastError();
    CloseHandle(driver);
    return error;
}

unsigned send_turbo(unsigned enable) {
    ++commandAttempts;
    if (smokeTest) {
        if (recoverySmoke) return enable == 0 && simulatedTurboOffFailure.load() ? ERROR_GEN_FAILURE : ERROR_SUCCESS;
        return ERROR_ACCESS_DENIED;
    }
    return companion::set_gamezone_cooling(detectedModel, detectedBios, enable != 0);
}

struct Request {
    companion::ManualAction action;
    companion::ManualOutcome outcome;
    bool silent = false;
};

struct CommandResult {
    companion::ManualAction action;
    unsigned mode;
    unsigned error;
    ULONGLONG milliseconds;
    bool silent = false;
};

DWORD WINAPI worker(void* parameter) {
    auto* request = static_cast<Request*>(parameter);
    const auto action = request->action;
    const bool silent = request->silent;
    const bool isTurbo = action == companion::ManualAction::TurboOn ||
                         action == companion::ManualAction::TurboOff ||
                         action == companion::ManualAction::TurboExperiment;
    auto send = [action, isTurbo, silent](unsigned mode) {
        if (!silent) PostMessageW(mainWindow, PhaseChanged, mode, static_cast<LPARAM>(action));
        const ULONGLONG began = GetTickCount64();
        const unsigned error = isTurbo ? send_turbo(mode) : send_mode(mode);
        auto* result = new CommandResult{action, mode, error, GetTickCount64() - began, silent};
        if (!PostMessageW(mainWindow, CommandFinished, 0, reinterpret_cast<LPARAM>(result))) delete result;
        return error;
    };

    if (action == companion::ManualAction::TurboOn) {
        request->outcome.requestedError = send(1u);
    } else if (action == companion::ManualAction::TurboOff) {
        request->outcome.requestedError = send(0u);
    } else {
        const bool isElevated = action == companion::ManualAction::DustBoost || action == companion::ManualAction::TurboExperiment;
        const DWORD waitMs = action == companion::ManualAction::TurboExperiment ? 5000u : 3000u;
        request->outcome = companion::manual_sequence(isElevated, send, [action, waitMs] {
            PostMessageW(mainWindow, PhaseChanged, 2, static_cast<LPARAM>(action));
            if (!smokeTest) WaitForSingleObject(stopEvent, waitMs);
        });
    }
    PostMessageW(mainWindow, Completed, 0, reinterpret_cast<LPARAM>(request));
    return 0;
}

void buttons() {
    EnableWindow(normalButton, eligible && !active);
    const bool turboOffAvail = recovery.can_turbo_off(eligible, active);
    const wchar_t* turboText = recovery.turboOffRequired ? L"Retry Turbo Off"
                             : (recovery.turboActive ? L"Turbo: ON" : L"Turbo: OFF");
    SetWindowTextW(turboButton, turboText);
    EnableWindow(turboButton, turboOffAvail || recovery.can_turbo(eligible, active));

    SetWindowTextW(quietButton, companion::auto_button_label(autoState));
    EnableWindow(quietButton, eligible && !active && !recovery.needs_recovery() && (autoState.enabled || !recovery.turboActive));

    EnableWindow(boostButton, recovery.can_boost(eligible, active));
    EnableWindow(stopButton, active);
    if (refreshButton) EnableWindow(refreshButton, eligible && !smokeTest);

    for (HWND b : {normalButton, turboButton, quietButton, boostButton, stopButton, refreshButton,
                   quietDecBtn, quietIncBtn, turboDecBtn, turboIncBtn}) {
        if (b) InvalidateRect(b, nullptr, FALSE);
    }
}

void start_action(companion::ManualAction action, bool silent = false) {
    if (!eligible || active) return;
    if (action == companion::ManualAction::DustBoost && !recovery.can_boost(eligible, active)) return;
    if (action == companion::ManualAction::TurboOn && !recovery.can_turbo(eligible, active)) return;
    if (action == companion::ManualAction::TurboExperiment && !recovery.can_turbo(eligible, active)) return;
    if (action == companion::ManualAction::TurboOff && !recovery.can_turbo_off(eligible, active)) return;

    ResetEvent(stopEvent);
    auto request = std::make_unique<Request>();
    request->action = action;
    request->silent = silent;
    active = true;
    activeSilent = silent;
    activeAction = action;
    if (!silent) buttons();

    if (!silent) {
        if (action == companion::ManualAction::TurboOn) {
            status(L"Enabling Turbo (GameZone SetFanCooling = 1)\u2026");
        } else if (action == companion::ManualAction::TurboOff) {
            status(L"Disabling Turbo (GameZone SetFanCooling = 0)\u2026");
        } else if (action == companion::ManualAction::DustBoost) {
            status(L"Sending EnergyDrv Boost (3s). Normal follows automatically.");
        } else {
            status(L"Sending EnergyDrv Normal cooling request\u2026");
        }
    }

    HANDLE thread = CreateThread(nullptr, 0, worker, request.get(), 0, nullptr);
    if (thread) {
        recovery.requested_action(action);
        request.release();
        CloseHandle(thread);
    } else {
        active = false;
        activeSilent = false;
        buttons();
        status(L"Could not start command worker; no command sent.");
    }
}

void evaluate_auto_policy() {
    if (!autoState.enabled || active || recovery.needs_recovery()) return;
    const auto decision = autoPolicy.evaluate(autoState.enabled, autoState.stage, lastTelemetry.cpu, lastTelemetry.gpu);
    const auto hottest = companion::QuietPolicy::hottest_temp(lastTelemetry.cpu, lastTelemetry.gpu);
    if (decision == companion::AutoDecision::EngageQuiet) {
        autoState.stage = companion::AutoStage::Quiet;
        record(L"Auto -> Quiet (" + format_temp(*hottest) + L" < " + std::to_wstring(autoPolicy.thresholds.quietEnterC) + L" \u00B0C): holding Normal settle.");
        start_action(companion::ManualAction::Normal, false);
    } else if (decision == companion::AutoDecision::PulseQuiet) {
        start_action(companion::ManualAction::Normal, true);
    } else if (decision == companion::AutoDecision::ReleaseQuietHot) {
        autoState.stage = companion::AutoStage::FirmwareAuto;
        record(L"Auto -> Firmware Auto (" + format_temp(*hottest) + L" >= " + std::to_wstring(autoPolicy.thresholds.quiet_exit_c()) + L" \u00B0C).");
        status(L"Auto active: firmware cooling (" + format_temp(*hottest) + L"). Quiet <" +
               std::to_wstring(autoPolicy.thresholds.quietEnterC) + L"\u00B0C \u00B7 Turbo >=" +
               std::to_wstring(autoPolicy.thresholds.turboEnterC) + L"\u00B0C.");
        buttons();
    } else if (decision == companion::AutoDecision::EngageTurbo) {
        autoState.stage = companion::AutoStage::Turbo;
        record(L"Auto -> Turbo (" + format_temp(*hottest) + L" >= " + std::to_wstring(autoPolicy.thresholds.turboEnterC) + L" \u00B0C).");
        start_action(companion::ManualAction::TurboOn, false);
    } else if (decision == companion::AutoDecision::ReleaseTurboCool) {
        autoState.stage = companion::AutoStage::FirmwareAuto;
        record(L"Auto -> Firmware Auto (" + format_temp(*hottest) + L" <= " + std::to_wstring(autoPolicy.thresholds.turbo_exit_c()) + L" \u00B0C): disabling Turbo.");
        start_action(companion::ManualAction::TurboOff, false);
    } else if (decision == companion::AutoDecision::FallbackNoSensor) {
        const bool wasTurbo = (autoState.stage == companion::AutoStage::Turbo) || recovery.turboActive;
        autoState.stage = companion::AutoStage::FirmwareAuto;
        record(L"Auto standby: no live temperature sensor; firmware Auto active.");
        status(L"Auto standby: no live temperature sensor available. Firmware Auto active.");
        buttons();
        if (wasTurbo) start_action(companion::ManualAction::TurboOff, false);
    }
}

// Manual cooling clicks end Auto. Say so now, and again once the click's command finishes.
void end_auto_for_click(const wchar_t* clicked) {
    KillTimer(mainWindow, ResumeTimer);
    if (autoState.set_manual_override()) {
        autoEndedByClick = true;
        record(std::wstring(L"Auto turned OFF by clicking ") + clicked + L".");
        status(std::wstring(L"Auto turned OFF by clicking ") + clicked + L".");
        buttons();
    }
    sync_telemetry_timer();
}

void toggle_auto() {
    if (!eligible || active || recovery.needs_recovery()) return;
    if (!autoState.enabled && recovery.turboActive) return;
    if (mainWindow) KillTimer(mainWindow, ResumeTimer);
    autoState.suspended = false;
    autoState.enabled = !autoState.enabled;
    autoEndedByClick = false;
    if (!autoState.enabled) {
        const bool wasTurbo = (autoState.stage == companion::AutoStage::Turbo) || recovery.turboActive;
        autoState.stage = companion::AutoStage::FirmwareAuto;
        record(L"Auto mode disabled.");
        status(L"Auto mode disabled. Firmware Auto active.");
        buttons();
        sync_telemetry_timer();
        if (wasTurbo) start_action(companion::ManualAction::TurboOff, false);
        return;
    }
    record(L"Auto mode enabled (Quiet <" + std::to_wstring(autoPolicy.thresholds.quietEnterC) +
           L" \u00B0C, Turbo >=" + std::to_wstring(autoPolicy.thresholds.turboEnterC) + L" \u00B0C).");
    const auto hottest = companion::QuietPolicy::hottest_temp(lastTelemetry.cpu, lastTelemetry.gpu);
    if (!hottest) {
        status(L"Auto armed. Waiting for a live thermal reading.");
    } else {
        status(L"Auto active (" + format_temp(*hottest) + L"). Quiet <" +
               std::to_wstring(autoPolicy.thresholds.quietEnterC) + L"\u00B0C \u00B7 Turbo >=" +
               std::to_wstring(autoPolicy.thresholds.turboEnterC) + L"\u00B0C.");
    }
    buttons();
    sync_telemetry_timer();
    evaluate_auto_policy();
}

void draw_round_rect(HDC dc, const RECT& r, int radius, COLORREF fill, COLORREF border) {
    HBRUSH brush = CreateSolidBrush(fill);
    HPEN pen = CreatePen(PS_SOLID, 1, border);
    HGDIOBJ oldBrush = SelectObject(dc, brush);
    HGDIOBJ oldPen = SelectObject(dc, pen);
    RoundRect(dc, r.left, r.top, r.right, r.bottom, radius, radius);
    SelectObject(dc, oldBrush);
    SelectObject(dc, oldPen);
    DeleteObject(brush);
    DeleteObject(pen);
}

void draw_button(const DRAWITEMSTRUCT* item) {
    HDC dc = item->hDC;
    RECT r = item->rcItem;
    const bool disabled = (item->itemState & ODS_DISABLED) != 0;
    const bool pressed = (item->itemState & ODS_SELECTED) != 0;
    const bool focused = (item->itemState & ODS_FOCUS) != 0;
    const int id = static_cast<int>(item->CtlID);

    COLORREF fill = RGB(30, 41, 54);
    COLORREF border = RGB(52, 70, 90);
    COLORREF text = TextPrimary;

    if (disabled) {
        fill = RGB(20, 27, 34);
        border = RGB(33, 44, 57);
        text = RGB(84, 102, 120);
    } else if (id == Normal) {
        fill = pressed ? RGB(15, 118, 110) : RGB(19, 78, 74);
        border = AccentTeal;
        text = RGB(240, 253, 250);
    } else if (id == Turbo) {
        if (recovery.turboOffRequired) {
            fill = pressed ? RGB(153, 27, 27) : RGB(127, 29, 29);
            border = AccentRed;
            text = RGB(254, 242, 242);
        } else if (recovery.turboActive) {
            fill = pressed ? RGB(217, 119, 6) : RGB(180, 83, 9);
            border = RGB(252, 211, 77);
            text = RGB(255, 251, 235);
        } else {
            fill = pressed ? RGB(146, 64, 14) : RGB(92, 42, 14);
            border = AccentAmber;
            text = RGB(255, 251, 235);
        }
    } else if (id == Quiet) {
        if (autoState.enabled && autoState.stage == companion::AutoStage::Turbo) {
            fill = pressed ? RGB(217, 119, 6) : RGB(180, 83, 9);
            border = RGB(252, 211, 77);
            text = RGB(255, 251, 235);
        } else if (autoState.enabled && autoState.stage == companion::AutoStage::Quiet) {
            fill = pressed ? RGB(2, 132, 199) : RGB(12, 74, 110);
            border = RGB(125, 211, 252);
            text = RGB(240, 249, 255);
        } else if (autoState.enabled) {
            fill = pressed ? RGB(30, 64, 102) : RGB(22, 54, 82);
            border = AccentBlue;
            text = RGB(224, 242, 254);
        } else {
            fill = pressed ? RGB(30, 50, 72) : RGB(24, 38, 54);
            border = RGB(56, 110, 148);
            text = TextPrimary;
        }
    } else if (id == QuietDec || id == QuietInc || id == TurboDec || id == TurboInc) {
        fill = pressed ? RGB(42, 58, 76) : RGB(28, 39, 52);
        border = RGB(56, 74, 96);
        text = TextPrimary;
    } else if (id == Boost) {
        fill = pressed ? RGB(42, 56, 74) : RGB(30, 41, 54);
        border = RGB(74, 96, 120);
        text = TextPrimary;
    } else if (id == Stop) {
        fill = pressed ? RGB(153, 27, 27) : RGB(127, 29, 29);
        border = AccentRed;
        text = RGB(254, 242, 242);
    } else if (id == Exit) {
        fill = pressed ? RGB(68, 32, 38) : RGB(36, 26, 30);
        border = RGB(120, 58, 66);
        text = RGB(252, 200, 204);
    } else {
        fill = pressed ? RGB(39, 53, 68) : RGB(26, 35, 46);
        border = RGB(54, 72, 92);
        text = TextPrimary;
    }

    if (focused && !disabled) border = TextPrimary;

    const bool footer = (id == Hide || id == CopyHistory || id == ResetStats || id == RefreshTelemetry || id == Exit);
    HBRUSH back = CreateSolidBrush(footer ? BgWindow : BgCard);
    FillRect(dc, &r, back);
    DeleteObject(back);

    draw_round_rect(dc, r, dpi_scale(mainWindow, 8), fill, border);

    wchar_t caption[128]{};
    GetWindowTextW(item->hwndItem, caption, 128);
    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, text);
    HGDIOBJ oldFont = SelectObject(dc, buttonFont);
    DrawTextW(dc, caption, -1, &r, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
    SelectObject(dc, oldFont);
}

void draw_metric_card(HDC dc, HWND window, const RECT& card, const wchar_t* title,
                      const std::wstring& valueText, COLORREF valueColor,
                      double ratio, COLORREF barColor, const std::wstring& footerText) {
    auto s = [window](int v) { return dpi_scale(window, v); };
    draw_round_rect(dc, card, s(10), BgCard, BorderCard);
    SetBkMode(dc, TRANSPARENT);

    HGDIOBJ oldFont = SelectObject(dc, labelFont);
    SetTextColor(dc, TextSecondary);
    RECT labelRect{card.left + s(14), card.top + s(10), card.right - s(14), card.top + s(26)};
    DrawTextW(dc, title, -1, &labelRect, DT_LEFT | DT_SINGLELINE | DT_NOPREFIX);

    SelectObject(dc, valueFont);
    SetTextColor(dc, valueColor);
    RECT valRect{card.left + s(14), card.top + s(28), card.right - s(14), card.top + s(60)};
    DrawTextW(dc, valueText.c_str(), -1, &valRect, DT_LEFT | DT_SINGLELINE | DT_NOPREFIX);

    RECT track{card.left + s(14), card.top + s(66), card.right - s(14), card.top + s(71)};
    draw_round_rect(dc, track, s(3), BarTrack, BarTrack);
    if (ratio > 0.0) {
        const int fillW = (std::max)(s(5), static_cast<int>((track.right - track.left) * ratio));
        RECT bar{track.left, track.top, (std::min)(track.right, track.left + fillW), track.bottom};
        draw_round_rect(dc, bar, s(3), barColor, barColor);
    }

    SelectObject(dc, subFont);
    SetTextColor(dc, TextMuted);
    RECT footRect{card.left + s(14), card.top + s(76), card.right - s(14), card.bottom - s(6)};
    DrawTextW(dc, footerText.c_str(), -1, &footRect, DT_LEFT | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);
    SelectObject(dc, oldFont);
}

COLORREF temp_color(double celsius) {
    if (celsius >= 85.0) return AccentRed;
    if (celsius >= 72.0) return AccentAmber;
    if (celsius < 50.0) return AccentBlue;
    return AccentTeal;
}

void paint_window(HWND window) {
    PAINTSTRUCT ps{};
    HDC screenDc = BeginPaint(window, &ps);
    RECT client{};
    GetClientRect(window, &client);
    HDC dc = CreateCompatibleDC(screenDc);
    HBITMAP buffer = CreateCompatibleBitmap(screenDc, client.right, client.bottom);
    HGDIOBJ oldBitmap = SelectObject(dc, buffer);

    auto s = [window](int v) { return dpi_scale(window, v); };
    HBRUSH bgBrush = CreateSolidBrush(BgWindow);
    FillRect(dc, &client, bgBrush);
    DeleteObject(bgBrush);
    SetBkMode(dc, TRANSPARENT);

    // Header
    HGDIOBJ oldFont = SelectObject(dc, headingFont);
    SetTextColor(dc, TextPrimary);
    RECT titleRect{s(24), s(16), s(440), s(48)};
    DrawTextW(dc, L"Lenovo Fan Companion", -1, &titleRect, DT_LEFT | DT_SINGLELINE | DT_NOPREFIX);

    SelectObject(dc, subFont);
    SetTextColor(dc, TextSecondary);
    RECT subRect{s(24), s(48), s(470), s(68)};
    DrawTextW(dc, smokeTest ? L"TEST MODE \u00B7 Hardware access disabled"
                            : L"Manual cooling & 3-stage Auto \u00B7 v0.5.3",
              -1, &subRect, DT_LEFT | DT_SINGLELINE | DT_NOPREFIX);

    // Target badge pill (top right)
    RECT pill{client.right - s(196), s(20), client.right - s(24), s(48)};
    const COLORREF pillDot = smokeTest ? AccentAmber : (recovery.turboActive ? AccentAmber : (eligible ? AccentTeal : TextMuted));
    draw_round_rect(dc, pill, s(14), BgCard, BorderCard);
    HBRUSH dotBrush = CreateSolidBrush(pillDot);
    HPEN dotPen = CreatePen(PS_SOLID, 1, pillDot);
    HGDIOBJ oldB = SelectObject(dc, dotBrush);
    HGDIOBJ oldP = SelectObject(dc, dotPen);
    Ellipse(dc, pill.left + s(12), pill.top + s(10), pill.left + s(20), pill.top + s(18));
    SelectObject(dc, oldB);
    SelectObject(dc, oldP);
    DeleteObject(dotBrush);
    DeleteObject(dotPen);

    SelectObject(dc, labelFont);
    SetTextColor(dc, TextPrimary);
    RECT pillText{pill.left + s(26), pill.top, pill.right - s(10), pill.bottom};
    DrawTextW(dc, smokeTest ? L"TEST MODE" : (eligible ? L"80NV \u00B7 CDCN54WW" : L"UNVERIFIED"),
              -1, &pillText, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);

    // 2x2 Telemetry Grid
    const int contentW = client.right - s(48);
    const int cardGap = s(12);
    const int cardW = (contentW - cardGap) / 2;
    const int cardH = s(98);
    RECT rFan1{s(24), s(78), s(24) + cardW, s(78) + cardH};
    RECT rFan2{rFan1.right + cardGap, s(78), client.right - s(24), s(78) + cardH};
    RECT rCpu{s(24), rFan1.bottom + cardGap, s(24) + cardW, rFan1.bottom + cardGap + cardH};
    RECT rGpu{rCpu.right + cardGap, rFan1.bottom + cardGap, client.right - s(24), rFan1.bottom + cardGap + cardH};

    const bool elevated = recovery.turboActive || (active && !activeSilent &&
                                                 (activeAction == companion::ManualAction::TurboOn ||
                                                  activeAction == companion::ManualAction::DustBoost));
    const COLORREF fanBar = elevated ? AccentAmber : (autoState.enabled && autoState.stage == companion::AutoStage::Quiet ? AccentBlue : AccentTeal);

    auto rpmVal = [&](const std::optional<unsigned>& v) -> std::pair<std::wstring, COLORREF> {
        if (smokeTest) return {L"Simulated", TextMuted};
        if (!eligible) return {L"Locked", TextMuted};
        if (!lastTelemetry.queried) return {L"Reading\u2026", TextSecondary};
        if (!v) return {L"Unavailable", TextMuted};
        return {std::to_wstring(*v) + L" RPM", *v == 0u ? TextSecondary : TextPrimary};
    };
    auto tempVal = [&](const std::optional<double>& v) -> std::pair<std::wstring, COLORREF> {
        if (smokeTest) return {L"Simulated", TextMuted};
        if (!lastTelemetry.queried) return {L"Reading\u2026", TextSecondary};
        if (!v) return {L"Unavailable", TextMuted};
        return {format_temp(*v), TextPrimary};
    };

    const auto [f1Text, f1Col] = rpmVal(lastTelemetry.fan1);
    const auto [f2Text, f2Col] = rpmVal(lastTelemetry.fan2);
    const auto [cpuText, cpuCol] = tempVal(lastTelemetry.cpu);
    auto [gpuText, gpuCol] = tempVal(lastTelemetry.gpu);
    if (!smokeTest && lastTelemetry.queried && !lastTelemetry.gpu && lastTelemetry.gpuAsleep) {
        gpuText = L"Asleep (--)";
        gpuCol = TextSecondary;
    }

    std::wstring f1Foot = stats.fan1.has_values()
        ? (L"Min " + std::to_wstring(*stats.fan1.minValue) + L" \u00B7 Max " + std::to_wstring(*stats.fan1.maxValue) + L" RPM")
        : L"GameZone WMI \u00B7 read-only";
    std::wstring f2Foot = stats.fan2.has_values()
        ? (L"Min " + std::to_wstring(*stats.fan2.minValue) + L" \u00B7 Max " + std::to_wstring(*stats.fan2.maxValue) + L" RPM")
        : L"Live while open \u00B7 paused in tray";
    const wchar_t* cpuTitle = lastTelemetry.cpuIsAcpiTz00 ? L"THERMAL ZONE \u00B7 ACPI TZ00" : L"CPU TEMPERATURE";
    const wchar_t* cpuSourceTag = lastTelemetry.cpuIsAcpiTz00 ? L" \u00B7 ACPI TZ00" : L" \u00B7 LHM WMI";
    std::wstring cpuFoot = stats.cpu.has_values()
        ? (L"Min " + format_temp_short(*stats.cpu.minValue) + L" \u00B7 Max " + format_temp_short(*stats.cpu.maxValue) + cpuSourceTag)
        : L"LHM WMI or Y700 ACPI TZ00";
    std::wstring gpuFoot = stats.gpu.has_values()
        ? (L"Min " + format_temp_short(*stats.gpu.minValue) + L" \u00B7 Max " + format_temp_short(*stats.gpu.maxValue) +
           (lastTelemetry.gpuAsleep ? L" \u00B7 Asleep"
           : (lastTelemetry.gpuSource.find(L"NVML") != std::wstring::npos ? L" \u00B7 NVML"
           : (lastTelemetry.gpuSource.find(L"NVAPI") != std::wstring::npos ? L" \u00B7 NVAPI" : L" \u00B7 LHM"))))
        : (lastTelemetry.gpuAsleep ? L"Optimus D3 \u00B7 kept off" : L"NVIDIA NVML / NVAPI or LHM");

    draw_metric_card(dc, window, rFan1, L"FAN 1 \u00B7 FIRMWARE RPM", f1Text, f1Col,
        lastTelemetry.fan1 ? companion::rpm_bar_ratio(*lastTelemetry.fan1) : 0.0, fanBar, f1Foot);
    draw_metric_card(dc, window, rFan2, L"FAN 2 \u00B7 FIRMWARE RPM", f2Text, f2Col,
        lastTelemetry.fan2 ? companion::rpm_bar_ratio(*lastTelemetry.fan2) : 0.0, fanBar, f2Foot);
    draw_metric_card(dc, window, rCpu, cpuTitle, cpuText, cpuCol,
        lastTelemetry.cpu ? companion::temp_bar_ratio(*lastTelemetry.cpu) : 0.0,
        lastTelemetry.cpu ? temp_color(*lastTelemetry.cpu) : BarTrack, cpuFoot);
    draw_metric_card(dc, window, rGpu, L"GPU TEMPERATURE", gpuText, gpuCol,
        lastTelemetry.gpu ? companion::temp_bar_ratio(*lastTelemetry.gpu) : 0.0,
        lastTelemetry.gpu ? temp_color(*lastTelemetry.gpu) : BarTrack, gpuFoot);

    // Controls Card (expanded by 38px for inline threshold steppers)
    RECT ctrlCard{s(24), s(298), client.right - s(24), s(502)};
    draw_round_rect(dc, ctrlCard, s(10), BgCard, BorderCard);

    SelectObject(dc, labelFont);
    SetTextColor(dc, TextSecondary);
    RECT ctrlTitle{ctrlCard.left + s(16), ctrlCard.top + s(12), ctrlCard.left + s(240), ctrlCard.top + s(28)};
    DrawTextW(dc, L"COOLING CONTROLS", -1, &ctrlTitle, DT_LEFT | DT_SINGLELINE | DT_NOPREFIX);

    SelectObject(dc, subFont);
    SetTextColor(dc, TextMuted);
    RECT ctrlHint{ctrlCard.left + s(240), ctrlCard.top + s(12), ctrlCard.right - s(16), ctrlCard.top + s(28)};
    DrawTextW(dc, L"Turbo auto-restores OFF on Exit/Sleep", -1, &ctrlHint, DT_RIGHT | DT_SINGLELINE | DT_NOPREFIX);

    // Inline Auto threshold labels (y=386..414)
    SelectObject(dc, subFont);
    SetTextColor(dc, TextSecondary);
    RECT qLbl{s(40), s(388), s(142), s(412)};
    DrawTextW(dc, L"Quiet below:", -1, &qLbl, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
    SelectObject(dc, buttonFont);
    SetTextColor(dc, AccentBlue);
    const std::wstring qValStr = std::to_wstring(autoPolicy.thresholds.quietEnterC) + L" \u00B0C";
    RECT qVal{s(178), s(388), s(232), s(412)};
    DrawTextW(dc, qValStr.c_str(), -1, &qVal, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);

    SelectObject(dc, subFont);
    SetTextColor(dc, TextSecondary);
    RECT tLbl{s(344), s(388), s(464), s(412)};
    DrawTextW(dc, L"Auto-Turbo at:", -1, &tLbl, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
    SelectObject(dc, buttonFont);
    SetTextColor(dc, AccentAmber);
    const std::wstring tValStr = std::to_wstring(autoPolicy.thresholds.turboEnterC) + L" \u00B0C";
    RECT tVal{s(504), s(388), s(558), s(412)};
    DrawTextW(dc, tValStr.c_str(), -1, &tVal, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);

    // Status strip inside Controls Card
    RECT statusBox{ctrlCard.left + s(16), ctrlCard.top + s(126), ctrlCard.right - s(16), ctrlCard.bottom - s(14)};
    draw_round_rect(dc, statusBox, s(8), BgInput, BorderCard);
    const bool showAmber = recovery.turboActive || (active && !activeSilent);
    const COLORREF accent = recovery.needs_recovery() ? AccentRed
                          : (showAmber ? AccentAmber
                          : (autoState.enabled && autoState.stage == companion::AutoStage::Quiet ? AccentBlue : AccentTeal));
    RECT accentBar{statusBox.left + s(1), statusBox.top + s(6), statusBox.left + s(5), statusBox.bottom - s(6)};
    draw_round_rect(dc, accentBar, s(3), accent, accent);

    SelectObject(dc, bodyFont);
    SetTextColor(dc, recovery.needs_recovery() ? AccentRed : TextPrimary);
    RECT statusText{statusBox.left + s(14), statusBox.top + s(8), statusBox.right - s(12), statusBox.bottom - s(6)};
    DrawTextW(dc, lastStatus.c_str(), -1, &statusText, DT_LEFT | DT_WORDBREAK | DT_NOPREFIX);

    // Session History Card
    RECT histCard{s(24), s(514), client.right - s(24), s(662)};
    draw_round_rect(dc, histCard, s(10), BgCard, BorderCard);

    SelectObject(dc, labelFont);
    SetTextColor(dc, TextSecondary);
    RECT histTitle{histCard.left + s(16), histCard.top + s(10), histCard.left + s(240), histCard.top + s(26)};
    DrawTextW(dc, L"SESSION HISTORY", -1, &histTitle, DT_LEFT | DT_SINGLELINE | DT_NOPREFIX);

    SelectObject(dc, subFont);
    SetTextColor(dc, TextMuted);
    RECT histHint{histCard.left + s(240), histCard.top + s(10), histCard.right - s(16), histCard.top + s(26)};
    DrawTextW(dc, L"Last 50 events \u00B7 memory only", -1, &histHint, DT_RIGHT | DT_SINGLELINE | DT_NOPREFIX);

    SelectObject(dc, oldFont);
    BitBlt(screenDc, 0, 0, client.right, client.bottom, dc, 0, 0, SRCCOPY);
    SelectObject(dc, oldBitmap);
    DeleteObject(buffer);
    DeleteDC(dc);
    EndPaint(window, &ps);
}

LRESULT CALLBACK procedure(HWND window, UINT message, WPARAM wparam, LPARAM lparam) {
    if (taskbarCreated && message == taskbarCreated) {
        trayAvailable = false;
        if (!add_tray()) show_window();
        return 0;
    }
    switch (message) {
    case WM_CREATE: {
        mainWindow = window;
        BOOL darkMode = TRUE;
        DwmSetWindowAttribute(window, 20, &darkMode, sizeof(darkMode));
        stopEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        detectedModel = registry_text(L"SystemProductName");
        detectedBios = registry_text(L"BIOSVersion");
        eligible = stopEvent && (smokeTest || companion::manual_target(detectedModel, detectedBios));
        load_settings();

        auto s = [window](int value) { return dpi_scale(window, value); };
        auto mkFont = [&](int px, int weight, const wchar_t* face = L"Segoe UI") {
            return CreateFontW(-s(px), 0, 0, 0, weight, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH, face);
        };
        headingFont = mkFont(22, FW_SEMIBOLD);
        valueFont = mkFont(24, FW_SEMIBOLD);
        bodyFont = mkFont(14, FW_NORMAL);
        subFont = mkFont(12, FW_NORMAL);
        labelFont = mkFont(11, FW_SEMIBOLD);
        buttonFont = mkFont(13, FW_SEMIBOLD);
        monoFont = mkFont(13, FW_NORMAL, L"Consolas");
        inputBrush = CreateSolidBrush(BgInput);

        auto mkButton = [&](const wchar_t* text, int x, int y, int width, int height, int id) {
            return CreateWindowW(L"BUTTON", text, WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_OWNERDRAW,
                s(x), s(y), s(width), s(height), window,
                reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), nullptr, nullptr);
        };

        // 5 controls inside Controls Card (x=40..640, total 600px)
        normalButton = mkButton(L"Normal", 40, 336, 108, 38, Normal);
        turboButton = mkButton(L"Turbo: OFF", 158, 336, 126, 38, Turbo);
        quietButton = mkButton(L"Auto: OFF", 294, 336, 124, 38, Quiet);
        boostButton = mkButton(L"Boost (3s)", 428, 336, 112, 38, Boost);
        stopButton = mkButton(L"Stop", 550, 336, 90, 38, Stop);

        // Threshold stepper buttons inside Controls Card (y=386)
        quietDecBtn = mkButton(L"-", 146, 386, 28, 26, QuietDec);
        quietIncBtn = mkButton(L"+", 236, 386, 28, 26, QuietInc);
        turboDecBtn = mkButton(L"-", 472, 386, 28, 26, TurboDec);
        turboIncBtn = mkButton(L"+", 562, 386, 28, 26, TurboInc);

        // History box inside History Card (x=40..640, y=548..650)
        historyWindow = CreateWindowW(L"EDIT", L"",
            WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_MULTILINE | ES_READONLY | ES_AUTOVSCROLL | WS_VSCROLL,
            s(40), s(548), s(600), s(102), window,
            reinterpret_cast<HMENU>(static_cast<INT_PTR>(HistoryEdit)), nullptr, nullptr);
        SendMessageW(historyWindow, WM_SETFONT, reinterpret_cast<WPARAM>(monoFont), TRUE);
        SendMessageW(historyWindow, EM_SETLIMITTEXT, 32768, 0);
        SetWindowTheme(historyWindow, L"DarkMode_Explorer", nullptr);

        // Footer buttons (y=674)
        hideButton = mkButton(L"Hide to tray", 24, 674, 114, 34, Hide);
        copyButton = mkButton(L"Copy history", 148, 674, 114, 34, CopyHistory);
        resetButton = mkButton(L"Reset Min/Max", 272, 674, 126, 34, ResetStats);
        refreshButton = mkButton(L"Refresh", 408, 674, 96, 34, RefreshTelemetry);
        exitButton = mkButton(L"Exit", 560, 674, 96, 34, Exit);

        status(eligible ? L"Ready. No fan commands sent on launch.\r\nModel 80NV / BIOS CDCN54WW verified; live RPM & sensors active."
                        : L"Controls disabled. This build is restricted to model 80NV / BIOS CDCN54WW.");
        buttons();
        taskbarCreated = RegisterWindowMessageW(L"TaskbarCreated");
        if (!add_tray()) status(L"Tray unavailable. The window will stay accessible; Close exits the app.");
        record(smokeTest ? L"SIMULATION: hardware access disabled." : L"Session started. No fan commands sent on launch.");
        if (!eligible) record(L"Controls unavailable: model/BIOS gate or event initialization did not pass.");
        sync_telemetry_timer();
        return 0;
    }
    case WM_DRAWITEM:
        if (lparam) {
            draw_button(reinterpret_cast<const DRAWITEMSTRUCT*>(lparam));
            return TRUE;
        }
        break;
    case WM_PAINT:
        paint_window(window);
        return 0;
    case WM_ERASEBKGND:
        return 1;
    case WM_CTLCOLORSTATIC:
    case WM_CTLCOLOREDIT: {
        HDC context = reinterpret_cast<HDC>(wparam);
        SetTextColor(context, RGB(200, 214, 229));
        SetBkColor(context, BgInput);
        return reinterpret_cast<LRESULT>(inputBrush);
    }
    case WM_COMMAND:
        if (HIWORD(wparam) != BN_CLICKED) break;
        if (LOWORD(wparam) == Open) show_window();
        else if (LOWORD(wparam) == Hide) {
            if (trayAvailable) hide_window();
            else status(L"Tray unavailable. Keep this window open or use Exit.");
        }
        else if (LOWORD(wparam) == Exit) SendMessageW(window, RequestExit, 0, 0);
        else if (LOWORD(wparam) == CopyHistory) copy_history();
        else if (LOWORD(wparam) == ResetStats) {
            stats.reset();
            record(L"Recorded min/max stats reset.");
            InvalidateRect(window, nullptr, FALSE);
        }
        else if (LOWORD(wparam) == RefreshTelemetry) request_telemetry_refresh();
        else if (LOWORD(wparam) == QuietDec || LOWORD(wparam) == QuietInc ||
                 LOWORD(wparam) == TurboDec || LOWORD(wparam) == TurboInc) {
            if (LOWORD(wparam) == QuietDec) autoPolicy.thresholds.quietEnterC -= 1;
            else if (LOWORD(wparam) == QuietInc) autoPolicy.thresholds.quietEnterC += 1;
            else if (LOWORD(wparam) == TurboDec) autoPolicy.thresholds.turboEnterC -= 1;
            else if (LOWORD(wparam) == TurboInc) autoPolicy.thresholds.turboEnterC += 1;
            autoPolicy.thresholds.clamp();
            save_settings();
            InvalidateRect(window, nullptr, FALSE);
            evaluate_auto_policy();
        }
        else if (LOWORD(wparam) == Normal) {
            end_auto_for_click(L"Normal");
            start_action(recovery.turboActive ? companion::ManualAction::TurboOff
                                              : companion::ManualAction::Normal);
        }
        else if (LOWORD(wparam) == Boost) {
            end_auto_for_click(L"Boost");
            start_action(companion::ManualAction::DustBoost);
        }
        else if (LOWORD(wparam) == Quiet) toggle_auto();
        else if (LOWORD(wparam) == Turbo) {
            end_auto_for_click(L"Turbo");
            start_action(recovery.can_turbo_off(eligible, active) ? companion::ManualAction::TurboOff
                                                                  : companion::ManualAction::TurboOn);
        }
        else if (LOWORD(wparam) == Stop && active) {
            SetEvent(stopEvent);
            record(L"Stop requested; restore command follows when the current call completes.");
            status(L"Stop requested. Waiting for the current call, then restoring cooling state.");
        }
        return 0;
    case TelemetryUpdated: {
        std::unique_ptr<TelemetrySnapshot> snapshot(reinterpret_cast<TelemetrySnapshot*>(lparam));
        telemetryPolling.store(false);
        if (snapshot) {
            lastTelemetry = *snapshot;
            if (lastTelemetry.fan1) stats.fan1.record(*lastTelemetry.fan1);
            if (lastTelemetry.fan2) stats.fan2.record(*lastTelemetry.fan2);
            if (lastTelemetry.cpu) stats.cpu.record(*lastTelemetry.cpu);
            if (lastTelemetry.gpu) stats.gpu.record(*lastTelemetry.gpu);
            update_tip();
            InvalidateRect(window, nullptr, FALSE);
            evaluate_auto_policy();
        }
        return 0;
    }
    case Completed: {
        std::unique_ptr<Request> request(reinterpret_cast<Request*>(lparam));
        active = false;
        activeSilent = false;
        KillTimer(window, PendingTimer);
        const auto action = request->action;
        const auto& result = request->outcome;
        const bool isTimed = action == companion::ManualAction::DustBoost || action == companion::ManualAction::TurboExperiment;
        const unsigned finalError = isTimed ? result.restoreError : result.requestedError;
        recovery.completed_action(action, result);

        if (finalError == 0) {
            if (!request->silent) {
                if (action == companion::ManualAction::TurboOn) {
                    status(autoState.enabled && autoState.stage == companion::AutoStage::Turbo
                        ? L"Auto-Turbo ON (SetFanCooling = 1). Releases automatically at " +
                          std::to_wstring(autoPolicy.thresholds.turbo_exit_c()) + L" \u00B0C."
                        : L"Turbo ON (SetFanCooling = 1). Click Turbo: ON to turn off, or Exit to auto-restore.");
                } else if (action == companion::ManualAction::TurboOff) {
                    status(autoState.enabled
                        ? L"Auto-Turbo OFF. Returned to firmware cooling."
                        : L"Turbo OFF (SetFanCooling = 0). Returned to firmware cooling.");
                } else if (action == companion::ManualAction::DustBoost) {
                    status(result.requestedError == 0
                        ? L"Driver accepted Boost and subsequent Normal."
                        : L"Boost failed (" + error_text(result.requestedError) + L"). Subsequent Normal was accepted.");
                } else {
                    status(autoState.enabled && autoState.stage == companion::AutoStage::Quiet
                        ? L"Auto-Quiet active (<" + std::to_wstring(autoPolicy.thresholds.quietEnterC) +
                          L" \u00B0C): holding Normal settle. Releases at " +
                          std::to_wstring(autoPolicy.thresholds.quiet_exit_c()) + L" \u00B0C."
                        : L"Driver accepted Normal cooling.");
                }
                if (autoEndedByClick)
                    status(lastStatus + (recovery.turboActive
                        ? L"\r\nYour click turned Auto OFF. Turn Turbo off before turning Auto back on."
                        : L"\r\nYour click turned Auto OFF. Click Auto: OFF to turn it back on."));
            }
        } else {
            const bool turboFail = action == companion::ManualAction::TurboOn ||
                                   action == companion::ManualAction::TurboOff ||
                                   action == companion::ManualAction::TurboExperiment;
            status((turboFail ? L"Turbo command failed (" : L"Normal request failed (") +
                error_text(finalError) + L").\r\nFan state unknown. " +
                (turboFail ? L"Use Retry Turbo Off to restore." : L"Retry Normal to unlock modes."));
            record(turboFail ? L"Recovery required. Modes blocked until Turbo Off is accepted."
                             : L"Recovery required. Modes blocked until a Normal request is accepted.");
            closeAfter = false;
            show_window();
        }
        if (!request->silent) autoEndedByClick = false;
        buttons();
        update_tip();
        if (!request->silent && should_poll_telemetry()) request_telemetry_refresh();
        if (closeAfter && finalError == 0) {
            if (recovery.turboActive || recovery.turboOffRequired) start_action(companion::ManualAction::TurboOff);
            else if (recovery.normalRequired) start_action(companion::ManualAction::Normal);
            else DestroyWindow(window);
        }
        return 0;
    }
    case WM_CLOSE:
        if (trayAvailable) { hide_window(); return 0; }
        [[fallthrough]];
    case RequestExit:
        KillTimer(window, ResumeTimer);
        autoState.set_manual_override();
        if (active) {
            closeAfter = true;
            SetEvent(stopEvent);
            status(L"Restoring cooling state before closing. Waiting for the current call.");
        } else if (recovery.turboActive || recovery.turboOffRequired) {
            closeAfter = true;
            start_action(companion::ManualAction::TurboOff);
        } else if (recovery.normalRequired) {
            closeAfter = true;
            start_action(companion::ManualAction::Normal);
        } else {
            DestroyWindow(window);
        }
        return 0;
    case PhaseChanged: {
        phase = static_cast<unsigned>(wparam);
        const auto action = static_cast<companion::ManualAction>(lparam);
        const bool isTurbo = action == companion::ManualAction::TurboOn ||
                             action == companion::ManualAction::TurboOff ||
                             action == companion::ManualAction::TurboExperiment;
        KillTimer(window, PendingTimer);
        if (phase == 2) {
            status(L"Boost accepted. Waiting up to 3 seconds before requesting Normal.");
            if (should_poll_telemetry()) request_telemetry_refresh();
        } else {
            const wchar_t* label = isTurbo ? (phase == 1 ? L"Turbo On" : L"Turbo Off")
                                           : (phase == 1 ? L"Boost" : L"Normal");
            status(std::wstring(L"Requesting ") + label + L". Waiting for response\u2026");
            record(std::wstring(label) + L" requested.");
            if (!SetTimer(window, PendingTimer, 5000, nullptr)) record(L"Pending-command warning timer unavailable.");
        }
        return 0;
    }
    case CommandFinished: {
        std::unique_ptr<CommandResult> result(reinterpret_cast<CommandResult*>(lparam));
        KillTimer(window, PendingTimer);
        if (result->silent && result->error == 0) return 0;
        const bool isTurbo = result->action == companion::ManualAction::TurboOn ||
                             result->action == companion::ManualAction::TurboOff ||
                             result->action == companion::ManualAction::TurboExperiment;
        const wchar_t* label = isTurbo ? (result->mode ? L"Turbo On" : L"Turbo Off")
                                       : (result->mode ? L"Boost" : L"Normal");
        record(std::wstring(smokeTest ? L"SIMULATED " : L"") + label +
            (result->error == 0 ? L" accepted" : L" failed (" + std::to_wstring(result->error) + L"): " + error_text(result->error)) +
            L" [" + std::to_wstring(result->milliseconds) + L" ms].");
        return 0;
    }
    case TrayEvent:
        if (LOWORD(lparam) == WM_CONTEXTMENU || LOWORD(lparam) == WM_RBUTTONUP) tray_menu();
        else if (LOWORD(lparam) == NIN_SELECT || LOWORD(lparam) == NIN_KEYSELECT ||
                 LOWORD(lparam) == WM_LBUTTONDBLCLK || LOWORD(lparam) == WM_LBUTTONUP)
            show_window();
        return 0;
    case WM_TIMER:
        if (wparam == ResumeTimer) {
            KillTimer(window, ResumeTimer);
            const bool wasPaused = autoState.suspended;
            if (autoState.on_resume_ready(eligible, recovery.needs_recovery(), recovery.turboActive)) {
                record(L"System woke up: Auto mode resumed.");
                status(L"Auto mode resumed after wake. Revalidating sensors\u2026");
                buttons();
                update_tip();
                sync_telemetry_timer();
            } else if (wasPaused) {
                record(L"System woke up: Auto could not resume and is OFF.");
                buttons();
                update_tip();
            }
            return 0;
        }
        if (wparam == TelemetryTimer) {
            if (should_poll_telemetry()) request_telemetry_refresh();
            else KillTimer(window, TelemetryTimer);
            return 0;
        }
        if (wparam == PendingTimer) {
            KillTimer(window, PendingTimer);
            if (active && phase != 2) {
                status(L"The driver/WMI call has not responded. Fan state is unknown.\r\nStop/Exit will restore after the current call finishes.");
                record(L"Call still pending after 5 seconds; no timeout or cancellation is claimed.");
                show_window();
            }
            return 0;
        }
        if (recoverySmoke && wparam == SmokeTimer) {
            if (active) return 0;
            if (recoverySmokePhase == 0) {
                recoverySmokePhase = 1;
                start_action(companion::ManualAction::DustBoost);
                return 0;
            }
            if (recoverySmokePhase == 1) {
                const unsigned before = commandAttempts.load();
                const bool locked = recovery.normalRequired && !IsWindowEnabled(boostButton) &&
                                    !IsWindowEnabled(turboButton) && IsWindowEnabled(normalButton);
                start_action(companion::ManualAction::DustBoost);
                start_action(companion::ManualAction::TurboOn);
                if (!locked || commandAttempts.load() != before || before != 2 ||
                    history_text().find(L"SIMULATED Normal failed") == std::wstring::npos) {
                    KillTimer(window, SmokeTimer); DestroyWindow(window); PostQuitMessage(1); return 0;
                }
                simulatedNormalFailure.store(false);
                recoverySmokePhase = 2;
                start_action(companion::ManualAction::Normal);
                return 0;
            }
            if (recoverySmokePhase == 2) {
                const bool unlocked = !recovery.needs_recovery() && IsWindowEnabled(boostButton) &&
                                      IsWindowEnabled(turboButton) && commandAttempts.load() == 3 &&
                                      history_text().find(L"SIMULATED Normal accepted") != std::wstring::npos;
                if (!unlocked) {
                    KillTimer(window, SmokeTimer); DestroyWindow(window); PostQuitMessage(1); return 0;
                }
                recoverySmokePhase = 3;
                start_action(companion::ManualAction::TurboOn);
                return 0;
            }
            if (recoverySmokePhase == 3) {
                const bool turboOnOk = recovery.turboActive && !IsWindowEnabled(boostButton) &&
                                       !IsWindowEnabled(quietButton) && IsWindowEnabled(turboButton) &&
                                       commandAttempts.load() == 4;
                if (!turboOnOk) {
                    KillTimer(window, SmokeTimer); DestroyWindow(window); PostQuitMessage(1); return 0;
                }
                recoverySmokePhase = 4;
                start_action(companion::ManualAction::TurboOff); // Simulated failure -> turboOffRequired.
                return 0;
            }
            if (recoverySmokePhase == 4) {
                const unsigned before = commandAttempts.load();
                const bool turboLocked = recovery.turboOffRequired && !IsWindowEnabled(boostButton) &&
                                         IsWindowEnabled(turboButton);
                start_action(companion::ManualAction::DustBoost);
                if (!turboLocked || commandAttempts.load() != before || before != 5 ||
                    history_text().find(L"SIMULATED Turbo Off failed") == std::wstring::npos) {
                    KillTimer(window, SmokeTimer); DestroyWindow(window); PostQuitMessage(1); return 0;
                }
                simulatedTurboOffFailure.store(false);
                recoverySmokePhase = 5;
                start_action(companion::ManualAction::TurboOff);
                return 0;
            }
            if (recoverySmokePhase == 5) {
                const bool restored = !recovery.needs_recovery() && !recovery.turboActive &&
                                      IsWindowEnabled(boostButton) && IsWindowEnabled(turboButton) &&
                                      commandAttempts.load() == 6 &&
                                      history_text().find(L"SIMULATED Turbo Off accepted") != std::wstring::npos;
                SendMessageW(window, WM_COMMAND, Quiet, 0);
                const bool autoOn = button_text(quietButton) == L"Auto: ON" &&
                                    std::wstring(tray.szTip).find(L"[AUTO]") != std::wstring::npos;
                SendMessageW(window, WM_COMMAND, Normal, 0);
                if (!restored || !autoOn || autoState.enabled || button_text(quietButton) != L"Auto: OFF" ||
                    history_text().find(L"Auto turned OFF by clicking Normal.") == std::wstring::npos) {
                    KillTimer(window, SmokeTimer); DestroyWindow(window); PostQuitMessage(1); return 0;
                }
                recoverySmokePhase = 6;
                return 0;
            }
            KillTimer(window, SmokeTimer);
            const bool passed = commandAttempts.load() == 7 && button_text(quietButton) == L"Auto: OFF" &&
                                lastStatus.find(L"Your click turned Auto OFF.") != std::wstring::npos &&
                                std::wstring(tray.szTip).find(L"[AUTO OFF]") != std::wstring::npos;
            SendMessageW(window, WM_COMMAND, Exit, 0);
            PostQuitMessage(passed ? 0 : 1);
            return 0;
        }
        if (smokeTest && wparam == SmokeTimer) {
            KillTimer(window, SmokeTimer);
            bool passed = IsWindowVisible(window) != FALSE;
            if (trayAvailable) {
                SendMessageW(window, WM_CLOSE, 0, 0);
                passed = passed && !IsWindowVisible(window);
                SendMessageW(window, WM_COMMAND, Open, 0);
                passed = passed && IsWindowVisible(window);
            }
            const bool hadTray = trayAvailable;
            SendMessageW(window, WM_COMMAND, Exit, 0);
            PostQuitMessage(passed && commandAttempts.load() == 0 ? (hadTray ? 0 : 3) : 1);
        }
        return 0;
    case WM_POWERBROADCAST:
        if (wparam == PBT_APMSUSPEND) {
            KillTimer(window, ResumeTimer);
            const bool wasAuto = autoState.on_suspend();
            sync_telemetry_timer();
            if (wasAuto) {
                record(L"System suspending: Auto mode paused; will resume on wake.");
                status(L"System suspending: Auto mode paused until wake.");
                buttons();
                update_tip();
            }
            if (active) SetEvent(stopEvent);
            else if (recovery.turboActive) start_action(companion::ManualAction::TurboOff);
        } else if (wparam == PBT_APMRESUMEAUTOMATIC || wparam == PBT_APMRESUMESUSPEND) {
            if (autoState.suspended && eligible && !recovery.needs_recovery()) {
                // Allow 3 seconds after wake for ACPI/WMI/PDH providers to settle.
                SetTimer(window, ResumeTimer, 3000, nullptr);
            }
            if (IsWindowVisible(window)) sync_telemetry_timer();
        }
        return TRUE;
    case WM_DESTROY:
        appClosing.store(true);
        KillTimer(window, TelemetryTimer);
        KillTimer(window, ResumeTimer);
        if (trayAvailable) Shell_NotifyIconW(NIM_DELETE, &tray);
        if (stopEvent) CloseHandle(stopEvent);
        if (bodyFont) DeleteObject(bodyFont);
        if (headingFont) DeleteObject(headingFont);
        if (subFont) DeleteObject(subFont);
        if (labelFont) DeleteObject(labelFont);
        if (valueFont) DeleteObject(valueFont);
        if (buttonFont) DeleteObject(buttonFont);
        if (monoFont) DeleteObject(monoFont);
        if (inputBrush) DeleteObject(inputBrush);
        PostQuitMessage(0);
        return 0;
    default:
        break;
    }
    return DefWindowProcW(window, message, wparam, lparam);
}
}

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int show) {
    int argumentCount = 0;
    LPWSTR* arguments = CommandLineToArgvW(GetCommandLineW(), &argumentCount);
    if (!arguments) return 1;
    const bool selfCheck = argumentCount == 2 && std::wstring(arguments[1]) == L"--self-check";
    recoverySmoke = argumentCount == 2 && std::wstring(arguments[1]) == L"--recovery-smoke-test";
    smokeTest = recoverySmoke || (argumentCount == 2 && std::wstring(arguments[1]) == L"--ui-smoke-test");
    const bool validArguments = argumentCount == 1 || selfCheck || smokeTest;
    LocalFree(arguments);
    if (!validArguments) return 1;
    if (selfCheck) return 0;

    const HRESULT com = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    const HRESULT security = CoInitializeSecurity(nullptr, -1, nullptr, nullptr, RPC_C_AUTHN_LEVEL_DEFAULT,
        RPC_C_IMP_LEVEL_IMPERSONATE, nullptr, EOAC_NONE, nullptr);
    (void)security;

    HANDLE single = CreateMutexW(nullptr, FALSE, L"Local\\LenovoFanCompanion.Manual");
    if (!single) { if (SUCCEEDED(com)) CoUninitialize(); return 1; }
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        HWND existing = FindWindowW(WindowClass, nullptr);
        if (existing) { ShowWindow(existing, SW_RESTORE); SetForegroundWindow(existing); }
        CloseHandle(single);
        if (SUCCEEDED(com)) CoUninitialize();
        return smokeTest ? 2 : 0;
    }
    if (HWND existing = FindWindowW(WindowClass, nullptr)) {
        ShowWindow(existing, SW_RESTORE);
        SetForegroundWindow(existing);
        MessageBoxW(existing, L"Close the earlier manual preview before opening this version.", L"Lenovo Fan Companion", MB_OK);
        CloseHandle(single);
        if (SUCCEEDED(com)) CoUninitialize();
        return smokeTest ? 2 : 0;
    }

    appIcon = static_cast<HICON>(LoadImageW(instance, MAKEINTRESOURCEW(1), IMAGE_ICON, 0, 0, LR_DEFAULTSIZE));
    if (!appIcon) appIcon = make_icon();
    WNDCLASSW type{};
    type.hInstance = instance;
    type.lpfnWndProc = procedure;
    type.lpszClassName = WindowClass;
    type.hIcon = appIcon;
    type.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    type.hbrBackground = nullptr;
    if (!RegisterClassW(&type)) {
        if (appIcon) DestroyIcon(appIcon);
        CloseHandle(single);
        if (SUCCEEDED(com)) CoUninitialize();
        return 1;
    }

    const int dpi = static_cast<int>(GetDpiForSystem());
    RECT desired{0, 0, MulDiv(680, dpi, 96), MulDiv(724, dpi, 96)};
    const DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX | WS_CLIPCHILDREN;
    AdjustWindowRectEx(&desired, style, FALSE, 0);
    HWND window = CreateWindowW(type.lpszClassName, L"Lenovo Fan Companion", style,
        CW_USEDEFAULT, CW_USEDEFAULT, desired.right - desired.left, desired.bottom - desired.top,
        nullptr, nullptr, instance, nullptr);
    if (!window) {
        if (appIcon) DestroyIcon(appIcon);
        CloseHandle(single);
        if (SUCCEEDED(com)) CoUninitialize();
        return 1;
    }

    ShowWindow(window, show);
    sync_telemetry_timer();
    if (smokeTest && !SetTimer(window, SmokeTimer, 150, nullptr)) {
        DestroyWindow(window);
        if (appIcon) DestroyIcon(appIcon);
        CloseHandle(single);
        if (SUCCEEDED(com)) CoUninitialize();
        return 1;
    }

    MSG message{};
    while (GetMessageW(&message, nullptr, 0, 0) > 0) {
        if (!IsDialogMessageW(window, &message)) {
            TranslateMessage(&message);
            DispatchMessageW(&message);
        }
    }
    if (appIcon) DestroyIcon(appIcon);
    CloseHandle(single);
    if (SUCCEEDED(com)) CoUninitialize();
    return static_cast<int>(message.wParam);
}
