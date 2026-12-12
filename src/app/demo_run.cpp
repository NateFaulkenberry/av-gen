#include "app/demo_run.hpp"

#include <fmt/format.h>

#include <algorithm>

namespace avgen::app {

const char* demoVerdictName(DemoVerdict v) {
    switch (v) {
    case DemoVerdict::Pass: return "PASS";
    case DemoVerdict::Fail: return "FAIL";
    case DemoVerdict::Skip: return "SKIP";
    case DemoVerdict::NotRun: return "NOT RUN";
    }
    return "?";
}

std::string demoClip(std::string_view text, std::size_t max) {
    std::string out;
    out.reserve(std::min(text.size(), max + 3));
    for (const char c : text) {
        out.push_back(c == '\n' || c == '\r' || c == '\t' ? ' ' : c);
    }
    if (out.size() > max) {
        out.resize(max);
        out += "...";
    }
    return out;
}

DemoRun::DemoRun(std::string arm, std::filesystem::path outDir) : arm_(std::move(arm)), outDir_(std::move(outDir)) {}

void DemoRun::declare(std::string key, std::string name) {
    for (DemoStepRecord& s : steps_) {
        if (s.key == key) {
            s.name = std::move(name);
            return;
        }
    }
    steps_.push_back(DemoStepRecord{std::move(key), std::move(name), std::nullopt, {}, -1.0});
}

void DemoRun::addPhase(DemoPhase phase) { phases_.push_back(std::move(phase)); }

DemoStepRecord& DemoRun::slot(const std::string& key) {
    for (DemoStepRecord& s : steps_) {
        if (s.key == key) {
            return s;
        }
    }
    steps_.push_back(DemoStepRecord{key, "step", std::nullopt, {}, -1.0});
    return steps_.back();
}

void DemoRun::say(bool ok, const std::string& line) const {
    if (sink) {
        sink(ok, line);
    }
}

bool DemoRun::record(const std::string& key, DemoVerdict v, const std::string& detail) {
    DemoStepRecord& s = slot(key);
    if (s.verdict) {
        say(true, fmt::format("ui-script {}: step {} {}: already {}; a later {} ({}) was not recorded", arm_, s.key, s.name,
                              demoVerdictName(*s.verdict), demoVerdictName(v), demoClip(detail)));
        return false;
    }
    s.verdict = v;
    s.detail = demoClip(detail, 400);
    s.at = now_;
    say(v != DemoVerdict::Fail && v != DemoVerdict::NotRun,
        fmt::format("ui-script {}: step {} {}: {} {}", arm_, s.key, s.name, demoVerdictName(v), s.detail));
    return true;
}

bool DemoRun::pass(const std::string& key, const std::string& detail) { return record(key, DemoVerdict::Pass, detail); }
bool DemoRun::fail(const std::string& key, const std::string& detail) { return record(key, DemoVerdict::Fail, detail); }
bool DemoRun::skip(const std::string& key, const std::string& detail) { return record(key, DemoVerdict::Skip, detail); }

bool DemoRun::recorded(const std::string& key) const {
    return std::any_of(steps_.begin(), steps_.end(), [&](const DemoStepRecord& s) { return s.key == key && s.verdict; });
}

std::optional<DemoVerdict> DemoRun::verdict(const std::string& key) const {
    for (const DemoStepRecord& s : steps_) {
        if (s.key == key) {
            return s.verdict;
        }
    }
    return std::nullopt;
}

void DemoRun::capture(std::string name) { captures_.push_back(outDir_ / std::move(name)); }

std::optional<std::filesystem::path> DemoRun::takeCapture() {
    if (captures_.empty()) {
        return std::nullopt;
    }
    std::filesystem::path p = std::move(captures_.front());
    captures_.pop_front();
    return p;
}

void DemoRun::endPhase() {
    ++phase_;
    phaseBegun_ = false;
    phaseStarted_ = now_;
}

void DemoRun::stop(const std::string& why) {
    if (stopped_) {
        return;
    }
    stopped_ = true;
    say(false, fmt::format("ui-script {}: stopped: {}", arm_, demoClip(why)));
}

bool DemoRun::tick(double seconds) {
    now_ = seconds;
    if (finished_) {
        return true;
    }
    if (!stopped_ && phase_ < phases_.size()) {
        DemoPhase& p = phases_[phase_];
        if (!phaseBegun_) {
            phaseBegun_ = true;
            phaseStarted_ = now_;
            say(true, fmt::format("ui-script {}: phase '{}' (up to {:.0f} s)", arm_, p.name, p.timeoutSeconds));
            if (p.begin) {
                p.begin();
            }
        }
        if (stopped_) {
            return false; // `begin` stopped the run: the next frame finishes it
        }
        if (p.poll && p.poll()) {
            endPhase();
        } else if (now_ - phaseStarted_ > p.timeoutSeconds) {
            const std::string why = fmt::format("phase '{}' timed out after {:.0f} s{}{}", p.name, p.timeoutSeconds,
                                                p.timeoutReason.empty() ? "" : ": ", p.timeoutReason);
            for (const std::string& key : p.steps) {
                if (!recorded(key)) {
                    (void)record(key, p.timeoutIsSkip ? DemoVerdict::Skip : DemoVerdict::Fail, why);
                }
            }
            const bool required = p.required;
            endPhase();
            if (required) {
                stop(why);
            }
        }
        return false;
    }
    // Every phase ran, or the run was stopped: what nothing recorded is NOT RUN. Then the captures drain.
    for (DemoStepRecord& s : steps_) {
        if (!s.verdict) {
            (void)record(s.key, DemoVerdict::NotRun, stopped_ ? "the run was stopped before this step" : "no phase recorded this step");
        }
    }
    if (!captures_.empty()) {
        return false;
    }
    finished_ = true;
    return true;
}

int DemoRun::failures() const {
    int n = 0;
    for (const DemoStepRecord& s : steps_) {
        n += (!s.verdict || *s.verdict == DemoVerdict::Fail || *s.verdict == DemoVerdict::NotRun) ? 1 : 0;
    }
    return n;
}

std::vector<std::string> DemoRun::summary() const {
    std::vector<std::string> out;
    int counts[4] = {0, 0, 0, 0};
    for (const DemoStepRecord& s : steps_) {
        const DemoVerdict v = s.verdict.value_or(DemoVerdict::NotRun);
        ++counts[static_cast<int>(v)];
        out.push_back(fmt::format("ui-script {}: | {:<3} | {:<24} | {:<7} | {}", arm_, s.key, s.name, demoVerdictName(v),
                                  s.detail));
    }
    out.push_back(fmt::format("ui-script {}: summary: {} PASS, {} SKIP, {} FAIL, {} NOT RUN", arm_, counts[0], counts[2],
                              counts[1], counts[3]));
    return out;
}

} // namespace avgen::app
