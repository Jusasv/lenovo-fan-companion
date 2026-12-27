#include "manual_rules.h"
#include <cmath>
#include <cstdlib>
#include <iostream>
#include <vector>

int main() {
    int failures = 0;
    int checks = 0;
    auto check = [&](bool value) { ++checks; if (!value) ++failures; };
    using namespace companion;

    check(manual_target(L"80NV", L"CDCN54WW"));
    check(!manual_target(L"80NV", L"UNKNOWN"));
    check(!manual_target(L"OTHER", L"CDCN54WW"));

    std::vector<unsigned> calls;
    bool waited = false;
    auto send = [&](unsigned mode) { calls.push_back(mode); return 0u; };
    auto wait = [&] { waited = true; };

    auto result = manual_sequence(false, send, wait);
    check(calls == std::vector<unsigned>{0} && !waited && result.requestedError == 0);
    calls.clear();
    result = manual_sequence(true, send, wait);
    check(calls == std::vector<unsigned>({1, 0}) && waited && result.restoreError == 0);
    calls.clear(); waited = false;
    result = manual_sequence(true, [&](unsigned mode) { calls.push_back(mode); return mode ? 5u : 0u; }, wait);
    check(calls == std::vector<unsigned>({1, 0}) && !waited && result.requestedError == 5);
    result = manual_sequence(true, [](unsigned mode) { return mode ? 0u : 5u; }, wait);
    check(result.restoreError == 5);
    result = manual_sequence(false, [](unsigned) { return 32u; }, wait);
    check(result.requestedError == 32);

    ManualRecovery recovery;
    check(recovery.can_boost(true, false));
    check(recovery.can_turbo(true, false));
    check(!recovery.can_turbo_off(true, false));
    check(!recovery.needs_exit_restore());
    check(!recovery.can_boost(false, false) && !recovery.can_boost(true, true));
    check(!recovery.can_turbo(false, false) && !recovery.can_turbo(true, true));

    // EnergyDrv Boost / Normal recovery lockout blocks both Boost and Turbo.
    recovery.requested(true);
    check(recovery.normalRequired && recovery.needs_recovery());
    check(!recovery.can_boost(true, false) && !recovery.can_turbo(true, false));
    recovery.completed(true, {0, 31});
    check(recovery.normalRequired && !recovery.can_boost(true, false) && !recovery.can_turbo(true, false));
    recovery.completed(false, {5, 0});
    check(recovery.normalRequired);
    recovery.completed(false, {0, 0});
    check(!recovery.normalRequired && !recovery.needs_recovery());
    check(recovery.can_boost(true, false) && recovery.can_turbo(true, false));

    // Sustained TurboOn / TurboOff lifecycle & recovery lockout.
    recovery.completed_action(ManualAction::TurboOn, {0, 0});
    check(recovery.turboActive && !recovery.turboOffRequired && recovery.needs_exit_restore());
    check(!recovery.can_boost(true, false) && !recovery.can_turbo(true, false));
    check(recovery.can_turbo_off(true, false));
    recovery.completed_action(ManualAction::TurboOff, {31, 0});
    check(recovery.turboOffRequired && recovery.needs_recovery() && recovery.can_turbo_off(true, false));
    recovery.completed_action(ManualAction::TurboOff, {0, 0});
    check(!recovery.turboActive && !recovery.turboOffRequired && !recovery.needs_exit_restore());
    check(recovery.can_boost(true, false) && recovery.can_turbo(true, false));

    // Failed TurboOn requires TurboOff recovery.
    recovery.completed_action(ManualAction::TurboOn, {5, 0});
    check(!recovery.turboActive && recovery.turboOffRequired && recovery.can_retry_turbo_off(true, false));
    recovery.completed_action(ManualAction::TurboOff, {0, 0});
    check(!recovery.needs_recovery());

    // QuietPolicy (<50 C enter, >=55 C exit, missing sensor safety).
    QuietPolicy quiet;
    check(quiet.evaluate(false, false, 40.0, 38.0) == QuietDecision::StayOff);
    check(quiet.evaluate(true, false, std::nullopt, std::nullopt) == QuietDecision::StayOff);
    check(quiet.evaluate(true, true, std::nullopt, std::nullopt) == QuietDecision::ExitToNormalNoSensor);
    check(quiet.evaluate(true, false, 48.0, 44.0) == QuietDecision::EngageQuiet);
    check(quiet.evaluate(true, false, 50.0, 44.0) == QuietDecision::StayOff);
    check(quiet.evaluate(true, false, 45.0, 52.0) == QuietDecision::StayOff); // Hottest GPU blocks engage.
    check(quiet.evaluate(true, true, 52.0, 48.0) == QuietDecision::HoldQuiet); // Hysteresis band holds.
    check(quiet.evaluate(true, true, 55.0, 48.0) == QuietDecision::ExitToNormalHot);
    check(quiet.evaluate(true, true, 45.0, 56.0) == QuietDecision::ExitToNormalHot);

    // TelemetryStats Min/Max recording and reset.
    TelemetryStats stats;
    check(!stats.fan1.has_values() && !stats.cpu.has_values());
    stats.fan1.record(2600u);
    stats.fan1.record(2100u);
    stats.fan1.record(3400u);
    check(stats.fan1.has_values() && *stats.fan1.minValue == 2100u && *stats.fan1.maxValue == 3400u);
    stats.cpu.record(52.5);
    stats.cpu.record(41.0);
    stats.cpu.record(68.5);
    check(stats.cpu.has_values() && *stats.cpu.minValue == 41.0 && *stats.cpu.maxValue == 68.5);
    stats.reset();
    check(!stats.fan1.has_values() && !stats.cpu.has_values());

    // Visual bar ratios.
    check(std::abs(rpm_bar_ratio(0u) - 0.0) < 1e-9);
    check(std::abs(rpm_bar_ratio(2000u, 4000u) - 0.5) < 1e-9);
    check(std::abs(rpm_bar_ratio(6000u, 4000u) - 1.0) < 1e-9);
    check(std::abs(rpm_bar_ratio(2600u, 0u) - 0.0) < 1e-9);
    check(std::abs(temp_bar_ratio(30.0) - 0.0) < 1e-9);
    check(std::abs(temp_bar_ratio(95.0) - 1.0) < 1e-9);
    check(std::abs(temp_bar_ratio(110.0) - 1.0) < 1e-9);

    // Tenths-of-Kelvin conversion (ACPI TZ00).
    const auto tzValid = tenths_kelvin_to_celsius(3172u);
    check(tzValid.has_value() && std::abs(*tzValid - 44.05) < 1e-6);
    check(!tenths_kelvin_to_celsius(0u));
    check(!tenths_kelvin_to_celsius(2731u)); // <= 0 C rejected.
    check(!tenths_kelvin_to_celsius(4500u)); // > 125 C rejected.

    // 3-stage AutoPolicy (Quiet <-> FirmwareAuto <-> Auto-Turbo) & threshold clamping.
    AutoPolicy autoPol;
    autoPol.thresholds.quietEnterC = 10;
    autoPol.thresholds.turboEnterC = 120;
    autoPol.thresholds.clamp();
    check(autoPol.thresholds.quietEnterC == AutoThresholds::MinQuietC);
    check(autoPol.thresholds.turboEnterC == AutoThresholds::MaxTurboC);
    autoPol.thresholds.quietEnterC = 65;
    autoPol.thresholds.turboEnterC = 68;
    autoPol.thresholds.clamp();
    check(autoPol.thresholds.turboEnterC == 75); // Maintains >= 10 C gap.

    autoPol.thresholds = {50, 80};
    check(autoPol.evaluate(false, AutoStage::FirmwareAuto, 40.0, std::nullopt) == AutoDecision::Hold);
    check(autoPol.evaluate(true, AutoStage::FirmwareAuto, std::nullopt, std::nullopt) == AutoDecision::Hold);
    check(autoPol.evaluate(true, AutoStage::Quiet, std::nullopt, std::nullopt) == AutoDecision::FallbackNoSensor);
    check(autoPol.evaluate(true, AutoStage::Turbo, std::nullopt, std::nullopt) == AutoDecision::FallbackNoSensor);
    check(autoPol.evaluate(true, AutoStage::FirmwareAuto, 46.0, std::nullopt) == AutoDecision::EngageQuiet);
    check(autoPol.evaluate(true, AutoStage::Quiet, 52.0, std::nullopt) == AutoDecision::PulseQuiet);
    check(autoPol.evaluate(true, AutoStage::Quiet, 55.0, std::nullopt) == AutoDecision::ReleaseQuietHot);
    check(autoPol.evaluate(true, AutoStage::FirmwareAuto, 65.0, std::nullopt) == AutoDecision::Hold);
    check(autoPol.evaluate(true, AutoStage::FirmwareAuto, 80.0, std::nullopt) == AutoDecision::EngageTurbo);
    check(autoPol.evaluate(true, AutoStage::Quiet, 82.0, std::nullopt) == AutoDecision::EngageTurbo);
    check(autoPol.evaluate(true, AutoStage::Turbo, 76.0, std::nullopt) == AutoDecision::Hold);
    check(autoPol.evaluate(true, AutoStage::Turbo, 74.0, std::nullopt) == AutoDecision::ReleaseTurboCool);

    // AutoPowerState suspend/resume transitions.
    AutoPowerState power;
    check(!power.on_suspend() && !power.suspended);
    power.enabled = true;
    power.stage = AutoStage::Quiet;
    check(power.on_suspend() && !power.enabled && power.suspended && power.stage == AutoStage::FirmwareAuto);
    check(!power.on_resume_ready(true, true, false)); // Recovery blocks resume and clears suspended.
    check(!power.enabled && !power.suspended);
    power.enabled = true;
    power.stage = AutoStage::Turbo;
    check(power.on_suspend() && power.suspended);
    check(power.on_resume_ready(true, false, false) && power.enabled && !power.suspended && power.stage == AutoStage::FirmwareAuto);
    power.on_suspend();
    power.set_manual_override();
    check(!power.suspended && !power.on_resume_ready(true, false, false));

    // Auto OFF is always visible, and a manual override reports whether it ended Auto.
    AutoPowerState shown;
    const auto label = [&shown] { return std::wstring(auto_button_label(shown)); };
    const auto tag = [&shown](bool turbo) { return std::wstring(tray_mode_tag(shown, turbo)); };
    check(label() == L"Auto: OFF" && tag(false) == L" [AUTO OFF]" && tag(true) == L" [TURBO, AUTO OFF]");
    check(!shown.set_manual_override()); // Already off: nothing to announce.
    shown.enabled = true;
    check(label() == L"Auto: ON" && tag(false) == L" [AUTO]");
    shown.stage = AutoStage::Quiet;
    check(label() == L"Auto: QUIET" && tag(false) == L" [AUTO-QUIET]");
    shown.stage = AutoStage::Turbo;
    check(label() == L"Auto: TURBO" && tag(true) == L" [AUTO-TURBO]");
    check(shown.set_manual_override() && label() == L"Auto: OFF");
    shown.enabled = true;
    shown.on_suspend();
    check(label() == L"Auto: PAUSED" && tag(false) == L" [RESUMING]" && tag(true) == L" [TURBO]");
    check(shown.set_manual_override() && label() == L"Auto: OFF"); // Cancels a pending resume.

    SessionHistory history;
    check(history.entries().empty());
    for (int index = 0; index < 55; ++index) history.add(std::to_wstring(index));
    check(history.entries().size() == 50 && history.entries().front() == L"5" && history.entries().back() == L"54");
    history.add(std::wstring(900, L'x'));
    check(history.entries().size() == 50 && history.entries().back().size() == 600);

    if (failures) std::cout << "Manual sequence tests failed\n";
    else std::cout << checks << " manual sequence/recovery/quiet/stats/history checks passed\n";
    return failures ? EXIT_FAILURE : EXIT_SUCCESS;
}
