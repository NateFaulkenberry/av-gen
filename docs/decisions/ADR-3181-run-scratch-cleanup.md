# ADR-3181: An art run's scratch is removed when the run ends

Status: accepted

## Context

Art runs left throwaway folders (trial maps, bakes of hundreds of MB, test renders) in the project's `art/work` tree,
where they pile up beside the files later steps use.

## Decision

- Blender and Houdini runs get `AVGEN_SCRATCH` (`art/work/_scratch/`). When the run ends, Studio removes what the run
  made there, and any new folder directly under `art/work` or `art/work/<asset>` named `trial*`, `scratch*`, `tmp*` or
  `temp*` (case-insensitive, optional leading `_`, `.` or `-`). It happens before the produced-file list, so scratch is
  not listed or taken for an asset; the result names what was removed (`scratchCleared`).
- Never touched: folders that existed before the run, files outside `art/work` (`art/src`, `art/out`, `art/preview`),
  asset `maps` folders, and symbolic links.
- Skills tell the agent where throwaway files go and that kept files must not.

## Tests

Pruning is tested directly (removed and kept sets) and through a blender.run with the fake Blender.
