// The music lab's runner for the C++ Beat This! provider: one song in, one lab estimate (tools/music_lab/FORMAT.md) out.
// Not part of the app. Built on request: `ninja avgen_beat_this_cli`.
//
//   avgen_beat_this_cli --model <models/beat_this> --audio mix.flac --id <song id> --method <name> > est.json
//
// The mix is decoded, averaged to mono and handed to the same call the app's job makes.

#include "audio/audio_file.hpp"
#include "music/providers/beat_this.hpp"
#include "music/providers/beat_this_model.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <iostream>
#include <string>

using namespace avgen;
using namespace avgen::music::providers;
using namespace avgen::music::providers::beat_this;

int main(int argc, char** argv) {
    std::string model;
    std::string audio;
    std::string id = "song";
    std::string method = "beat_this_cpp";
    bool cpuOnly = false;
    for (int i = 1; i < argc; ++i) { // flags first, then the value pairs below
        if (std::string(argv[i]) == "--cpu") {
            cpuOnly = true;
            for (int j = i; j + 1 < argc; ++j) {
                argv[j] = argv[j + 1];
            }
            --argc;
            --i;
        }
    }
    for (int i = 1; i + 1 < argc; i += 2) {
        const std::string k = argv[i];
        (k == "--model" ? model : k == "--audio" ? audio : k == "--id" ? id : method) = argv[i + 1];
    }
    if (model.empty() || audio.empty()) {
        std::fprintf(stderr, "usage: avgen_beat_this_cli --model DIR --audio FILE [--id ID] [--method NAME] [--cpu]\n");
        return 2;
    }
    const auto t0 = std::chrono::steady_clock::now();
    auto folder = readModelFolder(model);
    if (!folder) {
        std::fprintf(stderr, "%s\n", folder.error().reason.c_str());
        return 1;
    }
    auto net = loadCoreMlModel(*folder, cpuOnly ? ComputeChoice::CpuOnly : ComputeChoice::Default);
    if (!net) {
        std::fprintf(stderr, "%s\n", net.error().reason.c_str());
        return 1;
    }
    const double loadSeconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    auto file = audio::AudioFile::load(audio);
    if (!file) {
        std::fprintf(stderr, "%s\n", file.error().message.c_str());
        return 1;
    }
    auto r = analyseBeatThis(**net, file->mono(), file->sampleRate());
    if (!r) {
        std::fprintf(stderr, "%s\n", r.error().reason.c_str());
        return 1;
    }
    nlohmann::json tempo = nlohmann::json::array();
    if (r->beats.size() >= 3) {
        std::vector<double> ibi;
        for (std::size_t i = 1; i < r->beats.size(); ++i) {
            ibi.push_back(r->beats[i] - r->beats[i - 1]);
        }
        std::sort(ibi.begin(), ibi.end());
        const double bpm = 60.0 / ibi[(r->beats.size() - 2) / 2];
        tempo.push_back({{"start", r->beats.front()}, {"end", r->beats.back()}, {"bpm", bpm}, {"bpmEnd", bpm}});
    }
    nlohmann::json meter = nlohmann::json::array();
    if (r->beatsPerBar.value) {
        meter.push_back({{"start", 0}, {"beatsPerBar", *r->beatsPerBar.value}, {"beatUnit", 4}});
    }
    nlohmann::json out = {
        {"format", "avgen-music-lab-estimate"}, {"version", 1}, {"id", id}, {"method", method},
        {"methodVersion", r->model.version + " (C++ provider)"}, {"input", "mix"},
        {"beats", r->beats}, {"downbeats", r->downbeats}, {"tempo", tempo}, {"meter", meter},
        {"confidence", r->confidence},
        {"cost", {{"seconds", r->seconds}, {"modelLoadSeconds", loadSeconds}, {"cached", false}}},
        {"notes", {r->beatsPerBar.note, "tempo is the median beat spacing", "model checksum " + r->model.checksum}}};
    std::cout << out.dump() << "\n";
    return 0;
}
