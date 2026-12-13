# ADR-2665: a reply selects as one text

Status: accepted

## Context

The owner, 7 Dec: only one line of a multi-line Create reply can be selected at a time.

The cause is in `richText`. It split a reply into blocks (paragraphs, headings, bullets and code) and gave each block its own read-only `InputTextMultiline`. A field's selection cannot leave the field, so a list selected one bullet at a time. As a side effect, inline bold and `code` styling were dropped.

The 7 Dec polish plan (24-polish-audit, section 3) recommended option B: a kit text flow that the kit both lays out and draws.

## Decision

The new flow has two halves.

**`kit/text_flow_logic` (ImGui-free).** This half covers:

- `layoutFlow`: blocks become runs of words in three faces (body, strong, mono), with bullets, code boxes and block ranges. It takes an injected measure function.
- `hitTest`: the nearer character gap, UTF-8 safe.
- `caretX`.
- `rangeText`: copied bullets read "- item".
- `wordAt` and `blockAt`.

**`kit/text_flow` (ImGui).** This half provides:

- `textFlow(id, blocks, width, colour)`. Layouts are cached by id, a hash of the text and the width.
- One app-wide selection. Its controls:
  - Press-drag selects, with auto-scroll at the parent's edges.
  - Double-click selects a word and triple-click a block. Shift-click extends.
  - Cmd+A over a flow selects all of it, Cmd+C copies, and Esc or a click elsewhere clears.
  - The right-click menu has Copy and Select All.
- The selection drawn in ImGui's text-selection colour. Inline code sits on a raised chip; code blocks are boxed.
- `textFlowHasSelection()`. While it is true, the application passes Cmd+C and Cmd+A to the flow instead of the shell's Edit commands.

In Create, `richText` draws a reply as one flow, so a drag selects across its paragraphs, headings, bullets and code. `selectableText` (person messages, errors, decisions) uses the same widget.

## Consequences

- Six CPU tests cover layout, wrapping, faces and the code box, hit-testing, the copied text, and word and block boundaries.
- Selection does not cross messages. Each message is its own flow, and "Copy Chat" copies the whole conversation. Cross-message selection needs the selection held in thread offsets (plan section 3, design B, "selection model"). That is left for later.
