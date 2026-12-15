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
   it decodes exactly the playhead's frame; a jump discards frames decoded for an earlier one. Audio is not played.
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

## Tested

tests/unit/test_video_reader.cpp (count, rate, frame at an index, the player); tests/rendering/test_ui_review_panel_input.cpp
[clip-player][real-input] (a click on the card, the transport's buttons, a slider drag, Space/Left/Right, a note on a frame
that shows only there, goes back to its frame from the list, and reloads); the Studio E2E `clip.*` cases.
