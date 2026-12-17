# ADR-2896: project.missing-recent opens a project of its own

Status: accepted

## Context

The test relied on `project.create-save-reopen`'s project being in Recent and removed the first Remove button, whatever row that was.

## Decision

It copies the Audio Response Lab example into its own folder, opens it, closes it, moves it away, and counts the Remove buttons before and after, so it neither needs another test nor removes another test's row.
