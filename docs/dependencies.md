# Dependencies

AV Gen's own license is in `LICENSE`; this file is about parts by others. Policy: ADR-008. Every entry is pinned in `cmake/Dependencies.cmake`. "Why" summarizes the
research conclusion; details and alternatives are in `docs/research/`.

| Library | Version (pinned) | Licence | Purpose | Why this one |
|---|---|---|---|---|
| Dawn | nightly `v20260907.201642` (commit c4e47b5e), prebuilt macOS arm64 Release archive, SHA256-pinned | BSD-3 | WebGPU implementation (Metal backend) | Chrome's Metal backend, standard `webgpu.h`, compute/indirect/readback, prebuilt CMake package; see ADR-001 |
| SDL3 | release-3.4.16 | zlib | window, Metal layer, input, file dialog | semver-stable, organisation-maintained, `SDL_Metal_CreateView`; ADR-002 |
| Dear ImGui | v1.92.9b-docking | MIT | immediate-mode UI | official SDL3 and WebGPU/Dawn backends; ADR-007 |
| ImPlot | v1.0 | MIT | waveform/spectrum/band plots | pairs with ImGui, handles large line plots |
| Inter | 4.1 (release `Inter-4.1.zip`, `extras/ttf` Regular and SemiBold) | OFL-1.1 | Studio's interface face, compiled in (`src/ui/kit/fonts`) | designed for screens at small sizes; replaces the 15 px bitmap font (ADR-2291) |
| JetBrains Mono | 2.304 (release zip, `fonts/ttf` Regular) | OFL-1.1 | values, times, hashes, the playhead | a monospace with distinct 0/O and 1/l at 12 pt (ADR-2291) |
| Lucide | 0.460.0 (`lucide-font` release, `lucide.ttf`) | ISC | interface icons, merged into both faces | one consistent line-icon set with an icon font build (ADR-2291) |
| miniaudio | 0.11.25 | MIT-0 / public domain | decoding (WAV/FLAC/MP3), output device, capture device (live input, 1.1), WAV encoding | one permissive header for I/O and decode on all platforms; ADR-003 |
| KissFFT | 131.2.0 (compiled directly, float) | BSD-3 | real FFT | scalar and portable, bit-identical goldens; ADR-004 |
| libebur128 | v1.2.6 (commit 67b33abe, compiled directly) | MIT | integrated, short-term and range loudness and true peak (`src/music/loudness`), background only | the reference implementation of ITU-R BS.1770 / EBU R128; one C file; music intelligence package G |
| fmt | 12.2.0 | MIT | formatting | used by spdlog and `Error` |
| spdlog | v1.17.0 (external fmt) | MIT | logging | mature, async-capable |
| GLM | 1.0.3 | MIT | math | GLSL-like, `GLM_FORCE_DEPTH_ZERO_TO_ONE` for WebGPU depth |
| nlohmann/json | v3.12.0 | MIT | project/parameter serialisation | ergonomic, `ordered_json`, migrations via JSON Pointer |
| Catch2 | v3.16.0 | BSL-1.0 | tests and benchmarks | best CTest integration; ADR-009 |
| CPM.cmake | v0.43.1 (vendored `cmake/CPM.cmake`) | MIT | dependency management | pinning + source cache without a second tool |
| fastgltf | v0.9.0 (C++20 build; downloads simdjson) | MIT | glTF 2.0 / GLB import | fastest maintained C++ loader, extensions we need (lights, emissive strength); ADR-005 |
| stb (stb_image, stb_image_write) | commit 2c980bb (2026) | MIT / public domain | PNG/JPEG/HDR decode, PNG/HDR encode | single-header, ubiquitous, HDR radiance support |
| tinyexr (classic `tinyexr.h` + bundled miniz) | release archive v3.2.0 (commit 6f470c9a), SHA256-pinned | BSD-3 (tinyexr); miniz is MIT / public domain | OpenEXR write (scene-linear half or float RGBA, ZIP) for EXR sequences and read for tests | the single-header EXR library every small renderer uses; half conversion built in; no OpenEXR/Imath build; research `offline-rendering.md` §7. The v3 release also ships a new C11 library (`include/exr.h`, vendored zstd + libdeflate) that we do not compile; the archive is used instead of the git tag so the ZFP submodule is never fetched |
| Embree (vendors `sse2neon.h` for the NEON path) | v4.4.0 | Apache-2.0 (Embree); sse2neon.h is MIT | ray/triangle intersection, BVH build and occlusion queries for the CPU path tracer (`src/pathtrace/`) | the reference CPU intersection kernel; ADR-351. AV Gen keeps scene representation, materials, sampling, the integrator, AOVs and output, so only intersection is delegated (spec section 74). Built with `EMBREE_TASKING_SYSTEM=INTERNAL` so oneTBB is not a dependency, and committed via `rtcJoinCommitScene` from AV Gen-owned threads so Embree starts no thread pool of its own. **`CMAKE_CXX_STANDARD` must be unset around its `CPMAddPackage`**: the project's global C++23 overrides Embree's own `-std=c++11` and Embree 4.4.0 does not compile as C++23 under Apple clang 21 |
| recastnavigation (Recast + Detour only) | v1.6.0 (archive SHA-256 d48ca012...0074) | Zlib | navmesh generation (voxelise, regions, contours, polygons, detail mesh) and polygon queries (A*, funnel, nearest polygon, raycast) for authored, multi-level geometry (`src/nav/`) | ADR-2221 (115; owner-approved 2026-11-26). Fetched by CPM from the release archive, pinned by version and hash, never vendored; only the `Recast` and `Detour` targets are linked (DetourCrowd is not used: ORCA is AV Gen's, ADR-2223). C++98, compiled SYSTEM, with CMAKE_POLICY_VERSION_MINIMUM 3.5 because its cmake_minimum_required(3.1) predates CMake 4. Terrain worlds keep `NavGrid` (ADR-2220) |
| astc-encoder (core codec library only) | 5.7.1 (archive SHA-256 37ff3928...c767) | Apache-2.0 (verified from the fetched `LICENSE.txt`) | encodes 8-bit texture maps to ASTC 4x4 (sRGB and linear) for compressed GPU textures, and decodes them for tests (`src/assets/texture_compression.cpp`) | ADR-3124 (roadmap E2; owner-approved 2026-12-20). ARM's reference ASTC encoder, NEON on Apple silicon. Fetched by CPM from the release archive, pinned by version and hash, never vendored; its 22 codec sources are compiled by our own static target (`astcenc`), not its CMakeLists, which would build a universal x86_64+arm64 binary and the command-line tool with its bundled image libraries. One ISA, no run-time dispatch: NEON on arm64, scalar elsewhere. Redistributing the binary requires shipping its licence text (THIRD-PARTY.md does) |
| meshoptimizer | v1.2 (library target only; demo and gltfpack not built) | MIT | mesh simplification for asset levels of detail (`src/assets/mesh_lod.cpp`) | the standard small mesh-optimisation library, no dependencies of its own; ADR-078 |
| Open Image Denoise (optional; AUTO: used when already on the machine, ADR-2490) | v2.3.3 prebuilt arm64 macOS archive, SHA256-pinned; fetched only with `-DAVGEN_PATHTRACE_DENOISE=ON` and no local copy | Apache-2.0 (verified from the fetched `LICENSE.txt`); the bundled oneTBB is also Apache-2.0 | path-tracer denoising (`src/pathtrace/`) | building it from source needs a compiler this project does not have, so the prebuilt archive is used; without it the tracer reports denoising as unavailable; ADR-353 (amends ADR-351). Redistributing the dylibs requires shipping their licence text |
| AVFoundation, CoreMedia, CoreVideo | macOS 26 SDK system frameworks (Apple platforms only; not fetched, not pinned) | Apple SDK licence: system frameworks, nothing redistributed, no attribution obligation beyond the SDK terms | native video export (milestone 1.0): ProRes 4444/422, H.264, HEVC into .mov/.mp4 with audio muxing; `probeVideo` | licence-clean, hardware-accelerated on Apple silicon, no third-party code; research `offline-rendering.md` §8.2 |
| CoreMIDI, CoreFoundation | macOS 26 SDK system frameworks (Apple platforms only; not fetched, not pinned) | Apple SDK licence: system frameworks, nothing redistributed | MIDI input (milestone 1.1): source enumeration, MIDI 1.0 protocol input port (`MIDIEventList`/UMP), hot-plug notifications, virtual source for tests; other platforms get a stub with no devices | the OS MIDI service; no third-party dependency needed, the parser is our own |
| Security, CoreFoundation | macOS 26 SDK system frameworks (Apple platforms only; not fetched, not pinned) | Apple SDK licence: system frameworks, nothing redistributed | AI provider credentials (ADR-094): `ai/credentials.cpp` stores a `kSecClassGenericPassword` item per provider in the file-based keychain under the service `com.avgen.ai`, add-then-update-on-duplicate, with the data-protection keychain explicitly opted out of. CoreFoundation is linked explicitly because Security does not re-export its symbols | the OS's own secret store, which the user can already review and rotate in Keychain Access; the spec forbids hand-rolled encryption, and no third-party crypto dependency is needed. See the measured limits in `docs/research/ai-control-plane.md` |
| Foundation (NSURLSession) | macOS 26 SDK system framework (Apple platforms only; not fetched, not pinned) | Apple SDK licence: system framework, nothing redistributed | HTTPS transport for AI providers (ADR-094): `ai/http_darwin.mm`; the portable half (`ai/http_portable.cpp`) reports the transport unavailable and the feature switches itself off | a general HTTP library would be a new pinned dependency with its own TLS and certificate story, bought to make a handful of JSON POSTs; NSURLSession brings TLS, proxies, HTTP/2 and the user's own certificate trust, maintained by the OS. Same `.mm`-plus-portable-file pattern as MIDI, fonts, video and Syphon |
| POSIX sockets (OSC) | system C library (`<sys/socket.h>`, `<netinet/in.h>`, `<arpa/inet.h>`, `<netdb.h>`, `<poll.h>`; not fetched, not pinned) | part of the OS; no attribution obligation | OSC 1.0 over UDP (milestone 1.1): `control/osc` receiver thread and sender, IPv4 only for now | the protocol is small enough to implement directly (encoder, decoder, pattern matcher, ~700 lines with tests); no third-party OSC library to licence, pin or audit; research `audiovisual-systems.md` §18 |
| Syphon-Framework | commit 71351d4 (2025-10-06, master; the last tag "5" is from 2019 and predates the Metal server), compiled from source into a static `syphon` library (Metal server/client, messaging, directory; OpenGL server/client left out), one patch in `cmake/patches/` so the Metal renderer compiles its shader from source when no framework bundle exists | BSD-2-Clause | Syphon output (milestone 1.2): `share/syphon_share.mm` publishes an IOSurface written by Dawn (`SharedTextureMemoryIOSurface`) through `SyphonMetalServer`; in-process `SyphonMetalClient` in the tests | the macOS standard for GPU frame sharing (Resolume, VDMX, MadMapper, TouchDesigner, OBS plugins); maintained by its original authors (last commit 2025-10, pixel-format pull request merged); tiny, Metal-native, no daemon |
| NDI (libndi, optional, runtime-loaded) | whatever the user has installed: `AVGEN_NDI_LIB`, `NDI_RUNTIME_DIR_V6`/`_V5`, `/usr/local/lib/libndi.dylib`, `/Library/NDI SDK for Apple/lib/macOS/libndi.dylib`, `/Library/Application Support/NDI/lib/libndi.dylib`, then the dyld search path; not pinned, not fetched | proprietary (NDI SDK licence, Vizrt); the licence permits applications to load and use the redistributable runtime, requires the "NDI" mark be used per its brand guidelines, and forbids redistributing the SDK itself | NDI output (milestone 1.2): `share/ndi_runtime.*` resolves `NDIlib_initialize/destroy/version`, `NDIlib_send_create/destroy`, `NDIlib_send_send_video_(async_)v2`, `NDIlib_send_get_no_connections` with `dlopen`/`dlsym`; the three structures used (`NDIlib_send_create_t`, `NDIlib_video_frame_v2_t`, `NDIlib_frame_format_type_e`) are declared in our own header from the public SDK 6 headers' layout (unchanged since v4) with size checks | never linked, never shipped: without the runtime the feature reports "not available" and everything else works; the network transport is the de-facto IP video standard in broadcast/VJ setups |
| ffmpeg (optional, external process) | whatever the user has installed (`VideoSettings::ffmpegPath`, `AVGEN_FFMPEG`, `PATH`, `/opt/homebrew/bin`, `/usr/local/bin`); not pinned | LGPL-2.1-or-later by default; **GPL-2.0-or-later** when built with `--enable-gpl` (libx264, libx265); `--enable-nonfree` builds are undistributable | any encoder the user's build has (VP9, AV1, `prores_ks`, HAP, ...) and any container | never linked, never shipped, never downloaded: avgen spawns the user's binary as a separate process and pipes raw RGBA frames to its stdin, so no libav* code enters the application and the licence of the user's build stays theirs; research `offline-rendering.md` §8.1 |
| Beat This! (optional model, never committed; `tools/models/fetch_beat_this.py`) | code `CPJKU/beat_this` v1.1.0 (commit b95c8ab0), checkpoints `final0` (sha256 8c328b45...b8331) and `small0` (6074be2c...7d47b), converted to Core ML (default: the large `final0` model at float16, which runs on the CPU and Neural Engine; its weights' checksum is pinned in `beat_this_model.hpp`, and the app and the package refuse any other, so the script's other sizes and precisions are for measurements only); runs in-process through the system CoreML framework | MIT, code and published weights (repository `LICENSE`; its README adds that some training files carry their own licences) | beats and bar lines for `src/music/providers/beat_this*` | best open beat and downbeat model measured (ADR-3200); bundled only when the fetched folder is present, with its licence in `THIRD-PARTY.md`; the published app always has it (CI fetches and converts it at build time); see "Beat This! training data" below |

| MusicUnderstanding (Apple system framework, macOS 27 and later; optional) | the Mac's own; reached through our helper `avgen_apple_music`, built when the SDK has it | Apple SDK agreement; nothing of Apple's is copied or shipped | where sections start, and the key (`src/music/providers/apple_music`) | best measured on both (ADR-3204); on-device; its output may not be used to train another model |
| Sparkle (prebuilt framework; only in the ready-built app, `cmake/Sparkle.cmake`) | 2.11.0, `Sparkle-2.11.0.tar.xz`, sha256 34940e60...4bb89e, two weeks old when it was taken | MIT; inside it bspatch (BSD-2), sais-lite (MIT), ed25519 (zlib), SUSignatureVerifier (BSD-2), all in its one `LICENSE` | puts a downloaded update in place of the app when it quits, and checks the update's Ed25519 signature | the usual way to update a Mac app outside the App Store, maintained since 2006; its own windows are not used. Its headers and the XPC services for sandboxed apps are left out (ADR-3417) |
| Core ML (Apple system framework) | the Mac's own | Apple SDK agreement; nothing shipped | runs the converted Beat This! model | no runtime to add, and never uses the GPU here |

Maintenance status and release dates were verified against the projects' GitHub APIs on
2026-09-08 (`docs/research/tooling.md`, `docs/research/rendering.md`).

Texture sharing (milestone 1.2) links Syphon (BSD-2) and loads NDI at runtime only; the NDI SDK
headers are not vendored and no NDI file ships with the application.

Video output (ADR-020) deliberately links no encoder library. Should libav* ever be linked, the
research's LGPL checklist applies: an LGPL-only build (no `--enable-gpl`/`--enable-nonfree`),
dynamic linking, matching sources shipped or offered, attribution in the about box. H.264/HEVC
patent pools are a separate, licence-independent question for a commercial product.

Planned, not yet added: libktx, ozz-animation (0.3+);
efsw (0.4 hot reload); pffft (analysis extras); Tracy (profiling).

Python tooling is not a build dependency. The test suites' generated inputs need `python3` with
numpy, pinned in `tools/ci/requirements.txt`; some tools under `tools/` also use Pillow or run
inside Blender (`bpy`). None of it is linked or shipped.

## Third-party data

Datasets are not libraries: they carry no build pin, they are not linked, and their terms bind
what may be **published** rather than what may be compiled. They are recorded here anyway,
because "every third-party thing, its licence and the reason" is the question this file answers.

| Dataset | Licence | Used for | Obligation when publishing |
|---|---|---|---|
| The 100STYLE Dataset (Ian Mason, Sebastian Starke, Taku Komura) | **CC BY 4.0** -- verified 2026-09-21 against the authors' page (`ianxmason.com/100style/`) and the Zenodo record's own rights field (DOI 8127870, `"id": "cc-by-4.0"`). **Recorded as CC0 earlier the same day; that was wrong** | Phase C 20, the motion-matching scale experiment: a corpus large and diverse enough to carry root motion, starts, stops and directional changes, which the in-place Glowmere corpus (ADR-540) structurally lacks | **Attribution is a licence condition, not a courtesy.** Credit, a licence notice and link, and an indication that changes were made -- motion is subsetted and retargeted. See `CREDITS.md` |

**The credit line to use, verbatim:**

> The 100STYLE Dataset - Ian Mason

**This was recorded as CC0 on 2026-09-21 and corrected the same day.** The credit line was right;
the licence line was not. The correction is kept visible rather than erased because the two
licences put opposite defaults on a hurried reader: under CC0 a missing credit is a discourtesy,
**under CC BY it is a licence breach, and CC BY terminates automatically on breach.** Anyone who
finds the old claim in a branch or a stale checkout should be able to see it was superseded.

Attribution under CC BY 4.0 is four things, not one: the credit, a licence notice and a link to
`https://creativecommons.org/licenses/by/4.0/`, an indication that changes were made -- which
applies here, since motion is subsetted and retargeted onto non-human rigs -- and no additional
restrictions imposed on recipients. `CREDITS.md` carries the form to paste. **Any render, video,
still or written work shared publicly from output that used 100STYLE motion carries it.**

Note the gap, rather than assuming it is covered: this file is the record, and **nothing in the
application surfaces the credit at export time**. Someone exporting a video will not read
`docs/dependencies.md`. Until an about-box or export-manifest credit exists, the obligation is
carried by whoever publishes the work, which is a process control and not a technical one.

The corpus itself is not in version control (`assets` is gitignored), so a measurement taken on it
is only reproducible if its provenance is recorded alongside the result: where the subset came
from and how it was subsetted.

## Music analysis: licence audit

Checked 2026-12-25 from the licence files and package metadata on disk. **Ships** means it is in the app package.

| Part | Licence | Ships | What the licence asks, and where it is met |
|---|---|---|---|
| libebur128 1.2.6 | MIT | yes, linked | its notice travels: `THIRD-PARTY.md`, from its own `COPYING` |
| Beat This! model, converted | MIT, weights included (quoted below) | in the published app, and in any package made after fetching it | its notice travels: beside the model and in `THIRD-PARTY.md`; a package without the licence file leaves the model out |
| Our C++ front end and peak picking for it | ours, following the project's Python step by step | yes | the project's MIT notice, in every package: `cmake/third-party-notices.md` |
| Apple MusicUnderstanding, Core ML | Apple SDK agreement | no, part of macOS | our helper holds our code only. Selling through the App Store needs Apple's developer agreement, not read here |
| KissFFT, fmt, nlohmann/json, spdlog | as in the table above | yes | already in `THIRD-PARTY.md` |
| Conversion tools (`tools/models/requirements-beat-this.lock`, 23 packages with checksums): torch, torchaudio, coremltools, einops, rotary-embedding-torch, numpy, soxr and what they install | BSD, MIT, Apache-2.0, and the ones below | no (checked below) | nothing: used once, on the machine that converts |
| Lab tools: numpy, scipy, soundfile, mido, openpyxl, mir_eval, pytest, matplotlib; for the trials also librosa, onnxruntime, transformers, basic-pitch | BSD, MIT, ISC, Apache-2.0, and the ones below | no | nothing: a venv outside the repository |
| Lab music and annotations (`tools/music_lab/real/sources.json`) | CC0, CC BY, CC BY-SA, CC BY-NC-SA, by item | no | never committed or published. The repository holds links, checksums and scores |

Not permissive, and only on a developer's machine: soxr 1.2.0 (LGPL-2.1-or-later), certifi (MPL-2.0), tqdm (MPL-2.0 and
MIT), and libsndfile inside the soundfile wheel (LGPL-2.1-or-later). Nothing links them into AV Gen. The app does its own
resampling and does not contain soxr.

