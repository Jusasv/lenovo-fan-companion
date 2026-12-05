// MIT; see LICENSE and THIRD_PARTY_NOTICES.md. Experimental manual hardware test & live RPM.
#include <windows.h>
#include <dwmapi.h>
#include <shellapi.h>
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

namespace {
constexpr int Normal = 101, Boost = 102, Stop = 103, Open = 104, Exit = 105, Hide = 106, CopyHistory = 107;
constexpr int HistoryEdit = 108, Turbo = 109, RefreshRpm = 110;
constexpr UINT Completed = WM_APP + 1, TrayEvent = WM_APP + 2, RequestExit = WM_APP + 3;
constexpr UINT CommandFinished = WM_APP + 4, PhaseChanged = WM_APP + 5, RpmUpdated = WM_APP + 6;
constexpr UINT_PTR SmokeTimer = 1, PendingTimer = 2, RpmTimer = 3;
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

struct RpmSnapshot {
    std::optional<unsigned> first, second;
    HRESULT error = S_OK;
    bool eligible = false;
    bool queried = false;
};

HWND mainWindow{}, normalButton{}, turboButton{}, boostButton{}, stopButton{}, historyWindow{};
HWND hideButton{}, copyButton{}, refreshButton{}, exitButton{};
HANDLE stopEvent{};
bool active = false, closeAfter = false, eligible = false;
companion::ManualAction activeAction = companion::ManualAction::Normal;
companion::ManualRecovery recovery;
companion::SessionHistory history;
unsigned phase = 2;
HFONT bodyFont{}, headingFont{}, subFont{}, labelFont{}, rpmFont{}, buttonFont{}, monoFont{};
HBRUSH inputBrush{};
HICON appIcon{};
NOTIFYICONDATAW tray{};
bool trayAvailable = false;
UINT taskbarCreated{};
std::wstring lastStatus;
std::wstring detectedModel, detectedBios;
RpmSnapshot lastRpm;
std::atomic_bool rpmPolling{false};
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

void copy_history() {
    if (!OpenClipboard(mainWindow)) { record(L"Clipboard busy. Try Copy history again."); return; }
    const auto text = L"Lenovo Fan Companion 0.3 | Session history (local time)\r\nDriver/WMI acceptance is not measured fan speed.\r\n" + history_text();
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

void update_tip() {
    const auto end = lastStatus.find_first_of(L"\r\n");
    std::wstring tip = L"Lenovo Fan Companion: ";
    if (lastRpm.first && lastRpm.second) {
        tip += L"F1 " + std::to_wstring(*lastRpm.first) + L" / F2 " + std::to_wstring(*lastRpm.second) + L" RPM | ";
    }
    tip += lastStatus.substr(0, end);
    wcsncpy_s(tray.szTip, tip.c_str(), _TRUNCATE);
    if (trayAvailable) Shell_NotifyIconW(NIM_MODIFY, &tray);
}

void status(const std::wstring& text) {
    lastStatus = text;
    update_tip();
    if (mainWindow) InvalidateRect(mainWindow, nullptr, FALSE);
}

DWORD WINAPI rpm_worker(void*) {
    auto* snapshot = new RpmSnapshot();
    const auto result = companion::read_gamezone_fans(detectedModel, detectedBios);
    snapshot->first = result.first;
    snapshot->second = result.second;
    snapshot->error = result.error;
    snapshot->eligible = result.eligible;
    snapshot->queried = true;
    if (appClosing.load() || !mainWindow || !PostMessageW(mainWindow, RpmUpdated, 0, reinterpret_cast<LPARAM>(snapshot))) {
        delete snapshot;
        rpmPolling.store(false);
    }
    return 0;
}

void request_rpm_refresh() {
    if (smokeTest || !eligible || appClosing.load()) return;
    if (rpmPolling.exchange(true)) return;
    HANDLE thread = CreateThread(nullptr, 0, rpm_worker, nullptr, 0, nullptr);
    if (thread) CloseHandle(thread);
    else rpmPolling.store(false);
}

void start_rpm_polling() {
    if (smokeTest || !eligible || !mainWindow) return;
    SetTimer(mainWindow, RpmTimer, 2000, nullptr);
    request_rpm_refresh();
}

void stop_rpm_polling() {
    if (mainWindow) KillTimer(mainWindow, RpmTimer);
}

void show_window() {
    ShowWindow(mainWindow, SW_RESTORE);
    SetForegroundWindow(mainWindow);
    start_rpm_polling();
}

void hide_window() {
    stop_rpm_polling();
    ShowWindow(mainWindow, SW_HIDE);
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
    const bool retryTurbo = recovery.can_retry_turbo_off(eligible, active);
    const UINT turboFlags = (retryTurbo || recovery.can_turbo(eligible, active)) ? MF_ENABLED : MF_GRAYED;
    const UINT boostFlags = recovery.can_boost(eligible, active) ? MF_ENABLED : MF_GRAYED;
    AppendMenuW(menu, MF_STRING, Open, L"Open Lenovo Fan Companion");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING | normalFlags, Normal, L"Normal cooling");
    AppendMenuW(menu, MF_STRING | turboFlags, Turbo, retryTurbo ? L"Retry Turbo Off" : L"Turbo test (5 sec)");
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
};

struct CommandResult {
    companion::ManualAction action;
    unsigned mode;
    unsigned error;
    ULONGLONG milliseconds;
};

DWORD WINAPI worker(void* parameter) {
    auto* request = static_cast<Request*>(parameter);
    const auto action = request->action;
    const bool isTurbo = action == companion::ManualAction::TurboExperiment || action == companion::ManualAction::TurboOff;
    const bool isElevated = action == companion::ManualAction::DustBoost || action == companion::ManualAction::TurboExperiment;
    auto send = [action, isTurbo](unsigned mode) {
        PostMessageW(mainWindow, PhaseChanged, mode, static_cast<LPARAM>(action));
        const ULONGLONG began = GetTickCount64();
        const unsigned error = isTurbo ? send_turbo(mode) : send_mode(mode);
        auto* result = new CommandResult{action, mode, error, GetTickCount64() - began};
        if (!PostMessageW(mainWindow, CommandFinished, 0, reinterpret_cast<LPARAM>(result))) delete result;
        return error;
    };
    const DWORD waitMs = action == companion::ManualAction::TurboExperiment ? 5000u : 3000u;
    request->outcome = companion::manual_sequence(isElevated, send, [action, waitMs] {
        PostMessageW(mainWindow, PhaseChanged, 2, static_cast<LPARAM>(action));
        if (!smokeTest) WaitForSingleObject(stopEvent, waitMs);
    });
    PostMessageW(mainWindow, Completed, 0, reinterpret_cast<LPARAM>(request));
    return 0;
}

void buttons() {
    EnableWindow(normalButton, eligible && !active);
    const bool retryTurbo = recovery.can_retry_turbo_off(eligible, active);
    SetWindowTextW(turboButton, retryTurbo ? L"Retry Turbo Off" : L"Turbo test (5s)");
    EnableWindow(turboButton, retryTurbo || recovery.can_turbo(eligible, active));
    EnableWindow(boostButton, recovery.can_boost(eligible, active));
    EnableWindow(stopButton, active);
    if (refreshButton) EnableWindow(refreshButton, eligible && !smokeTest);
    InvalidateRect(normalButton, nullptr, FALSE);
    InvalidateRect(turboButton, nullptr, FALSE);
    InvalidateRect(boostButton, nullptr, FALSE);
    InvalidateRect(stopButton, nullptr, FALSE);
    if (refreshButton) InvalidateRect(refreshButton, nullptr, FALSE);
}

void start_action(companion::ManualAction action) {
    if (!eligible || active) return;
    if (action == companion::ManualAction::DustBoost && !recovery.can_boost(eligible, active)) return;
    if (action == companion::ManualAction::TurboExperiment && !recovery.can_turbo(eligible, active)) return;
    if (action == companion::ManualAction::TurboOff && !recovery.can_retry_turbo_off(eligible, active)) return;
    ResetEvent(stopEvent);
    auto request = std::make_unique<Request>();
    request->action = action;
    active = true;
    activeAction = action;
    buttons();
    if (action == companion::ManualAction::TurboExperiment) {
        status(L"Sending GameZone Turbo On (SetFanCooling). Turbo Off follows after up to 5s.\r\nWatch Fan 1 & Fan 2 RPM and your temperature monitor.");
    } else if (action == companion::ManualAction::TurboOff) {
        status(L"Retrying GameZone Turbo Off (SetFanCooling = 0) to restore cooling state.");
    } else if (action == companion::ManualAction::DustBoost) {
        status(L"Sending EnergyDrv Boost. Normal follows after up to 3 seconds.\r\nWatch both fans and temperatures.");
    } else {
        status(L"Sending one EnergyDrv Normal command. Watch whether the fans settle.");
    }
    HANDLE thread = CreateThread(nullptr, 0, worker, request.get(), 0, nullptr);
    if (thread) {
        recovery.requested_action(action);
        request.release();
        CloseHandle(thread);
    } else {
        active = false;
        buttons();
        status(L"Could not start command worker; no command sent.");
    }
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
        } else {
            fill = pressed ? RGB(180, 83, 9) : RGB(120, 53, 15);
            border = AccentAmber;
            text = RGB(255, 251, 235);
        }
    } else if (id == Boost) {
        fill = pressed ? RGB(30, 64, 102) : RGB(26, 46, 68);
        border = AccentBlue;
        text = RGB(240, 249, 255);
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

    // Paint parent card/window color behind corners.
    const bool footer = (id == Hide || id == CopyHistory || id == RefreshRpm || id == Exit);
    HBRUSH back = CreateSolidBrush(footer ? BgWindow : BgCard);
    FillRect(dc, &r, back);
    DeleteObject(back);

    const int radius = dpi_scale(mainWindow, 8);
    draw_round_rect(dc, r, radius, fill, border);

    wchar_t caption[128]{};
    GetWindowTextW(item->hwndItem, caption, 128);
    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, text);
    HGDIOBJ oldFont = SelectObject(dc, buttonFont);
    DrawTextW(dc, caption, -1, &r, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    SelectObject(dc, oldFont);
}

