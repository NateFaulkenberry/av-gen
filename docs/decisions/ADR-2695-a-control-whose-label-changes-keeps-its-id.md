# ADR-2695: a control whose label changes keeps its id

Status: accepted

## Context

Dear ImGui derives a control's id from its label. The status bar's frame-rate button showed the frame rate in its
label, and the Notifications bell showed the unread count, so both buttons got a new id whenever the number changed.
A click on either is a press on one frame and a release on a later one. If the number changed in between, the release
landed on a different id and the click did nothing. The Studio E2E suite found this: the frame-rate popover failed to
open about one time in three.

## Decision

A control whose visible label changes while a person is clicking it takes a fixed id with `###` (`###studio-fps`,
`###studio-bell`). The E2E test `overlays.fps-popover` clicks it and checks that the popover opened.
