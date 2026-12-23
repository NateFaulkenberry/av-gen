# Music intelligence, part 2: libraries, models and test music

Checked on the web in December 2026. "Claims" means the makers say so. "Independent" means somebody else measured it. Nothing here has been run on our machine yet.

**Two licence rules, from the owner:**

- **Anything built into AV Gen** (libraries, model weights, code) must allow commercial use.
- **Test music that stays on this machine** is chosen by how well it tests us, whatever its licence. It is never committed, uploaded or shipped, and nothing in the product is trained or tuned on non-commercial material.

This is a reading of published terms, not legal advice.

## The conclusion

1. **Build the core ourselves.** Our analysis already covers the basics, and the best-known alternatives (Essentia, aubio) have licences that do not fit.
2. **The biggest find is free and needs no download.** macOS 27 includes Apple's MusicUnderstanding framework. It returns beats, bars, key, sections, loudness, and activity for vocals, drums, bass and other. Its accuracy is unknown, so it gets tested first.
3. **Beat This! is the best open beat and downbeat candidate**: small, MIT-licensed code and weights.
4. **Do not rely on an audio-language model yet.** Independent studies find they often miss chords, metre and rhythm while sounding sure.
5. **Good test music with stems is available without asking the owner for any**, including a full dance album released as CC0 and 76 jazz recordings with sections and chords marked.

## Recommendations

