# ADR-2897: The Note button is a full-height toolbar button

Status: accepted

## Context

The Note tool's button in Inspect's toolbar was an `ImGui::SmallButton`, 13 px against 19 px for Frame and Clean.

## Decision

It is an `ImGui::Button`, like the others. `inspect.note-button-height` compares the two.
