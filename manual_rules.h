#pragma once
#include <algorithm>
#include <deque>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

namespace companion {
inline bool manual_target(std::wstring_view model, std::wstring_view bios) {
    return model == L"80NV" && bios == L"CDCN54WW";
}

enum class ManualAction {
    Normal,
    DustBoost,
    TurboExperiment,
    TurboOn,
    TurboOff
};

struct ManualOutcome {
    unsigned requestedError{};
    unsigned restoreError{};
};

struct ManualRecovery {
    bool normalRequired = false;
    bool turboOffRequired = false;
    bool turboActive = false;

    bool needs_recovery() const { return normalRequired || turboOffRequired; }
    bool needs_exit_restore() const { return turboActive || turboOffRequired || normalRequired; }

    bool can_boost(bool eligible, bool active) const {
        return eligible && !active && !needs_recovery() && !turboActive;
    }

    bool can_turbo(bool eligible, bool active) const {
        return eligible && !active && !needs_recovery() && !turboActive;
    }

    bool can_turbo_off(bool eligible, bool active) const {
        return eligible && !active && (turboActive || turboOffRequired);
    }

    bool can_retry_turbo_off(bool eligible, bool active) const {
        return eligible && !active && turboOffRequired;
    }

    void requested(bool boost) {
        requested_action(boost ? ManualAction::DustBoost : ManualAction::Normal);
    }

    void completed(bool boost, const ManualOutcome& result) {
        completed_action(boost ? ManualAction::DustBoost : ManualAction::Normal, result);
    }

    void requested_action(ManualAction action) {
        if (action == ManualAction::DustBoost) normalRequired = true;
        else if (action == ManualAction::TurboExperiment) turboOffRequired = true;
    }

    void completed_action(ManualAction action, const ManualOutcome& result) {
        if (action == ManualAction::DustBoost) {
            normalRequired = result.restoreError != 0;
        } else if (action == ManualAction::Normal) {
            normalRequired = result.requestedError != 0;
        } else if (action == ManualAction::TurboExperiment) {
            turboOffRequired = result.restoreError != 0;
            if (!turboOffRequired) turboActive = false;
        } else if (action == ManualAction::TurboOn) {
            if (result.requestedError == 0) {
                turboActive = true;
                turboOffRequired = false;
            } else {
                turboActive = false;
                turboOffRequired = true;
            }
        } else if (action == ManualAction::TurboOff) {
            if (result.requestedError == 0) {
                turboActive = false;
                turboOffRequired = false;
            } else {
                turboOffRequired = true;
            }
        }
    }
};

template<class T>
struct MinMax {
    std::optional<T> minValue;
    std::optional<T> maxValue;

    void record(T value) {
        if (!minValue || value < *minValue) minValue = value;
        if (!maxValue || value > *maxValue) maxValue = value;
    }

    void reset() {
        minValue.reset();
        maxValue.reset();
    }

    bool has_values() const { return minValue.has_value() && maxValue.has_value(); }
};

struct TelemetryStats {
    MinMax<unsigned> fan1;
    MinMax<unsigned> fan2;
    MinMax<double> cpu;
    MinMax<double> gpu;

    void reset() {
        fan1.reset();
        fan2.reset();
        cpu.reset();
        gpu.reset();
    }
};

enum class QuietDecision {
    StayOff,
    HoldQuiet,
    EngageQuiet,
    ExitToNormalHot,
    ExitToNormalNoSensor
};

struct QuietPolicy {
    double enterBelowC = 50.0;
    double exitAtOrAboveC = 55.0;

    static std::optional<double> hottest_temp(std::optional<double> cpu, std::optional<double> gpu) {
        if (cpu && gpu) return (*cpu >= *gpu) ? cpu : gpu;
        return cpu ? cpu : gpu;
    }

    QuietDecision evaluate(bool enabled, bool currentlyQuiet,
                           std::optional<double> cpu, std::optional<double> gpu) const {
        if (!enabled) return QuietDecision::StayOff;
        const auto hottest = hottest_temp(cpu, gpu);
        if (!hottest) {
            return currentlyQuiet ? QuietDecision::ExitToNormalNoSensor : QuietDecision::StayOff;
        }
        if (currentlyQuiet) {
            if (*hottest >= exitAtOrAboveC) return QuietDecision::ExitToNormalHot;
            return QuietDecision::HoldQuiet;
        }
        if (*hottest < enterBelowC) return QuietDecision::EngageQuiet;
        return QuietDecision::StayOff;
    }
};

enum class AutoStage {
    FirmwareAuto,
    Quiet,
    Turbo
};

enum class AutoDecision {
    Hold,
    EngageQuiet,
    PulseQuiet,
    ReleaseQuietHot,
    EngageTurbo,
    ReleaseTurboCool,
    FallbackNoSensor
};

struct AutoThresholds {
    int quietEnterC = 50;
    int turboEnterC = 80;

    static constexpr int MinQuietC = 35;
    static constexpr int MaxQuietC = 65;
    static constexpr int MinTurboC = 68;
    static constexpr int MaxTurboC = 92;
    static constexpr int QuietHysteresisC = 5;
    static constexpr int TurboHysteresisC = 6;

