#pragma once
#include <algorithm>
#include <deque>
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
    TurboOff
};

struct ManualOutcome {
    unsigned requestedError{};
    unsigned restoreError{};
};

struct ManualRecovery {
    bool normalRequired = false;
    bool turboOffRequired = false;

    bool needs_recovery() const { return normalRequired || turboOffRequired; }

    bool can_boost(bool eligible, bool active) const {
        return eligible && !active && !needs_recovery();
    }

    bool can_turbo(bool eligible, bool active) const {
        return eligible && !active && !needs_recovery();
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
        if (action == ManualAction::DustBoost) normalRequired = result.restoreError != 0;
        else if (action == ManualAction::Normal) normalRequired = result.requestedError != 0;
        else if (action == ManualAction::TurboExperiment) turboOffRequired = result.restoreError != 0;
        else if (action == ManualAction::TurboOff) turboOffRequired = result.requestedError != 0;
    }
};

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