void draw_fan_card(HDC dc, HWND window, const RECT& card, const wchar_t* title,
                   const std::optional<unsigned>& rpm, const wchar_t* footerNote) {
    auto s = [window](int v) { return dpi_scale(window, v); };
    draw_round_rect(dc, card, s(10), BgCard, BorderCard);

    SetBkMode(dc, TRANSPARENT);
    HGDIOBJ oldFont = SelectObject(dc, labelFont);
    SetTextColor(dc, TextSecondary);
    RECT labelRect{card.left + s(16), card.top + s(12), card.right - s(16), card.top + s(30)};
    DrawTextW(dc, title, -1, &labelRect, DT_LEFT | DT_SINGLELINE);

    std::wstring valueText = L"Unavailable";
    COLORREF valueColor = TextMuted;
    if (smokeTest) {
        valueText = L"Simulated";
        valueColor = TextMuted;
    } else if (!eligible) {
        valueText = L"Locked";
        valueColor = TextMuted;
    } else if (!lastRpm.queried) {
        valueText = L"Reading\u2026";
        valueColor = TextSecondary;
    } else if (rpm) {
        valueText = std::to_wstring(*rpm) + L" RPM";
        valueColor = *rpm == 0u ? TextSecondary : TextPrimary;
    }

    SelectObject(dc, rpmFont);
    SetTextColor(dc, valueColor);
    RECT valRect{card.left + s(16), card.top + s(34), card.right - s(16), card.top + s(70)};
    DrawTextW(dc, valueText.c_str(), -1, &valRect, DT_LEFT | DT_SINGLELINE);

    // Subtle visual activity bar (unlabeled; never displays a fabricated percentage).
    RECT track{card.left + s(16), card.top + s(76), card.right - s(16), card.top + s(82)};
    draw_round_rect(dc, track, s(4), BarTrack, BarTrack);
    if (rpm && *rpm > 0u) {
        const double ratio = companion::rpm_bar_ratio(*rpm);
        const int fillWidth = (std::max)(s(6), static_cast<int>((track.right - track.left) * ratio));
        RECT bar{track.left, track.top, (std::min)(track.right, track.left + fillWidth), track.bottom};
        const bool elevatedActive = active && (activeAction == companion::ManualAction::TurboExperiment ||
                                               activeAction == companion::ManualAction::DustBoost);
        const COLORREF barColor = elevatedActive ? AccentAmber : AccentTeal;
        draw_round_rect(dc, bar, s(4), barColor, barColor);
    }

    SelectObject(dc, subFont);
    SetTextColor(dc, TextMuted);
    RECT footRect{card.left + s(16), card.top + s(88), card.right - s(16), card.bottom - s(8)};
    DrawTextW(dc, footerNote, -1, &footRect, DT_LEFT | DT_SINGLELINE | DT_END_ELLIPSIS);
    SelectObject(dc, oldFont);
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
    RECT titleRect{s(24), s(18), s(430), s(52)};
    DrawTextW(dc, L"Lenovo Fan Companion", -1, &titleRect, DT_LEFT | DT_SINGLELINE);

    SelectObject(dc, subFont);
    SetTextColor(dc, TextSecondary);
    RECT subRect{s(24), s(52), s(460), s(74)};
    DrawTextW(dc, smokeTest ? L"TEST MODE \u00B7 Hardware access disabled"
                            : L"Manual cooling & live firmware RPM \u00B7 Preview 0.3",
              -1, &subRect, DT_LEFT | DT_SINGLELINE);

    // Target badge pill (top right)
    RECT pill{client.right - s(196), s(24), client.right - s(24), s(52)};
    const COLORREF pillDot = smokeTest ? AccentAmber : (eligible ? AccentTeal : TextMuted);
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
              -1, &pillText, DT_LEFT | DT_VCENTER | DT_SINGLELINE);

    // Telemetry Cards (Fan 1 & Fan 2)
    const int contentW = client.right - s(48);
    const int cardGap = s(14);
    const int fanCardW = (contentW - cardGap) / 2;
    RECT fan1Rect{s(24), s(84), s(24) + fanCardW, s(196)};
    RECT fan2Rect{fan1Rect.right + cardGap, s(84), client.right - s(24), s(196)};

    std::wstring fan2Foot = L"Live while open \u00B7 paused in tray";
    if (smokeTest) fan2Foot = L"Telemetry disabled in test mode";
    else if (!eligible) fan2Foot = L"Restricted to 80NV / CDCN54WW";
    else if (lastRpm.queried && FAILED(lastRpm.error)) {
        if (lastRpm.error == E_ACCESSDENIED || lastRpm.error == static_cast<HRESULT>(WBEM_E_ACCESS_DENIED))
            fan2Foot = L"Administrator access required";
        else fan2Foot = L"WMI read unavailable (" + hex_code(static_cast<unsigned>(lastRpm.error)) + L")";
    }
    draw_fan_card(dc, window, fan1Rect, L"FAN 1 \u00B7 FIRMWARE RPM", lastRpm.first, L"GameZone WMI \u00B7 read-only");
    draw_fan_card(dc, window, fan2Rect, L"FAN 2 \u00B7 FIRMWARE RPM", lastRpm.second, fan2Foot.c_str());

    // Controls Card
    RECT ctrlCard{s(24), s(210), client.right - s(24), s(380)};
    draw_round_rect(dc, ctrlCard, s(10), BgCard, BorderCard);

    SelectObject(dc, labelFont);
    SetTextColor(dc, TextSecondary);
    RECT ctrlTitle{ctrlCard.left + s(16), ctrlCard.top + s(12), ctrlCard.left + s(260), ctrlCard.top + s(30)};
    DrawTextW(dc, L"MANUAL CONTROLS", -1, &ctrlTitle, DT_LEFT | DT_SINGLELINE);

    SelectObject(dc, subFont);
    SetTextColor(dc, TextMuted);
    RECT ctrlHint{ctrlCard.left + s(220), ctrlCard.top + s(12), ctrlCard.right - s(16), ctrlCard.top + s(30)};
    DrawTextW(dc, L"Keep your temp monitor visible", -1, &ctrlHint, DT_RIGHT | DT_SINGLELINE);

    // Status strip inside Controls Card
    RECT statusBox{ctrlCard.left + s(16), ctrlCard.top + s(92), ctrlCard.right - s(16), ctrlCard.bottom - s(14)};
    draw_round_rect(dc, statusBox, s(8), BgInput, BorderCard);
    const COLORREF accent = recovery.needs_recovery() ? AccentRed : (active ? AccentAmber : AccentTeal);
    RECT accentBar{statusBox.left + s(1), statusBox.top + s(6), statusBox.left + s(5), statusBox.bottom - s(6)};
    draw_round_rect(dc, accentBar, s(3), accent, accent);

    SelectObject(dc, bodyFont);
    SetTextColor(dc, recovery.needs_recovery() ? AccentRed : TextPrimary);
    RECT statusText{statusBox.left + s(14), statusBox.top + s(8), statusBox.right - s(12), statusBox.bottom - s(6)};
    DrawTextW(dc, lastStatus.c_str(), -1, &statusText, DT_LEFT | DT_WORDBREAK | DT_NOPREFIX);

    // Session History Card
    RECT histCard{s(24), s(394), client.right - s(24), s(576)};
    draw_round_rect(dc, histCard, s(10), BgCard, BorderCard);

    SelectObject(dc, labelFont);
    SetTextColor(dc, TextSecondary);
    RECT histTitle{histCard.left + s(16), histCard.top + s(12), histCard.left + s(240), histCard.top + s(30)};
    DrawTextW(dc, L"SESSION HISTORY", -1, &histTitle, DT_LEFT | DT_SINGLELINE);

    SelectObject(dc, subFont);
    SetTextColor(dc, TextMuted);
    RECT histHint{histCard.left + s(240), histCard.top + s(12), histCard.right - s(16), histCard.top + s(30)};
    DrawTextW(dc, L"Last 50 events \u00B7 memory only", -1, &histHint, DT_RIGHT | DT_SINGLELINE);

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

        auto s = [window](int value) { return dpi_scale(window, value); };
        auto mkFont = [&](int px, int weight, const wchar_t* face = L"Segoe UI") {
            return CreateFontW(-s(px), 0, 0, 0, weight, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH, face);
        };
        headingFont = mkFont(23, FW_SEMIBOLD);
        rpmFont = mkFont(28, FW_SEMIBOLD);
        bodyFont = mkFont(14, FW_NORMAL);
        subFont = mkFont(13, FW_NORMAL);
        labelFont = mkFont(12, FW_SEMIBOLD);
        buttonFont = mkFont(14, FW_SEMIBOLD);
        monoFont = mkFont(13, FW_NORMAL, L"Consolas");
        inputBrush = CreateSolidBrush(BgInput);

        auto mkButton = [&](const wchar_t* text, int x, int y, int width, int height, int id) {
            return CreateWindowW(L"BUTTON", text, WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_OWNERDRAW,
                s(x), s(y), s(width), s(height), window,
                reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), nullptr, nullptr);
        };

        // Controls card buttons (inside x=24..636, y=210..380)
        normalButton = mkButton(L"Normal cooling", 40, 248, 146, 38, Normal);
        turboButton = mkButton(L"Turbo test (5s)", 196, 248, 148, 38, Turbo);
        boostButton = mkButton(L"Boost test (3s)", 354, 248, 146, 38, Boost);
        stopButton = mkButton(L"Stop", 510, 248, 110, 38, Stop);

        // History edit inside History card (x=24..636, y=394..576)
        historyWindow = CreateWindowW(L"EDIT", L"",
            WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_MULTILINE | ES_READONLY | ES_AUTOVSCROLL | WS_VSCROLL,
            s(40), s(430), s(580), s(132), window,
            reinterpret_cast<HMENU>(static_cast<INT_PTR>(HistoryEdit)), nullptr, nullptr);
        SendMessageW(historyWindow, WM_SETFONT, reinterpret_cast<WPARAM>(monoFont), TRUE);
        SendMessageW(historyWindow, EM_SETLIMITTEXT, 32768, 0);

        // Footer buttons
        hideButton = mkButton(L"Hide to tray", 24, 592, 130, 34, Hide);
        copyButton = mkButton(L"Copy history", 164, 592, 130, 34, CopyHistory);
        refreshButton = mkButton(L"Refresh RPM", 304, 592, 130, 34, RefreshRpm);
        exitButton = mkButton(L"Exit", 536, 592, 100, 34, Exit);

        status(eligible ? L"Ready. No fan commands have been sent.\r\nModel 80NV / BIOS CDCN54WW matched; live RPM reads GameZone WMI."
                        : L"Controls disabled. This build is restricted to model 80NV / BIOS CDCN54WW.");
        buttons();
        taskbarCreated = RegisterWindowMessageW(L"TaskbarCreated");
        if (!add_tray()) status(L"Tray unavailable. The window will stay accessible; Close exits the app.");
        record(smokeTest ? L"SIMULATION: hardware access disabled." : L"Session started. No fan commands sent on launch.");
        if (!eligible) record(L"Controls unavailable: model/BIOS gate or event initialization did not pass.");
        start_rpm_polling();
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
        return 1; // Double-buffered WM_PAINT handles full client area.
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
        else if (LOWORD(wparam) == RefreshRpm) request_rpm_refresh();
        else if (LOWORD(wparam) == Normal) start_action(companion::ManualAction::Normal);
        else if (LOWORD(wparam) == Boost) start_action(companion::ManualAction::DustBoost);
        else if (LOWORD(wparam) == Turbo) {
            start_action(recovery.turboOffRequired ? companion::ManualAction::TurboOff
                                                   : companion::ManualAction::TurboExperiment);
        }
        else if (LOWORD(wparam) == Stop && active) {
            SetEvent(stopEvent);
            record(L"Stop requested; restore command follows when the current call completes.");
            status(L"Stop requested. Waiting for the current call, then restoring cooling state.");
        }
        return 0;
    case RpmUpdated: {
        std::unique_ptr<RpmSnapshot> snapshot(reinterpret_cast<RpmSnapshot*>(lparam));
        rpmPolling.store(false);
        if (snapshot) {
            lastRpm = *snapshot;
            update_tip();
            InvalidateRect(window, nullptr, FALSE);
        }
        return 0;
    }
    case Completed: {
        std::unique_ptr<Request> request(reinterpret_cast<Request*>(lparam));
        active = false;
        KillTimer(window, PendingTimer);
        const auto action = request->action;
        const auto& result = request->outcome;
        const bool isElevated = action == companion::ManualAction::DustBoost || action == companion::ManualAction::TurboExperiment;
        const unsigned finalError = isElevated ? result.restoreError : result.requestedError;
        recovery.completed_action(action, result);
        if (finalError == 0) {
            if (action == companion::ManualAction::TurboExperiment) {
                status(result.requestedError == 0
                    ? L"GameZone accepted Turbo On and Turbo Off. Watch Fan 1 & Fan 2 RPM to verify response."
                    : L"Turbo On failed (" + error_text(result.requestedError) + L"). Subsequent Turbo Off was accepted.");
            } else if (action == companion::ManualAction::TurboOff) {
                status(L"GameZone accepted Turbo Off. Recovery complete; tests unlocked.");
            } else if (action == companion::ManualAction::DustBoost) {
                status(result.requestedError == 0
                    ? L"Driver accepted Boost and subsequent Normal. Watch Fan 1 & Fan 2 RPM to verify response."
                    : L"Boost failed (" + error_text(result.requestedError) + L"). Subsequent Normal was accepted.");
            } else {
                status(L"Driver accepted Normal cooling. Watch Fan 1 & Fan 2 RPM and temperatures.");
            }
        } else {
            const bool turboFail = action == companion::ManualAction::TurboExperiment || action == companion::ManualAction::TurboOff;
            status((turboFail ? L"Turbo Off restore failed (" : L"Normal request failed (") +
                error_text(finalError) + L").\r\nFan state unknown. " +
                (turboFail ? L"Use Retry Turbo Off to unlock tests." : L"Retry Normal to unlock tests."));
            record(turboFail ? L"Recovery required. Tests blocked until Turbo Off is accepted."
                             : L"Recovery required. Tests blocked until a Normal request is accepted.");
            closeAfter = false;
            show_window();
        }
        buttons();
        if (IsWindowVisible(window)) request_rpm_refresh();
        if (closeAfter && finalError == 0) {
            if (recovery.turboOffRequired) start_action(companion::ManualAction::TurboOff);
            else if (recovery.normalRequired) start_action(companion::ManualAction::Normal);
            else DestroyWindow(window);
        }
        return 0;
    }
    case WM_CLOSE:
        if (trayAvailable) { hide_window(); return 0; }
        [[fallthrough]];
    case RequestExit:
        if (active) {
            closeAfter = true;
            SetEvent(stopEvent);
            status(L"Restoring cooling state before closing. Waiting for the current call.");
        } else if (recovery.turboOffRequired) {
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
        const bool isTurbo = action == companion::ManualAction::TurboExperiment || action == companion::ManualAction::TurboOff;
        KillTimer(window, PendingTimer);
        if (phase == 2) {
            status(isTurbo ? L"Turbo On accepted. Waiting up to 5 seconds before restoring Turbo Off."
                           : L"Boost accepted. Waiting up to 3 seconds before requesting Normal.");
            if (IsWindowVisible(window)) request_rpm_refresh();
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
        const bool isTurbo = result->action == companion::ManualAction::TurboExperiment ||
                             result->action == companion::ManualAction::TurboOff;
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
        if (wparam == RpmTimer) {
            if (IsWindowVisible(window)) request_rpm_refresh();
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
                start_action(companion::ManualAction::TurboExperiment);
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
                start_action(companion::ManualAction::TurboExperiment);
                return 0;
            }
            if (recoverySmokePhase == 3) {
                const unsigned before = commandAttempts.load();
                const bool turboLocked = recovery.turboOffRequired && !IsWindowEnabled(boostButton) &&
                                         IsWindowEnabled(turboButton);
                start_action(companion::ManualAction::DustBoost);
                start_action(companion::ManualAction::TurboExperiment);
                if (!turboLocked || commandAttempts.load() != before || before != 5 ||
                    history_text().find(L"SIMULATED Turbo Off failed") == std::wstring::npos) {
                    KillTimer(window, SmokeTimer); DestroyWindow(window); PostQuitMessage(1); return 0;
                }
                simulatedTurboOffFailure.store(false);
                recoverySmokePhase = 4;
                start_action(companion::ManualAction::TurboOff);
                return 0;
            }
            KillTimer(window, SmokeTimer);
            const bool passed = !recovery.needs_recovery() && IsWindowEnabled(boostButton) &&
                                IsWindowEnabled(turboButton) && commandAttempts.load() == 6 &&
                                history_text().find(L"SIMULATED Turbo Off accepted") != std::wstring::npos;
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
            // 3 means no Explorer tray on this desktop; fallback Exit still exercised.
            PostQuitMessage(passed && commandAttempts.load() == 0 ? (hadTray ? 0 : 3) : 1);
        }
        return 0;
    case WM_POWERBROADCAST:
        if (wparam == PBT_APMSUSPEND && active) SetEvent(stopEvent);
        return TRUE;
    case WM_DESTROY:
        appClosing.store(true);
        stop_rpm_polling();
        if (trayAvailable) Shell_NotifyIconW(NIM_DELETE, &tray);
        if (stopEvent) CloseHandle(stopEvent);
        if (bodyFont) DeleteObject(bodyFont);
        if (headingFont) DeleteObject(headingFont);
        if (subFont) DeleteObject(subFont);
        if (labelFont) DeleteObject(labelFont);
        if (rpmFont) DeleteObject(rpmFont);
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
    // CI startup check exits before device access or commands, including on matching hardware.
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
    // The preceding manual preview predates the mutex. Do not run beside it.
    if (HWND existing = FindWindowW(WindowClass, nullptr)) {
        ShowWindow(existing, SW_RESTORE);
        SetForegroundWindow(existing);
        MessageBoxW(existing, L"Close the earlier manual preview before opening this version.", L"Lenovo Fan Companion", MB_OK);
        CloseHandle(single);
        if (SUCCEEDED(com)) CoUninitialize();
        return smokeTest ? 2 : 0;
    }

    appIcon = make_icon();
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
    RECT desired{0, 0, MulDiv(660, dpi, 96), MulDiv(644, dpi, 96)};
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