    void clamp() {
        quietEnterC = (std::clamp)(quietEnterC, MinQuietC, MaxQuietC);
        turboEnterC = (std::clamp)(turboEnterC, MinTurboC, MaxTurboC);
        if (turboEnterC < quietEnterC + 10) turboEnterC = (std::min)(MaxTurboC, quietEnterC + 10);
    }

    int quiet_exit_c() const { return quietEnterC + QuietHysteresisC; }
    int turbo_exit_c() const { return turboEnterC - TurboHysteresisC; }
};

struct AutoPolicy {
    AutoThresholds thresholds;

    AutoDecision evaluate(bool enabled, AutoStage current,
                          std::optional<double> cpu, std::optional<double> gpu) const {
        if (!enabled) return AutoDecision::Hold;
        const auto hottest = QuietPolicy::hottest_temp(cpu, gpu);
        if (!hottest) {
            return current == AutoStage::FirmwareAuto ? AutoDecision::Hold : AutoDecision::FallbackNoSensor;
        }
        const double t = *hottest;
        if (current == AutoStage::Turbo) {
            if (t <= static_cast<double>(thresholds.turbo_exit_c())) return AutoDecision::ReleaseTurboCool;
            return AutoDecision::Hold;
        }
        if (t >= static_cast<double>(thresholds.turboEnterC)) {
            return AutoDecision::EngageTurbo;
        }
        if (current == AutoStage::Quiet) {
            if (t >= static_cast<double>(thresholds.quiet_exit_c())) return AutoDecision::ReleaseQuietHot;
            return AutoDecision::PulseQuiet;
        }
        if (t < static_cast<double>(thresholds.quietEnterC)) {
            return AutoDecision::EngageQuiet;
        }
        return AutoDecision::Hold;
    }
};

struct AutoPowerState {
    bool enabled = false;
    bool suspended = false;
    AutoStage stage = AutoStage::FirmwareAuto;

    // Returns true when this ended Auto (running, or paused and due to resume).
    bool set_manual_override() {
        const bool endedAuto = enabled || suspended;
        enabled = false;
        suspended = false;
        stage = AutoStage::FirmwareAuto;
        return endedAuto;
    }

    bool on_suspend() {
        const bool wasEnabled = enabled;
        if (enabled) suspended = true;
        enabled = false;
        stage = AutoStage::FirmwareAuto;
        return wasEnabled;
    }

    bool on_resume_ready(bool eligible, bool needsRecovery, bool turboActive) {
        if (!suspended) return false;
        suspended = false;
        if (!eligible || needsRecovery || turboActive) return false;
        enabled = true;
        stage = AutoStage::FirmwareAuto;
        return true;
    }
};

inline const wchar_t* auto_button_label(const AutoPowerState& state) {
    if (state.suspended) return L"Auto: PAUSED";
    if (!state.enabled) return L"Auto: OFF";
    if (state.stage == AutoStage::Quiet) return L"Auto: QUIET";
    if (state.stage == AutoStage::Turbo) return L"Auto: TURBO";
    return L"Auto: ON";
}

inline const wchar_t* tray_mode_tag(const AutoPowerState& state, bool turboActive) {
    if (state.enabled && state.stage == AutoStage::Turbo) return L" [AUTO-TURBO]";
    if (turboActive) return state.enabled || state.suspended ? L" [TURBO]" : L" [TURBO, AUTO OFF]";
    if (state.enabled && state.stage == AutoStage::Quiet) return L" [AUTO-QUIET]";
    if (state.enabled) return L" [AUTO]";
    if (state.suspended) return L" [RESUMING]";
    return L" [AUTO OFF]";
}

class SessionHistory {
    std::deque<std::wstring> records;
public:
    void add(std::wstring entry) {
        if (entry.size() > 600) entry.resize(600);
        if (records.size() == 50) records.pop_front();
        records.push_back(std::move(entry));
    }
    const std::deque<std::wstring>& entries() const { return records; }
};

inline double rpm_bar_ratio(unsigned rpm, unsigned referenceMax = 4000u) {
    if (referenceMax == 0u) return 0.0;
    const double ratio = static_cast<double>(rpm) / static_cast<double>(referenceMax);
    return (std::clamp)(ratio, 0.0, 1.0);
}

inline double temp_bar_ratio(double celsius, double minC = 30.0, double maxC = 95.0) {
    if (maxC <= minC) return 0.0;
    const double ratio = (celsius - minC) / (maxC - minC);
    return (std::clamp)(ratio, 0.0, 1.0);
}

inline std::optional<double> tenths_kelvin_to_celsius(unsigned tenthsKelvin) {
    const double celsius = static_cast<double>(tenthsKelvin) / 10.0 - 273.15;
    if (celsius <= 0.0 || celsius > 125.0) return std::nullopt;
    return celsius;
}

template<class Send, class Wait>
ManualOutcome manual_sequence(bool boost, Send send, Wait wait) {
    ManualOutcome result;
    result.requestedError = send(boost ? 1u : 0u);
    if (boost) {
        if (result.requestedError == 0) wait();
        // Restore even if the elevated request failed: an error does not establish firmware state.
        result.restoreError = send(0u);
    }
    return result;
}
}
