---
name: tiling-materials
description: How to make a repeating (tileable) material in Blender - steel plates, brick, planks, tiles, plaster - with the prelude's avgen_tile helpers: noise and real geometry that wrap at the edges, colour, normal, packed occlusion/roughness/metallic and height maps in AV Gen's conventions, a check, a worked example, and the craft that keeps it from looking like a pattern. Read before making a texture that repeats in Blender.
---

# Repeating materials in Blender

Marker: AVGEN-SKILL tiling-materials

## Blender or Substance 3D Designer

- **Designer, when you have its tools:** the person's material library first, then a Designer material or graph. It has
  more kinds of surface and the person can go on editing the graph.
- **Blender, when Designer is not offered,** or when the pattern is built from shapes you would model anyway (plates with
  seams, bricks, planks, tiles, panels) and must match a model you are making.
- **Not a repeating tile at all:** wear that follows one model's own edges, a sign, a one-off stain. That is a texture for
  that model.

## The steps

1. Start a tile and give it its real width. `size` is 1024 unless a hero surface seen close needs 2048. One at 1024 takes
   well under a minute; 2048 takes about four times as long and up to 3 GB of memory, so make one tile a run.
2. Bake geometry if the surface has parts: `t.blocks(...)`, or any objects of your own standing between 0 and `metres`.
3. Build masks from the shape and from noise, then colours, roughness and metal from the masks.
4. `t.save(...)`. Read `problems` (fix all of them) and `notes`, then **open the picture** it names. The left side shows
   the material four tiles wide, which is where a repeat gives itself away; the lower right shows it at full size.
5. Improve it once or twice from what you saw, then put it on something and look again in the scene's light.

