#include "ui/studio/perform_monitor.hpp"

#include <fmt/format.h>

#include <algorithm>
#include <cmath>
#include <limits>

namespace avgen::ui::studio {

const char* rungChoiceLabel(std::size_t index) {
    static constexpr const char* kLabels[kRungChoices] = {"Auto", "Ultra", "High", "Medium", "Low", "Emergency"};
    return index < kRungChoices ? kLabels[index] : "Auto";
}

std::size_t rungChoiceIndex(const std::optional<app::LiveQualityLevel>& pinned) {
    return pinned ? 1 + static_cast<std::size_t>(*pinned) : 0;
}

std::optional<app::LiveQualityLevel> rungFromChoice(std::size_t index) {
    if (index == 0 || index >= kRungChoices) {
        return std::nullopt;
    }
    return static_cast<app::LiveQualityLevel>(index - 1);
}

void PerformMonitor::Activity::observe(std::uint64_t count, double now) {
    if (last && count != *last) {
        changedAt = now;
    }
    last = count;
}

std::optional<double> PerformMonitor::Activity::age(double now) const {
    if (changedAt < 0.0) {
        return std::nullopt;
    }
    return std::max(0.0, now - changedAt);
}

void PerformMonitor::beginShow(std::uint64_t controllerMissedDeadlines, double nowSeconds) {
    ring_.clear();
    missBaseline_ = controllerMissedDeadlines;
    overBudget_ = 0;
    pictureBaseline_.reset();
    midi_ = {};
    osc_ = {};
    now_ = nowSeconds;
    seeded_ = true;
}

void PerformMonitor::update(const MonitorInputs& in, double nowSeconds) {
    in_ = in;
    now_ = nowSeconds;
    if (!seeded_) {
        beginShow(in.controllerMissedDeadlines, nowSeconds);
        in_ = in;
    }
    if (!pictureBaseline_) {
        pictureBaseline_ = in.pictures.total;
    } else if (in.pictures.total.pictures < pictureBaseline_->pictures) { // another window is measured: from 0 again
        pictureBaseline_ = app::PictureCounts{};
    }
    // A counter that went backwards (the controller was reset by a new scene) restarts the baseline, never underflows.
    if (in.controllerMissedDeadlines < missBaseline_) {
        missBaseline_ = in.controllerMissedDeadlines;
    }
    ring_.push(in.frameIntervalMs, in.gpuFrameMs, in.cpuFrameMs);
    if (in.frameIntervalMs > in.frameBudgetMs && in.frameBudgetMs > 0.0) {
        ++overBudget_;
    }
    midi_.observe(in.live.midiMessages, nowSeconds);
    osc_.observe(in.live.oscMessages, nowSeconds);
}

std::uint64_t PerformMonitor::dropped() const {
    return in_.rung.paced ? in_.controllerMissedDeadlines - missBaseline_ : overBudget_;
}

namespace {

// Under the "--" of even pictures, short enough for its box at the smallest window; `evenWhy` says it in full.
const char* evenUnder(app::PictureTimes times) {
    switch (times) {
    case app::PictureTimes::Covered: return "even: window covered";
    case app::PictureTimes::Silent: return "even: not reported";
    case app::PictureTimes::Unsupported: return "even: not measured";
    default: return "even: not timed yet";
    }
}
std::string lastText(const std::optional<double>& age) {
    return age ? fmt::format(", last {:.1f} s", *age) : std::string(", nothing yet");
}
} // namespace

MonitorView PerformMonitor::view(FrameSeries series, double graphSeconds) const {
    MonitorView v;
    const MonitorInputs& in = in_;
    v.series = series;
    v.graphSeconds = graphSeconds;
    v.frameBudgetMs = in.frameBudgetMs;
    v.graph = ring_.graph(series, graphSeconds, in.frameBudgetMs);

    // frame
    const double interval = in.frameIntervalMs;
    v.frame = interval > 0.0 ? MonitorNumber{fmt::format("{:.0f} fps", 1000.0 / interval), Tone::Normal, fmt::format("{:.1f} ms a frame", interval), {}, Tone::Off}
                             : MonitorNumber{"--", Tone::Off, "No frames yet", {}, Tone::Off};

    // GPU against its budget (the legacy rule: paced, the clock-scaled span is shown but never flagged)
    const double gpuBudget = in.rung.available && in.rung.budgetMs > 0.0 ? in.rung.budgetMs : in.frameBudgetMs;
    const double gpu = in.rung.available && in.rung.gpuMs >= 0.0 ? in.rung.gpuMs : in.gpuFrameMs;
    v.gpu = {gpu >= 0.0 ? fmt::format("{:.1f} ms", gpu) : std::string("--"),
             gpu < 0.0                              ? Tone::Off
             : !in.rung.paced && gpu > gpuBudget ? Tone::Warn
                                                    : Tone::Normal,
             fmt::format("GPU, of {:.1f} ms", gpuBudget), {}, Tone::Off};

    // What is spare: the tighter of two margins, the frame budget against the median frame (a display-capped frame never
    // reads over), and, when the GPU is timed and the loop is not paced, the GPU budget against the GPU's time. Either can
    // be negative and is shown as it is: "over by 0.7 ms" in the warning colour. Green is only for a real margin.
    if (in.medianFrameMs >= 0.0 || (gpu >= 0.0 && !in.rung.paced)) {
        double h = std::numeric_limits<double>::infinity();
        if (in.medianFrameMs >= 0.0) {
            h = in.frameBudgetMs - in.medianFrameMs;
        }
        if (gpu >= 0.0 && !in.rung.paced) {
            h = std::min(h, gpuBudget - gpu);
        }
        v.headroomMs = h;
        if (h < -0.05) {
            v.frame.more = fmt::format("over by {:.1f} ms", -h);
            v.frame.moreTone = Tone::Warn;
        } else {
            v.frame.more = fmt::format("{:.1f} ms spare", std::max(h, 0.0));
            v.frame.moreTone = h >= kGoodHeadroomMs ? Tone::Good : Tone::Normal;
        }
    }

    // rung
    if (in.rung.available) {
        v.rung = fmt::format("{}, {}", in.rung.level, in.rung.automatic ? "auto" : "pinned");
        v.rungChoice = in.rung.automatic ? 0 : 1; // refined below from the level name
        if (!in.rung.automatic) {
            for (std::size_t i = 1; i < kRungChoices; ++i) {
                if (in.rung.level == rungChoiceLabel(i)) {
                    v.rungChoice = i;
                }
            }
        }
        v.rungReadOnly = in.rung.fromCommandLine;
        const bool over = in.rung.paced ? in.rung.recentMisses > 0 : gpu > gpuBudget;
        if (in.rung.automatic && in.rung.atBottom && over) {
            v.rungNote = "At the lowest level, still over";
            v.rungTone = Tone::Warn;
        } else if (in.rung.unsustainable) {
            v.rungNote = "At the lowest level allowed, still over";
            v.rungTone = Tone::Warn;
        } else if (!in.rung.lastDrop.empty()) {
            v.rungNote = "Last drop: " + in.rung.lastDrop;
        }
    } else {
        v.rung = "No level yet";
        v.rungTone = Tone::Off;
    }

    // dropped frames
    v.dropped = dropped();
    v.drops = {std::to_string(v.dropped), v.dropped == 0 ? Tone::Good : Tone::Warn, "dropped this show", {}, Tone::Off};

    // even pictures
    if (const char* why = in.pictures.whyNot(); *why != '\0') {
        v.even = {"--", in.pictures.times() == app::PictureTimes::Covered ? Tone::Warn : Tone::Off, evenUnder(in.pictures.times()), {}, Tone::Off};
        v.evenWhy = why;
    } else {
        const app::PictureCounts& r = in.pictures.recent;
        v.even = {fmt::format("{:.0f}%", std::floor(r.evenPercent())), r.evenPercent() >= kEvenPercent ? Tone::Good : Tone::Warn,
                  fmt::format("even, longest {:.0f} ms", r.longestMs), {}, Tone::Off};
        const app::PictureCounts& t = in.pictures.total;
        const app::PictureCounts from = pictureBaseline_.value_or(app::PictureCounts{});
        v.unevenText = fmt::format("Held {}, short {}, missed {}", t.tooLong - from.tooLong,
                                   t.tooShort - from.tooShort, t.missed - from.missed);
    }

    // MIDI
    const MonitorLive& L = in.live;
    if (!L.midiOpen) {
        v.midi = {Tone::Off, "MIDI closed"};
    } else {
        std::string name = L.midiSource.empty() || L.midiSource == "*" ? "all inputs" : L.midiSource;
        if (L.midiSources == 0) {
            v.midi = {Tone::Warn, "MIDI: no device"};
        } else {
            v.midi = {L.midiReceiving ? Tone::Good : Tone::Normal, fmt::format("MIDI {}{}", name, lastText(midi_.age(now_)))};
        }
        if (L.liveInputOff) {
            v.midi.text += " (reacting to the song)";
        }
    }
    // OSC
    if (!L.oscOpen) {
        v.osc = {Tone::Off, "OSC closed"};
    } else {
        const auto age = osc_.age(now_);
        v.osc = {age && *age <= kActiveSeconds ? Tone::Good : Tone::Normal,
                 fmt::format("OSC :{}{}", L.oscPort, lastText(age))};
    }
    // Audio in
    if (!L.audioProblem.empty()) {
        v.audio = {Tone::Warn, L.audioProblem};
    } else if (!L.audioOpen) {
        v.audio = {Tone::Off, "Audio in closed"};
    } else {
        std::string text = fmt::format("Audio in {}", L.audioDevice.empty() ? std::string("(device)") : L.audioDevice);
        if (L.audioReceiving) {
            text += fmt::format(", {:.0f} dBFS", static_cast<double>(std::max(L.audioLevelDb, -120.0f)));
        } else {
            text += ", no signal";
        }
        if (L.audioDropped > 0) {
            text += fmt::format(", {} dropped", L.audioDropped);
        }
        v.audio = {L.audioReceiving ? (L.audioDropped > 0 ? Tone::Warn : Tone::Good) : Tone::Warn, std::move(text)};
    }
    // Latency
    const double lat = L.audioOpen && L.snapshotToFrameMs > 0.0 ? L.snapshotToFrameMs : L.midiToFrameMs;
    if (lat > 0.0) {
        v.latency = fmt::format("Latency {:.0f} ms", lat);
        if (L.audioOpen && L.snapshotToFrameMs > 0.0 && L.midiToFrameMs > 0.0) {
            v.latency += fmt::format(" audio, {:.0f} ms MIDI", L.midiToFrameMs);
        }
    } else {
        v.latency = "Latency --";
    }
    if (L.audioOpen && L.audioFrames > 0) {
        v.analysis = fmt::format("Analysis {:.0f} us a frame, {} frames", L.timbreMicros, L.audioFrames);
    }
    return v;
}

} // namespace avgen::ui::studio
