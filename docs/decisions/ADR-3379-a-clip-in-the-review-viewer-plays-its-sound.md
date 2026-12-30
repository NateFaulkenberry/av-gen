# ADR-3379: A clip in the review viewer plays its sound

Status: Accepted (2026-12-29). Amends [ADR-2730](ADR-2730-a-clip-plays-and-is-noted-in-the-review-viewer.md).

## Context

ADR-2730 left a clip's sound out. The owner asked for it: a video with sound, in the review panel, plays no sound.

## Decision

1. **What sounds.** The clip the transport drives (side by side: the first, whose playhead leads; in Flip: the one shown),
   while it plays, from the playhead. Standing, stepping and dragging the slider are silent; a seek while playing goes on
   from the new place. Pause, the end, another result, a viewer that was not drawn last frame (another workspace, a
   hidden panel) and a project switch stop it (`ResultViewer::beginFrame`, called by `CreateWorkspace::update`).
2. **Its own output.** `kit::ClipSound` holds its own `audio::AudioPlayer`: the system's default output, which the song
   plays on too, followed when it changes (ADR-2885), opened at the first sound and released when no clip is shown.
   Nothing of the project's is used: no transport, analysis, signals or MIDI, and nothing is marked unsaved. The track
   is decoded whole (`assets::readClipAudio`, an AVAssetReader to float PCM on the picture's timeline, so a late track
   has silence before it) on its own thread, begun when the clip is first shown.
3. **The clock.** The picture's clock starts: a play or a seek puts the sound where the picture is. While it plays the
   sound leads and is never touched, because a skip or a change of speed is heard. The picture follows: the difference is
   smoothed over half a second (a device's position moves a buffer at a time) and, past 15 ms or a pump, the picture's
   clock is moved by whole pump periods (`clip::SoundFollow`). Whole periods keep the pumps where ADR-2730's pacing put
   them, between the clip's frame changes, so a correction is one frame held a refresh longer or shorter and nothing
   else. The playhead never goes back. A device that stops taking samples is not followed.
4. **The song.** Of the song and a clip, the one started last is heard. A clip started while the song plays silences the
   song's output only (`AudioPlayer::setHushed`): it plays on, keeps its place, drives the picture and the analysis, and
   is heard again when the clip stops. The song started while a clip sounds pauses the clip.
5. **Never in a show or a take.** No clip sound while a show or performance mode is on, a projection is up, or a take is
   being recorded. A scripted run (E2E, a capture, a ui-script) opens no device.
6. **The speaker button** in the clip's bar turns the sound off and on, kept in the person's settings
   (`general.clipSound`). It is disabled for a clip with no sound.

## Not covered

A live input that records the default output itself (a loopback device) hears a clip as it hears anything else.

## Tested

With a `Pulled` output, so no test opens a device: tests/unit/test_clip_pacing.cpp (the follow, a sound fast or slow),
test_video_reader.cpp (mono, odd rates, short, long and late tracks), test_audio_player.cpp (hushed);
tests/rendering/test_clip_player.cpp (90 s against a device 0.2 % fast and slow);
tests/rendering/test_ui_review_panel_input.cpp `[clip-sound][real-input]`.