Pass `asset` on `blender.run` (the tile's name) so its scene is kept. The script itself is kept as
`art/src/blender/<name>.py`: to revise, change that script and run it again.

## The helpers

`t = avgen_tile(name, size=1024, metres=1.0, seed=1)`. Everything it returns is a numpy array the size of the tile, first row
at the top, that wraps at every edge as long as you only combine such arrays. The same script always writes the same files.

| Call | Gives |
|---|---|
| `t.noise(cells, seed=0, octaves=5, gain=0.5, warp=0.0)` | Clouds from 0 to 1 around 0.5: about a sixth lies above 0.67, a fortieth above 0.83. `cells` is how many blobs fit across; `(12, 340)` makes fine level lines, `(80, 5)` runs that go down. |
| `t.scratches(count, length, width, angle=0.0, spread=180.0, seed=0)` | Thin straight marks, in metres and degrees. |
| `t.blocks(rows, columns, gap, thick, bevel=0.003, corner=0.004, shift=0.0, vary=0.0, tilt=0.0, lift=0.0, seed=0)` | A mesh of bricks, plates or planks. `shift=0.5` with an even number of rows is brickwork; `shift="random"` suits planks. |
| `t.bake(objects, reach=None, floor=0.0)` | Fills `t.height` (metres), `t.occlusion`, and `t.id`, a random number for each block. |
| `t.step(x, low, high)` | A soft threshold, 0 at `low` and 1 at `high`; swap them to turn it round. |
| `t.mix(a, b, amount)`, `t.ramp(x, (0.3, "#553a2a"), ...)` | Blends, and colours along a mask. Colours are sRGB, as you would pick them. |
| `t.blur(x, metres)` | A soft copy. `x - t.blur(x, 0.006)` is above zero on rims, below in grooves. |
| `t.save(colour, roughness, metallic=0.0, height=None, occlusion=None, relief=1.0)` | The four maps, the picture, the check. |

Also: `avgen_tile_check(name, size=None)` checks maps already on disk (edges that do not meet, a wrong size, a normal map
saved as colour, an empty map; it cannot tell whether roughness was saved as colour), `avgen_tile_material(name)` makes a
Blender material from them, and `avgen_tile_uv(obj, metres)` lays the tile on a model at its real size and reports the
stretch.

## A worked example: steel, rust, stains, scratches

```python
import numpy as np
t = avgen_tile("rusted_plates", size=1024, metres=1.5, seed=7)
# Real plates, a quarter of a metre wide, baked down: rounded rims, open seams, none quite level.
t.bake(t.blocks(6, 6, gap=0.007, thick=0.007, bevel=0.004, corner=0.010, tilt=0.0015, lift=0.001))
plate = t.height
seam = t.step(plate, 0.004, 0.001)                          # 1 at the bottom of a seam
near = 1 - t.blur(plate, 0.03) / 0.007                      # rises towards a seam
broad, mid = t.noise(7, 1, 3), t.noise(27, 2, 6, warp=0.4)
fine, pits = t.noise(200, 3, 2), t.noise(60, 4, 4, 0.7)

# Rust: grows out of some seams and not others, with a ragged edge.
grow = 0.9 * near + 1.1 * (broad - 0.72) + 0.7 * (mid - 0.5) + 0.12 * (fine - 0.5)
crust = np.maximum(t.step(grow, 0.0, 0.05), seam)
runs = t.step(t.noise((80, 5), 5, 3), 0.55, 0.75) * t.step(broad, 0.45, 0.65)   # thin, downward
stain = np.maximum(t.step(grow, -0.22, 0.02), 0.7 * runs)

# Steel: brushed, handled, scratched, no two plates alike.
brush, hands = t.noise((12, 340), 6, 2), t.noise(11, 7, 5, warp=0.8)
marks = np.maximum(t.scratches(260, 0.12, 0.0012, angle=35, spread=70, seed=8),
                   t.scratches(120, 0.30, 0.0010, angle=-60, spread=40, seed=9)) * t.step(hands, 0.35, 0.6)
rim = t.step(plate - t.blur(plate, 0.006), 0.0006, 0.0016) * (1 - crust)

steel = t.ramp(0.75 * hands + 0.25 * brush + 0.12 * (t.id - 0.5), (0.3, "#7b7d80"), (0.5, "#909294"), (0.7, "#a5a6a5"))
steel = t.mix(steel, "#cbcac6", np.maximum(0.5 * marks, 0.45 * rim))
steel = t.mix(steel, t.ramp(mid, (0.35, "#5a3a28"), (0.65, "#86603f")), 0.7 * stain)
rust = t.ramp(0.35 * mid + 0.4 * pits + 0.25 * fine, (0.36, "#3a231b"), (0.48, "#5b3322"), (0.58, "#784527"), (0.70, "#96602f"))
rust = t.mix(rust, "#35221c", 0.6 * t.step(grow, 0.08, 0.40))          # old rust, away from the edge, is darker
colour = t.mix(steel, rust, crust)

rough = t.mix(0.30 + 0.35 * (hands - 0.3) + 0.15 * (brush - 0.5) + 0.25 * stain, 0.82 + 0.15 * (fine - 0.5), crust)
metal = (1 - crust) * (1 - 0.35 * stain)
height = plate + crust * (0.0003 + 0.0009 * pits) - (1 - crust) * 0.0001 * marks
result = t.save(colour, rough, metal, height)
```

Brick, planks, stone slabs and panels follow the same order: shape, where things gather (seams, low spots, undersides),
what the clean surface looks like, what has happened to it, then height last.

## What makes it look real

- **Patchy, never an even frame.** Wear that follows every edge by the same amount reads as a drawn grid. Multiply or add
  a broad noise so that some seams are heavy, some thin and some clean.
- **No landmarks.** One dark blot or one odd shape repeats across the whole wall. Spread the strongest contrast over many
  middling shapes, make the tile wide enough to hold plenty of parts (5 or 6 blocks across or more), and keep big slow
  changes faint. If your eye finds the same spot in the picture's left side four times, soften that spot.
- **Marks of many sizes.** One noise cut off hard at one size gives leopard spots. Mix two sizes, let a second noise thin
  them out, and give each block its own tone with `t.id` before adding marks.
- **Real size.** Decide from the object: a brick is about 0.21 x 0.065 m with 0.01 m joints, a board 0.10 to 0.20 m
  wide. Give all lengths in metres and hand over `tileMetres`.
- **Colour comes from the material, not from light.** No painted shadows or highlights. Bare metal is grey with `metallic`
  1 and its look comes from roughness; rust, paint, dirt, wood and stone are `metallic` 0. Vary roughness: it is what
  moves when the camera does.
- **Restrained normals.** Real relief is small: bevels a few millimetres, grain and pits well under one. Keep `relief` at 1
  and change the height instead. A note that says steep usually means the fine detail is too deep.
- **Nothing important finer than a pixel.** In a 1080-line picture a pixel covers about 0.7 mm for each metre of distance.
  Strong detail below two of those (7 mm at 5 m) sparkles in motion. Keep the finest lines and grain faint, and raise the
  roughness where they are dense. The bright rims of polished metal are the usual culprit: make them rougher or wider.
- **Low stretch on curved models.** Lay the tile along the surface: round a cylinder, unroll it, with a whole number of
  tiles round it so the ends meet. `avgen_tile_uv(obj, metres)` maps from the nearest side: right for boxes, walls and
  floors, stretched on round forms. `avgen_tile_uv(obj, metres, project=False)` measures your own UVs; aim for `worst`
  below 1.2.

## Handing it over

- **On a model you are making:** `avgen_tile_material(name)` on the object, the UVs in tiles, export the GLB, import it.
- **On a model or terrain already in the scene:** report the `files` by slot, `normalConvention: opengl`, `tileMetres`, the
  tiles for each UV unit (`uvScale`) and the `heightDepth` that `save` returned. The engine agent puts them on with
  `material.set_textures`.
- The height map is never inside the GLB: hand it over with its depth when the surface is seen from close by.
