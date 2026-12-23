#pragma once

// ADR-3204: the real providers `audio.analyze_song` asks: Beat This! on Core ML and Apple's analysis through its helper.
//
// Built here, in one small file, because only the app can locate the model and the helper beside the executable and run
// a child process. Building them starts nothing and loads nothing: every call into a provider happens inside the song
// job, in the background, and the model is loaded for that call and freed when it ends.

#include "music/song_job.hpp"

namespace avgen::app {

// AVGEN_MUSIC_PROVIDERS=off turns both off (a reason is given). AVGEN_BEAT_THIS_COMPUTE=cpu keeps Beat This! on the CPU
// alone (the default is the CPU and the Neural Engine, never the GPU).
[[nodiscard]] music::SongProviders makeSongProviders();

} // namespace avgen::app
