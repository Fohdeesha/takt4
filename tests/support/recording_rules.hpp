#pragma once

// What a control surface asked of the rules, with no output thread to ask.
//
// `control::RuleControl` is an interface precisely so that this can exist: the live
// implementation is `output::OutputRunner`, which owns a Link session, three sockets and a
// thread — none of which a test about an *address table* has any business building. Shared
// by tests/control/osc_control_test.cpp and tests/control/midi_control_test.cpp, because
// rules are addressed over both surfaces and the claim is the same either way.
//
// The calls come from whichever thread the surface runs on, so this is written to be
// safe on one: RtMidi's callback and the OSC receiver's loop both reach it directly.

#include "core/control/rule_control.hpp"

#include <algorithm>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace takt4::testing {

class RecordingRules final : public control::RuleControl {
public:
    void panic(bool engaged) override {
        const std::lock_guard<std::mutex> lock(mutex_);
        panics_.push_back(engaged);
    }

    bool setRuleEnabled(std::string_view id, bool enabled) override {
        const std::lock_guard<std::mutex> lock(mutex_);
        if (!full_) {
            enables_.emplace_back(std::string(id), enabled);
        }
        return !full_;
    }

    bool flipRule(std::string_view id) override {
        const std::lock_guard<std::mutex> lock(mutex_);
        if (!full_) {
            flips_.emplace_back(id);
        }
        return !full_;
    }

    bool setRuleMuted(std::string_view id, bool muted) override {
        const std::lock_guard<std::mutex> lock(mutex_);
        if (!full_) {
            mutes_.emplace_back(std::string(id), muted);
        }
        return !full_;
    }

    bool setRuleRate(std::string_view id, double factor, bool relative) override {
        const std::lock_guard<std::mutex> lock(mutex_);
        if (!full_) {
            rates_.push_back(Rate{std::string(id), factor, relative});
        }
        return !full_;
    }

    bool fireManual() override {
        const std::lock_guard<std::mutex> lock(mutex_);
        manuals_ += full_ ? 0 : 1;
        return !full_;
    }

    /// As if as many orders were waiting as may: every one that can be turned away is.
    void setFull(bool full) {
        const std::lock_guard<std::mutex> lock(mutex_);
        full_ = full;
    }

    void setBar(std::int64_t bar) override {
        const std::lock_guard<std::mutex> lock(mutex_);
        bars_.push_back(bar);
    }

    /// Every rule there is an order for, unless a test has said which there are (`setRules`).
    bool hasRule(std::string_view id) const override {
        const std::lock_guard<std::mutex> lock(mutex_);
        return !rules_ || id == "all" ||
               std::any_of(rules_->begin(), rules_->end(),
                           [id](const remote::RuleRow& rule) { return rule.id == id; });
    }
    bool halted() const override {
        const std::lock_guard<std::mutex> lock(mutex_);
        return !panics_.empty() && panics_.back();
    }
    std::vector<remote::RuleRow> ruleRows() override {
        const std::lock_guard<std::mutex> lock(mutex_);
        return rules_.value_or(std::vector<remote::RuleRow>{});
    }
    void setRules(std::vector<remote::RuleRow> rules) {
        const std::lock_guard<std::mutex> lock(mutex_);
        rules_ = std::move(rules);
    }

    /// Each `/ctl/bar` as it was asked for.
    std::vector<std::int64_t> bars() const {
        const std::lock_guard<std::mutex> lock(mutex_);
        return bars_;
    }

    /// How many times `/ctl/manual` was asked for.
    int manuals() const {
        const std::lock_guard<std::mutex> lock(mutex_);
        return manuals_;
    }

    /// One `rule/<id>/{double,halve,rate,reset}` as it was asked for. `relative` is what
    /// separates the button spellings from the fader one, so it has to be recorded.
    struct Rate {
        std::string id;
        double factor = 1.0;
        bool relative = false;
    };

    /// Every `panic` in order, as the state it was asked for — PANIC's latch means `false` is
    /// a release and not a repeat, so the sequence matters and a count would not do.
    std::vector<bool> panics() const {
        const std::lock_guard<std::mutex> lock(mutex_);
        return panics_;
    }

    /// Every `rule/<id>/enable`, in order, as (id, state).
    std::vector<std::pair<std::string, bool>> enables() const {
        const std::lock_guard<std::mutex> lock(mutex_);
        return enables_;
    }

    /// Every rule turned the other way round, in order.
    std::vector<std::string> flips() const {
        const std::lock_guard<std::mutex> lock(mutex_);
        return flips_;
    }

    /// Every `rule/<id>/mute`, in order, as (id, state).
    std::vector<std::pair<std::string, bool>> mutes() const {
        const std::lock_guard<std::mutex> lock(mutex_);
        return mutes_;
    }

    /// Every rate change, in order.
    std::vector<Rate> rates() const {
        const std::lock_guard<std::mutex> lock(mutex_);
        return rates_;
    }

private:
    mutable std::mutex mutex_;
    std::vector<bool> panics_;
    std::vector<std::pair<std::string, bool>> enables_;
    std::vector<std::string> flips_;
    std::vector<std::pair<std::string, bool>> mutes_;
    std::vector<Rate> rates_;
    std::vector<std::int64_t> bars_;
    int manuals_ = 0;
    bool full_ = false;
    std::optional<std::vector<remote::RuleRow>> rules_;
};

} // namespace takt4::testing