**Nothing of the conversion tools reaches the app** (checked 2026-12-29). The model folder holds seven files: the weights, the
network's description, three small Core ML files, our manifest and the licence. `tools/package_app.sh` refuses any other
file there. The only traces of the tools are their version numbers, written into the description. soxr is not used by the
conversion at all; the project's own Python needs it to be installed. `avgen` links none of them (only system libraries,
which the package script checks) and holds no soxr code.

**MIT covers the weights as well as the code.** The project's README, under "License", at the pinned commit and on its main
branch on 2026-12-29: "The code and the published model weights are released under the MIT license. Note that some of the
training files are fully copyrighted or under limited Creative Commons licenses, and it is up to the user to assess whether
this may impact their use case." The second sentence is the subject of the section on training data below. The same
statement is in the app's `THIRD-PARTY.md`.

Tried and not used: Basic Pitch (Apache-2.0) and CLAP music (Apache-2.0). Rejected on licence before any use: Essentia
(AGPL-3.0) and aubio (GPL-3.0).

**Open for the owner before anything is made public:**
- Any film made with the non-commercial test songs (JazzSAMBA, mshoxxDB). These may only be watched locally.

## Beat This! training data (owner-accepted, this model only)

The Beat This! code and weights are MIT. The model was trained on 16 annotated sets (the project's annotation list:
asap, ballroom, beatles, candombe, filosax, groove_midi, gtzan, guitarset, hainsworth, harmonix, hjdb, jaah, rwc, simac,
smc, tapcorrect; `final*` and `small*` were trained on all of them except GTZAN, which is held out). Some of that audio is
not freely licensed, which the project's README states ("some of the training files are fully copyrighted or under
limited Creative Commons licenses, and it is up to the user to assess whether this may impact their use case"). Checked
2026-12-23 against the projects' own pages:

| Set | Terms | Source page |
|---|---|---|
| ASAP | CC BY-NC-SA 4.0 ("made available under a Creative Commons Attribution Non-Commercial Share-Alike 4.0 license") | github.com/fosfrancesco/asap-dataset |
| RWC | "may not be used for any purpose other than research"; not to be redistributed | staff.aist.go.jp/m.goto/RWC-MDB |
| Beatles | commercially released recordings; the annotations are what is shared | beat_this_annotations lists it |
| Candombe | CC BY 4.0 (Zenodo 6533068, as recorded in the music lab manifest) | zenodo.org/records/6533068 |
| the other eleven | not individually checked here; the annotations repository states no terms for them | github.com/CPJKU/beat_this_annotations |

The owner knows this and accepts it for Beat This! only, including the converted model inside the public app download
(2026-12-29). It is not a precedent: any other model trained on
non-commercial or research-only data stays a lab tool (docs/music-intelligence/02-technology.md). Whether weights
trained on such data are themselves restricted is a legal question this file does not settle; it is recorded so the
decision is made with the facts. Apple's MusicUnderstanding (system framework, macOS 27+, optional helper process) is
used under the Apple SDK terms, which forbid using its output to train another model; nothing here does.
