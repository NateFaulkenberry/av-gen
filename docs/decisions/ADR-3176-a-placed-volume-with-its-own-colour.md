# ADR-3176: A placed volume with its own colour: a box that draws a scene grid as a medium of its own

Status: accepted

## Context

ADR-3145 and ADR-3148 let a Houdini smoke or pyro (still, or a sequence) become the scene's fog: the file fills a grid,
and `environment.volumeDensityField` makes it the fog's density. That makes it the scene's AIR: one density, the fog's
colour, no colour or glow of its own, and only one per scene. A green smoke plume beside the normal fog, a glowing
plume, or two clouds of different colours were not reachable. The plan for it (`06-vdb-m2-and-animated-geo.md` section
1.4, "route C") named a fifth placed medium beside ADR-562's fog bank, vortex and tornado; the owner approved it.

## Decision

- **A new effect type `volume` (`EffectKind::Volume`, 48), a placed medium** in the volumetric march
  (`world/effects/kinds/volume_effect.cpp`, `shaders/volume.wgsl`). Its scene block is an ordinary effect (`effects`, ADR-702): a
  box (`centerX/Y/Z`, `sizeX/Y/Z`, `yaw`), `grid` and `temperatureGrid` (names), and the parameters `density`, `color`,
  `scatter`, `emission`, `emissionColor`, `heat`, `selfShadow`. Every number is a parameter, so a route, a timeline key
  and a preset reach it; the two names are text (`EffectTextField`, stored in `EffectValueStore::texts`, written by the
  kind's own `writeExtra`/`readExtra`).
- **The density is a scene grid, not a second texture.** `grid` names a field of the scene that reads a scalar grid. The
  grid already has everything a volume needs and the owner asked for: loading from a file (`initialFile`) or a sequence
  (`framesFile`), the frame for the scene clock as a pure function of it (ADR-3148, so seek equals play), the memory
  budget (128 cells an axis, 4M floats for all grids, the frame cache's 256 MB) and the refusals. A second 3D texture and
  a second loader would duplicate and could disagree with it. The march reads the grid table (a storage buffer, the same
  trilinear gather the fog's density field uses, `gridScalarAt`), so no new binding was needed. The box stretches the
  grid's data over itself (the point is turned into the box's frame, divided by its size and mapped onto the grid's own
  bounds); zero outside the box exactly. The Houdini export's `volume` block stands the box where the VDB was made.
- **Several at once, within the march's four.** The placed media of every kind share `kMaxMedia` (4) slots, as ADR-562
  decided it as a march-cost limit; a fifth is counted as dropped and shown on the card as every kind's is. Each volume
  carries its own two names beside its slot (`AtmosphericFrame::mediaSource`), which the renderer resolves against the
  scene's fields every frame; a name that is not an enabled field is logged once and the volume draws nothing for it.
- **Every quality tier, Offline included**: the volume is one more medium in the one march, so it is marched wherever a
  medium is. With the froxel grid on (ADR-2217), the march runs for placed media alone and the grid is the environment's
  air, so a volume needs no froxel support and gets none. The CPU path tracer does not represent placed media at all
  (its coverage table names them, `atmospherics`, absent from a trace and drawn by the raster in a `--hybrid` render); a volume
  is a placed medium, so it is reported there exactly as the fog bank is, and a hybrid render keeps it. Nothing was added.
- **The bound** is the cylinder round the box (a hundredth wider), `mediumBoundOf` and `world::mediumBound`, so the march
  spends its samples inside it; a test holds every corner of the box inside it at any turn.
- **`density` is an optical depth** through the box's longest side where the grid reads 1 (the fog bank's rule, ADR-564), so
  resizing the box does not change how thick it looks.

## Consequences

- A volume is not the fog: it does not take the environment's height profile, noise or horizon density, and the
  environment's own `volumeEmission` tint reaches it as it reaches every medium.
- The surface glow on what floats above a medium (`vortexGlow`) is the first medium's alone and stays zero for a volume.
- The grid table's limits are a volume's: 128 cells an axis, 4M floats for every grid of the scene together.
