# ADR-3164: Open notes sit above the message box and go with Send; Stop is there while any agent works

Status: accepted. Amends ADR-2671 (the Results panel's notes list and Request revision), ADR-2730 and ADR-3157's neighbours.

## Decision

- The open notes are listed in the chat column, directly above the message box: the list grows with each note to a third of the
  column (240 pt at most) and then scrolls. Each note keeps Go to frame / Go to time, Open in Inspect, Snap to selected or Unsnap,
  Edit and Delete. The Results panel has no notes header any more: Time note is in the clip transport row, after the frame
  readout (and in the Results menu), and the Resolved checkbox and the Resolve buttons are gone.
- Send carries the typed words and every open note as one request: the same briefing, the same `markSent` bookkeeping and the
  same agent context Request revision always had (`CreateModel::requestRevision`; messages waiting for the next turn go first).
  With no words and open notes, Send sends the notes. While a request runs, Send queues the words as before and the notes wait
  for it to end. The Request revision button and the `create.request_revision` command are removed (it had no shortcut).
- A sent note leaves the list, the viewer's marks and the clip slider's ticks; it stays stored with its request (journal status
  `sent`, `sentIn`), is kept across a reload, and the iteration's own message in the thread lists the notes sent with it.
  Notes resolved before stay resolved and are not listed.
- While any agent of the request works (the signal the status bar's "Claude working" uses: the task is unfinished), the composer
  has Stop: alone when the box is empty, beside Send once words are typed (Send queues them, Stop stops the whole request, the
  running art or engine agent and their application processes with it).

## Tests

Studio E2E `regress.notes-sent-with-message`, `regress.notes-list-capped`, `regress.stop-while-agent-works`; unit tests for the
send gate with notes; the review-panel input test drives the list in its new place.
