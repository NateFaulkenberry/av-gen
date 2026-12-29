# ADR-2730: a clip plays in the review viewer, and a note on it belongs to a frame

Status: accepted (2026-12-14), ui/114-review-clip-player

Builds on ADR-2360 (the result viewer), ADR-2650 (notes go straight onto the picture), ADR-2670 (the stage's own hover).

## Context

A clip card in Create's rail showed a black thumbnail and its tooltip said "Clips open in the system player, not in the
viewer": a rendered clip could not be looked at where its stills were, and could not be noted. The owner asked for the same
review on a clip as on an image: play, pause, a frame back and forward, a slider to drag through it, and notes.

## Decision

1. `assets::VideoReader` (src/assets/video_reader.hpp; AVAssetReader in video_reader_apple.mm, a stub elsewhere, no new
   dependency): the file's frame count and rate, `seek(n)` and `readNext()`; frame n is the n-th sample in presentation order.
   A step or a scrub is one reposition, playback one decode a frame.
2. `kit::ClipPlayer`: one reader on its own thread, one RGBA texture the size of the clip written in place (a `TextureSink`;
   the app gives it a pooled GPU texture, because ImGui keeps a bind group per texture id and a freed texture's address
   reused would show a stale picture). The playhead is a frame. Playing, the clock (frame = start + elapsed * fps)
   chooses the frame, so a slow decode drops frames and never slows the clip; it decodes up to four frames ahead. Standing,
   it decodes exactly the playhead's frame; a jump discards frames decoded for an earlier one. Audio is not played (amended by ADR-3379: it is).
3. The viewer takes a clip card in its panes like a still (`pickable` now includes a clip that is a video file; the default
   pair stays stills). A transport bar sits under the stage: back, play and pause, forward, a slider (drag to scrub; a
   scrub pauses and resumes on release), the time and the frame number against the total, and a tick for each note on the
   clip. Space plays and pauses, Left and Right step a frame (Shift: ten) while the pointer is over the viewer or Results has
   the keyboard; the app's own transport leaves those keys then (`ResultViewer::clipKeys`). In Flip mode Space keeps
   flipping. A second clip in the pair follows the first's frame.
4. A note on a clip is the ordinary result note plus `anchor.output.frame` and `anchor.output.clipTime` (journal fields,
   optional; an older journal reads as before). Its `time` stays the project moment (the manifest's start plus the clip
   time), so snapping and the revision briefing work unchanged. It is drawn only while the playhead is on its frame; the
   list reads "frame 96 (3.20 s into the clip)" and its Go to frame button, or a click on its row, puts the playhead there.
5. A card's thumbnail for a video is a frame of the video itself (the image cache decodes the frame a third of the way
   in), not the kind's icon.

## Amendment (2026-12-22): playback keeps the clip's rate

The owner found a rendered 1920x1080 60 fps clip choppy. Measured first (the owner's 25 Mbit/s H.264 clip, a keyframe
every 117 frames with B-frames, in the hidden bench `[.clip-bench]` and in Studio): AVAssetReader decodes it through
VideoToolbox at 0.6 to 0.8 ms a frame median (700 a second quiet, 136 to 450 a second beside 24 busy loops), the swizzle
and upload copy add a fraction of a millisecond, and Studio's UI held a steady 16.7 ms frame while playing. Decode and
upload were not the cause. The player was: in Studio, with load 11 on 12 cores, 160 of the 181 frames the clock passed in
three seconds reached the screen (88%), and 21 UI frames showed no new picture although the playhead kept the clock.

1. **The clock was read on the frame boundaries.** Playing rebased the clock on a pump, so with a display at the clip's
   rate (or a multiple) every later pump landed exactly on a frame change and a fraction of a millisecond of jitter
   decided between frame n and n - 1: a repeat, then a skip (46 of each in 180 pumps in the unit model at 60 Hz). The
   clock's zero is now the first pump after a jump and the playhead is read half a pump late (`clip::frameAt`,
   `clip::PumpPeriod`, the median of the last 15 pump intervals; src/ui/kit/clip_pacing.hpp), which puts the pumps between
   the frame changes. It is still the clip's own clock: a slow UI drops frames and never slows the clip.
2. **A decoder behind the clock repositioned after eight frames,** onto the late frame itself. A reposition restarts
   the decoder at the keyframe before its frame (40 to 280 ms for this clip), so a decoder that fell behind for a moment
   fell further behind with each catch-up; and under heavy load (the full Studio E2E at load 188 on 12 cores) the
   decoder fell so far behind that 2 of 181 frames reached the screen. The decoding itself, not the copying, was what
   starved, and AVAssetReader's own threads do not take the caller's priority (the same 300 frames decoded no faster
   from a user-interactive thread).

   So the reader now decodes its own samples: AVAssetReader hands out the compressed samples (pass-through) and a
   VideoToolbox decompression session, marked real-time, decodes them on the player's decode thread (user-interactive
   QoS); a short reorder queue puts B-frames back in presentation order. That makes it possible to skip a frame no other
   frame refers to without decoding it (`VideoReader::readNext(frame, dropDisposable)`; most B-frames, three quarters of
   this clip). The player (`clip::planPlaying`, with the decode thread's measured costs and the file's keyframes,
   `VideoStreamInfo::keyframes`): up to 6 frames behind it decodes every frame and a frame a moment late is still shown;
   further behind it drops disposable frames, catching up while the frames it does decode keep the picture moving; more
   than half a second behind with no quick catch-up, it repositions on the first keyframe the clock will not have passed
   once the reposition is done. Frames are dropped on the clock; the picture never plays slow for more than half a
   second. A reposition (a seek, a step back, a scrub) also decodes only the reference frames up to its frame.

Also: decoded frames go through a ring of reused buffers (`clip::FrameRing`) instead of a fresh 8 MB allocation each;
the reader keeps its place across a jump, so a step forward or a play from the paused frame reads on instead of
restarting at a keyframe; the BGRA-to-RGBA copy works a word at a time. Not done, with the reason measured: zero-copy
IOSurface textures through Dawn's SharedTextureMemory (the CPU upload copy is 0.1 to 0.5 ms of a 16.7 ms frame, and it
would need two device features and access fences around ImGui's pass); audio (played since ADR-3379, which keeps the
picture with it by whole pump periods).

## Tested

tests/unit/test_video_reader.cpp (count, rate, frame at an index, the player); tests/rendering/test_ui_review_panel_input.cpp
[clip-player][real-input] (a click on the card, the transport's buttons, a slider drag, Space/Left/Right, a note on a frame
that shows only there, goes back to its frame from the list, and reloads); the Studio E2E `clip.*` cases.
Playback (the amendment): tests/unit/test_clip_pacing.cpp `[clip-pacing]` (the frame for a time at 60 and 120 Hz with
jitter, a slow display, the pump period, the late/read-on/keyframe rule, a simulated decoder at 2, 17.5 and 40 ms a frame,
the ring); tests/unit/test_video_reader.cpp (keyframes, a frame passed over without its pixels); the Studio E2E `regress.clip-playback-rate` (a rendered
1080p60 clip played three seconds by its play button: at least 90% of the frames its clock passed reach the screen, or 50%
when the load average is above the core count; the playhead within six frames of the clock; Right and a slider drag land
on their frame); the hidden bench `[.clip-bench]` in tests/rendering/test_clip_player.cpp (AVGEN_CLIP_BENCH=<clip>).