| Candidate | What it adds | Commercial use | Recommendation | Reason |
|---|---|---|---|---|
| AV Gen's own analysis | Timelines, stems, sections, events, key | Yes | **Adopt** | Exists, cached, matches playback |
| [libebur128](https://github.com/jiixyj/libebur128) | Standard loudness (LUFS) | Yes (MIT) | **Adopt** | Small C library, already on our planned list |
| [mir_eval](https://github.com/mir-evaluation/mir_eval) | Standard scoring | Yes (MIT) | **Adopt**, evaluation only | Makes our scores comparable with published ones |
| [librosa](https://github.com/librosa/librosa) | Reference analysis | Yes (ISC) | **Adopt**, evaluation only | Independent second opinion |
| [Apple MusicUnderstanding](https://developer.apple.com/documentation/musicunderstanding) | Beats, key, sections, instrument activity | Unclear until Apple's SDK agreement is checked; normal for system frameworks | **Test first** | No download, on-device, optional |
| Apple SoundAnalysis | Sound-family tags | Same as above | **Test** | Already in macOS. Which music labels it has is unverified |
| [Beat This!](https://github.com/CPJKU/beat_this) | Beats and downbeats | Yes for code and weights (MIT). Its README warns that some training audio is copyrighted | **Test** | Best open candidate; a [C++ port](https://github.com/mosynthkey/beat_this_cpp) exists |
| [Basic Pitch](https://github.com/spotify/basic-pitch) | Notes from audio | Yes (Apache-2.0). Training-data terms unclear | **Test** on melodic stems | ONNX file is 0.23 MB |
| [CLAP music](https://huggingface.co/laion/larger_clap_music) | Similarity between passages, coarse tags | Yes for weights (Apache-2.0). Training data unclear | **Test** | May find repeats and changes our chroma misses |
| [CED](https://huggingface.co/mispeech/ced-base) | General sound tags | Yes for weights (Apache-2.0). Training data unclear | **Test only if** SoundAnalysis falls short | 0.43 GB |
| [MOSS-Music 8B](https://github.com/OpenMOSS/MOSS-Music) | Describes music in words | Weights yes (Apache-2.0). **Code and training data unclear** | **Test last** | See below |
| [Qwen2-Audio 7B](https://huggingface.co/Qwen/Qwen2-Audio-7B-Instruct) | Same | Weights yes (Apache-2.0). Training data unclear | **Reference**; fallback if MOSS stays unclear | Older; music quality not compared here |
| [BTC chords](https://github.com/jayg996/BTC-ISMIR19) | Chord labels | Code MIT. Weights and training data unclear | **Reference** | From 2019. Chords remain hard for everyone |
| [SongFormer](https://github.com/ASLP-lab/SongFormer) | Section labels | **Unclear, likely no**: CC BY 4.0, but built on MuQ weights (CC BY-NC) | **Reference only** | Shows what the state of the art reaches |
| [All-In-One](https://github.com/mir-aidj/all-in-one) | Beats and sections | Code MIT; weights and dependencies unclear | **Reference only** | No updates since 2024 |
| MuQ, MERT embeddings | Music embeddings | No (CC BY-NC weights) | **Reject** | CLAP is the commercial-friendly option |
| [Music Flamingo](https://huggingface.co/nvidia/music-flamingo-hf) | Describes music | No (NVIDIA non-commercial) | **Reject** | Also needs NVIDIA hardware |
| [Essentia](https://essentia.upf.edu/licensing_information.html) | Broad analysis toolkit | No for a closed product: AGPL code, non-commercial models | **Reject** | See below |
| aubio, FFTW, libkeyfinder, QM Vamp plugins, MARSYAS | Various | No for a closed product (GPL) | **Reject** | They add little we lack |
| musicnn | Tags | Code ISC; training-data terms unclear | **Reject** | Old TensorFlow, superseded |

### Where the restricted option may be better

| Need | Restricted option | Commercial-friendly choice | What we lose |
|---|---|---|---|
| Broad toolkit | Essentia. A proprietary licence is available on request; no public price | Our code, with librosa for checking | Ready-made extractors and models. Quality difference unmeasured |
| Section labels | SongFormer. Claims 0.70 boundary F-score at 0.5 s and 0.81 label accuracy | Our sections, or Apple's | Probably label quality; Apple returns no labels |
| Embeddings | MuQ | CLAP | Unknown |
| Describing music | Music Flamingo | The agent reasoning over measurements, or MOSS-Music | Unknown. MOSS claims to score higher |

## Serious candidates in detail

"Not stated" means I looked and did not find it.

| | Apple MusicUnderstanding | Beat This! | Basic Pitch | CLAP music | MOSS-Music 8B |
|---|---|---|---|---|---|
| Does | Beats, bars, BPM, key ranges, loudness, pace, sections, phrases, activity of 4 instrument groups | Beat and downbeat times | Notes with timing | Embeddings for audio and text | Text answers about audio |
| Does not | Chords, section labels, confidence values | Sections, time signature as such | Drums, instrument names | Timing inside a window | Give dependable numbers |
| Input | Audio file or buffers | Audio file | Audio file | 48 kHz audio | Audio file |
| Longest input | Not stated | Not stated | Not stated | About 10 s windows | Not stated |
| Isolated stems | Not stated | Not stated | Suits one instrument at a time | Not stated | Not stated |
| Time-indexed | Yes | Yes | Yes | One result per window | Only as text |
| Speed | Not stated | To be measured | To be measured | To be measured | About 34 s a song on an M4, claimed in the [MLX pull request](https://github.com/OpenMOSS/MOSS-Music/pull/3) |
| Memory | Not stated | To be measured | To be measured | To be measured | About 10 GB in the same claim |
| Processor | Not stated | CPU or GPU | CPU | CPU or GPU | GPU in practice |
| Apple Silicon | Yes, macOS 27 or later | Expected, to be confirmed | Yes (Core ML file supplied) | Expected, to be confirmed | Only practical with the unmerged MLX code |
| Windows | No | Expected | Expected | Expected | Not verified |
| Quantised versions | Not applicable | Not needed | Not needed | Not needed | 4, 5, 6 and 8 bit by third parties |
| Size | 0 | 78 MB, or 8 MB small | 0.23 MB | 0.78 GB | 18.1 GB; about 10 GB at 8 bit |
| Installation | Small Swift helper | Python, or the C++ port | ONNX or Core ML | Python; weights are in pickle format | Heavy |
| Activity | New in macOS 27 | Active | Updated late 2025 | Last update 2025 | Released May 2026, active |

### Apple MusicUnderstanding

I read the framework's public interface in the installed SDK as well as [the documentation](https://developer.apple.com/documentation/musicunderstanding) and [the WWDC session](https://developer.apple.com/videos/play/wwdc2026/253).

- I found no published accuracy figures and no independent review.
- It gives no confidence values, so we would report how far it agrees with our own analysis instead.
- Sections come as time ranges without labels such as "chorus".
- It is Swift-only and needs macOS 27, while AV Gen supports macOS 26 and our automated builds use an older Xcode. It would have to be a separate, optional helper.

### Beat This!

On the standard GTZAN test its [paper](https://arxiv.org/html/2407.21658v1) reports F-scores of 89.1 for beats and 78.3 for downbeats. Another paper reports 75.5 for downbeats; I don't know why they differ. Odd metre must be tested here.

### MOSS-Music and audio-language models

The case for caution:

- **Independent tests are poor on fundamentals.** One [study](https://arxiv.org/html/2510.22455v1) found a leading model identified chords correctly 36% of the time from audio and 99.6% from the written notes; guessing gives 25%. [Another](https://arxiv.org/html/2510.19055v1) found several models near chance on chords and metre, though good at naming instruments.
- **Some answers do not come from listening.** Text-only models reached up to 56% on a [music benchmark](https://arxiv.org/html/2504.00369v2) without hearing anything. A [2026 study](https://aclanthology.org/2026.emnlp-main.950/) finds newer models do use the audio more.
- **MOSS-Music's own scores are self-reported.** A developer who converted it reports unstable tempo and key, and uses another tool for those.
- **Licence questions are open.** The weights are Apache-2.0, but the licence file for the code is [missing](https://github.com/OpenMOSS/MOSS-Music/issues/8), and [a question](https://github.com/OpenMOSS/MOSS-Music/issues/10) about training on outputs of a non-commercial model was unanswered when I looked. The fast Apple Silicon code is in an unmerged pull request with the same gap.

Any trial must include controls: silence, noise, and the wrong song. If the answers barely change, the model is not listening.

### Limits that apply to every tool

- The best published section detectors place only about 70% of boundaries within half a second, on mostly pop music.
- On a dance-music key test, a trained network got 71% exactly right ([paper](https://arxiv.org/pdf/1706.02921)). Key is a hint, not a fact.
- Chord recognition with a large vocabulary scores roughly 0.75 to 0.8 ([paper](https://arxiv.org/pdf/2512.22621)).

## Test music

All of it stays outside the repo. The "tune on it?" column matters more than commercial use here: sets marked "score only" may judge our results but never set a threshold in the product.

### Chosen

| Source | Licence | Commercial use | Tune on it? | Size | Music and stems | Annotations supplied | What it tests |
|---|---|---|---|---|---|---|---|
| ["Everything is Free" by Software-Entwicklungskit](https://github.com/ichbinsoftware/everythingisfree) | **CC0** | Yes | Yes | 0.28 to 0.61 GB a song, compressed; 7 songs | Electronic and garage with vocals, 90 to 140 BPM. 9 to 38 named stems each: kick, hats, build, riser, synth, vocals | Tempo and key per song | Builds, entrances, dense arrangements, stem comparison |
| [JazzSAMBA](https://zenodo.org/records/24626406) | CC BY-NC-SA 4.0 | No | Score only | 10.8 GB for the part with the 5/4 song | 76 jazz standards: drums, bass, piano, trumpet, sax. One in 5/4, six in 3/4 | **Bars, chords, sections, soloists** | Odd metre, sections, chords, who leads |
| [mshoxxDB](https://zenodo.org/records/19599752) | CC BY-NC-SA 4.0 | No | Score only | 0.63 GB | 18 electronic pieces, mono, stems named by role | MIDI per melodic stem, tempo range, time signature | Notes, tempo and entrances in electronic music |
| [The Spheres](https://zenodo.org/records/17347681) | CC BY-SA 4.0 | Yes, share-alike | Yes | 2.8 GB for the stereo part | Orchestra: Mozart and Tchaikovsky, one file per instrument line, natural bleed | Metadata only | Orchestral, no drum kit, wide dynamics |
| [ccMixter "Ghostly Ambience"](https://ccmixter.org/files/doxent/56604) | CC BY 3.0 | Yes | Yes | 0.06 GB | Dark ambient; described as stems, layer contents to be checked | None | No drums, no beat |
| [Mike Vasas, "Living Room Floor"](https://archive.org/details/living-room-floor-mike-vasas-full-song-multitrack) | CC BY 3.0 | Yes | Yes | 0.63 GB | Band: guitars, keys, bass, drums, 124 BPM, about 10 stems | Tempo | Band music |
| [Candombe drumming](https://zenodo.org/records/6533068) | CC BY 4.0 | Yes | Yes | 0.66 GB | 35 performances of interlocking Uruguayan drums, stereo only | Expert beats and downbeats | Polyrhythm |
| [Tiny AAM](https://zenodo.org/records/6771120) | CC BY 4.0 | Yes | Yes | 0.17 GB | 20 computer-composed songs, MP3; stem contents to be checked | The full set lists beats, keys, chords and segments | Bulk scores |
| [GiantSteps+](https://zenodo.org/records/4153506) | CC BY-SA 4.0 as marked; the audio is store previews | Unclear | Score only | 0.86 GB | 600 dance excerpts of 2 minutes, no stems | Key, with comments and confidence | Key in dance music |

### Good spares

| Source | Licence | Commercial use | Size | Note |
|---|---|---|---|---|
| [AlbumDB](https://zenodo.org/records/19683001) | CC BY 4.0 | Yes | 15.3 GB | Ten indie rock songs, 13 to 35 stems each |
| [ChoraleBricks](https://zenodo.org/records/20849469) | CC BY 4.0 | Yes | 1.3 GB | Wind chorales, one file per part, note annotations |
| [QuartSet](https://zenodo.org/records/15708701) | CC BY 4.0 | Yes | 0.8 GB | String quartets with scores |
| [KRAISLER](https://zenodo.org/records/21082251) | CC BY 4.0 | Yes | 1.6 GB | Piano and violin, clean stems, beats |
| [MedleyDB Sample](https://zenodo.org/records/1438309) | CC BY-SA 4.0 | Yes, share-alike | 0.42 GB | Real multitracks, melody annotations |
| [BabySlakh](https://zenodo.org/records/4603870) | CC BY 4.0 | Yes | 0.88 GB | 20 songs with MIDI, but only 16 kHz audio |
| [Freischütz](https://zenodo.org/records/20285754) | CC BY-SA 4.0 | Yes, share-alike | 12.3 GB | Opera, multitrack |
| [JMHBM, "Electron"](https://freemusicarchive.org/music/beat-mekanik/single/electron-free-stems/) | CC0 | Yes | Not stated | Chillstep, G sharp minor, 65 BPM. Stem link not checked |
| [Psycliq, "Mathemagician" EP](https://psycliq.com/tag/free/) | CC BY | Yes | Not stated | Five songs. 2012 links not checked |
| [WangleLine stems](https://wangleline.itch.io/wangleline-stems) | Own terms: free in creative work, no unmodified redistribution | Yes in creative work | Not stated | R&D use not mentioned |
| [TeknoAXE, "I'm Everywhere"](https://archive.org/details/imeverywherestems) | CC BY 4.0 as marked | Unclear: uploader not confirmed as the artist | 0.43 GB | Electronic, 140 BPM |

Also possible, but the official download page was not found: the multitracks of Nine Inch Nails' "Ghosts I-IV" (CC BY-NC-SA).

### Needs the owner to request access

| Source | Licence | Why it might be worth it |
|---|---|---|
| [Sanidha](https://ccml.gtcmt.gatech.edu/data/Sanidha/) | CC BY 4.0 | Carnatic music with clean stems and non-Western metre. Needs an emailed request |
| [MedleyDB](https://zenodo.org/records/1649325) full set | Restricted | Many real multitracks with melody and instrument annotations |

### Do not use

- **"CC0" multitracks of famous songs on archive.org** (Queen, Bowie, Madonna and others). Uploaders applied those labels, almost certainly without the right to. Treat them as leaked, whatever the page says.
- Cambridge-MT's library, until someone reads its terms; the site refused my request.

### Gap

I found no freely downloadable rock or metal song with stems and section annotations. The band track above has stems only.
