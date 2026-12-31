---
name: shader-layers
description: How to write a custom shader for an AV Gen project (a full-frame WGSL effect over or behind the scene, or the surface of one model), check it, see it and add it. Read before reaching past the look, post, grade and environment settings.
---

# Writing a shader layer

Marker: AVGEN-SKILL shader-layers

## Settings first, a shader when they cannot do it

Try the engine's own settings first: `parameter.search` for look/, post/ and grade/ (bloom, exposure, colour grade,
vignette, film grain, chromatic aberration, outlines and the stylised looks) and `environment.set` for the sky, fog and
light. They are tuned, cheap and already react to the music through routes.

Write a shader layer when the look is something no setting makes: a painterly or watercolour treatment, a glow or
pattern of your own design, a distortion, a feedback trail, an effect timed to the beat or shaped by the spectrum. A
layer draws over the whole frame. When the look belongs on one model (skin that ripples, facets that shift colour, veins
that glow), write a surface shader instead: see "A model's own surface".

## Light and patterns, not things

- A layer is for light, mist, liquid, patterns that follow a surface (cracks, veins, rings on the ground), the sky, and a
  treatment of the whole picture.
- A solid thing that stands in the scene (a flower, a creature, a lantern) should be a real model. It then gets the
  scene's light, shadow, haze and occlusion. Drive its size, position and glow with routes. Drawn in a layer it looks
  pasted on.
- Scene depth lets a layer hide behind things. It does not make a flat drawing solid, or give it a shadow or contact with
  the ground.
- A few shared models placed several times can fit a live budget. Measure the frame time before and after
  before you rule them out.

## The loop

1. `shader.check {name, source, stage}`. Static problems come back at once, refused, with `error.details.diagnostics`:
   each has a `line` and `column` in YOUR source. Fix those lines and check again.
2. Otherwise it returns a `job`: `job.wait` for it. A compile error fails the job; `result.shaderCheck.diagnostics` has
   the lines. A passing job has rendered a preview frame of the project with your layer in place: Read the image at
   `outputs[0].path` and judge the look. `result.shaderCheck.estimatedMsAt1080p` is its cost (a live frame has about
   16 ms for everything); over about 25 ms it is refused.
3. Iterate on the source and check again until the preview looks right. Pass `inputs` to preview other input values.
   Judge it in the full frame: does it belong, as well as read? Same light direction, haze and palette as the scene, and
   contact where it meets the ground. If it looks pasted on, redo it, as a model if it is a thing.
4. `shader.add {check: <job id>}` adds it to the project, one undo step. Checking a new source under the same name and
   adding it replaces the layer.
5. Tune it with `parameter.set` on `shader/<name>/<input>`; make it move with the music with `modulation.create` from a
   signal (`signal.list`) to that parameter. `shader.set` switches it off and on, changes its stage or its place in the
   order; `shader.remove` takes it out; `shader.list` shows what is there.

## Fading a layer

Every layer has a fade the engine applies: the parameter `shader/<name>/opacity`, 0 to 1, at first 1 (`shader.list` gives
the path; a shader with an input of its own called `opacity` has it at `layerOpacity`). Do not write a fade of your own.

- At 0 the layer is not drawn and costs nothing, so a project can hold many layers and show one.
- A `background` layer at 0.4 covers 40% of the background layers before it. To cross from A to B, with B later in the
  order, leave A at 1, bring B from 0 to 1, then set A to 0. Lowering A at the same time darkens the middle of the fade.
- A `post` or `late` layer at 0.4 is 40% of its effect over the picture it read.
- Two layers draw during a crossfade, so both costs count then.
- A layer with a PERSISTENT target starts over each time it comes back from 0: its trail is empty and `sys.frameIndex`
  counts from 0, so one that seeds itself on the first frame seeds again. Bring it in a second early if it needs time to
  fill.

## Looks that change by themselves

A `random` source with `steps` chooses one of that many things each time its trigger fires, never the last one again. Use one
per part of the look, all on one trigger, rather than keying many opacities by hand. Nothing remembers past looks: with a few
parts there are so many combinations that nobody sees one come back.

- The trigger: `signal.create_source {kind: "lfo", name: "bars16", settings: {shape: "square"}, parameters: {beatSync: true,
  beatsPerCycle: 64, pulseWidth: 0.05}}` rises every 16 bars of four. To give the person a "next look" key too, make a macro
  knob `next`, route `lfo.bars16` to `macros/next` (`op: max`), and trigger on `macro.next`; a MIDI key maps to `macros/next`.
- The worlds: `signal.create_source {kind: "random", name: "world", settings: {trigger: "macro.next", steps: 4, fadeSeconds: 8}}`,
  then route `random.world.0` to the opacity of the lowest of the layers, `random.world.1` to the next one up, and so on, each
  `op: replace`, `amount: 1`. In that order they cross with no dip, and one that is gone costs nothing.
- The rest: another `random` source with its own number of steps for each. `random.<name>` runs from 0 to 1: `amount` is the
  highest value, so 5 palettes on `palette/select` is `steps: 5`, `amount: 4`. Without `steps` it is any value in between.
- What a new world reads should be set when it starts to show, so give such sources no fade.
- `render.capture` two or three moments of a song: a scrub shows what the play shows.

## Words

Do not draw letters in a shader. `overlay.text` puts real type over the finished picture, in the fonts of this Mac, and
`overlay.shape` a rectangle, ellipse or line. A logo or wordmark that is a file goes there with `overlay.picture`: a PNG with
transparency that is in the project (`asset.import` brings it in), with its own colours. They come after the tone mapping, so a `background`, `post` or `late`
layer never changes them; one written for them does (below).

- `overlay.list` first: a layer of the person's stays as it is unless they ask for it. Its `box` is the place on the picture
  (0 to 1 from the top left, as `uv` is), so a layer can put a glow or an ornament behind the words.
- Every value is a parameter (`layers/<id>/opacity`, `/scale`, `/glow`): route a signal to it, or key it.
- Look at the frame after: words over a bright part need an outline, a shadow or a plate.

### An effect on the words

A shader that declares one input of TYPE `image` redraws one of those layers, words, a shape or a picture file, and nothing else:
`shader.check {name, source, images: {"words": "title"}}`. Its stage is `over`; leave `stage` out.

- The texture has that layer alone over the whole frame, sharp at the output's size, and 0 around it. Its colours are what
  the screen shows (0 to 1, not linear light) multiplied by their alpha. Return the same kind of value: it is drawn where
  the layer was, in its place. `inputImage` is black here, and there is no bloom: draw a glow yourself.
- Move, slice or repeat by reading at another `uv`. To fade a part scale all four numbers; to add light add to `.rgb` and
  a little to `.a`.
- **`opacity` means something else here: it is how much of the effect shows. At 0 the words are plain, at 1 they are the
  effect alone.** To hide the words set the text layer's own opacity (`layers/<id>/opacity`).
- For a choice of effects, add each on the same words and route a `random` source's steps to their opacities (above): it shows
  one and crosses to the next. Two at once apply in order, the second to what the first made.
- It follows the layer when that is moved, restyled or renamed. While the layer is hidden the shader does not run.

A slice glitch: the words are cut in rows that jump sideways, with a coloured edge. `strength` 0 leaves them whole, so drive
it from the music: `modulation.create {source: "audio.onset", target: "shader/slices/strength", amount: 0.8}`.

```wgsl
/*{
  "DESCRIPTION": "Rows of the words jump sideways, with red and blue left behind at the edges",
  "INPUTS": [
    {"NAME": "words", "TYPE": "image"},
    {"NAME": "strength", "TYPE": "float", "DEFAULT": 0.0, "MIN": 0.0, "MAX": 1.0},
    {"NAME": "rows", "TYPE": "float", "DEFAULT": 40.0, "MIN": 4.0, "MAX": 200.0},
    {"NAME": "reach", "TYPE": "float", "DEFAULT": 0.12, "MIN": 0.0, "MAX": 0.5},
    {"NAME": "split", "TYPE": "float", "DEFAULT": 0.01, "MIN": 0.0, "MAX": 0.1}
  ]
}*/
fn chance(a: f32, b: f32) -> f32 {
    return fract(sin(a * 12.9898 + b * 78.233) * 43758.5453);
}
fn mainImage(uv: vec2<f32>, fragCoord: vec2<f32>) -> vec4<f32> {
    let beat = floor(sys.time * 12.0);
    let row = floor(uv.y * inputs.rows);
    let cut = step(1.0 - inputs.strength * 0.7, chance(row, beat));
    let shift = (chance(row, beat + 7.0) - 0.5) * 2.0 * inputs.reach * inputs.strength * cut;
    let apart = vec2<f32>(inputs.split * inputs.strength, 0.0);
    let at = uv + vec2<f32>(shift, 0.0);
    let left = textureSampleLevel(words, linearSampler, at - apart, 0.0);
    let middle = textureSampleLevel(words, linearSampler, at, 0.0);
    let right = textureSampleLevel(words, linearSampler, at + apart, 0.0);
    return vec4<f32>(left.r, middle.g, right.b, max(middle.a, max(left.a, right.a)));
}
```

## The contract, in brief

A layer is one WGSL file: an optional JSON header in a block comment, then a body that defines

    fn mainImage(uv: vec2<f32>, fragCoord: vec2<f32>) -> vec4<f32>

`uv` runs 0..1 from the top left, `fragCoord` is in pixels. Return linear HDR colour (values above 1 bloom). The engine
declares everything else, so declare no resource bindings of your own (no group or binding attributes):

- `sys.time`, `sys.timeDelta`, `sys.frameIndex`, `sys.passIndex`, `sys.renderSize`, `sys.passSize` (pixels).
- `sys.audio` = (rms, bass, mid, treble), `sys.audio2` = (lowMid, highMid, onset, beatPhase),
  `sys.beat` = (bpm, beatCount, barPhase, progress). beatPhase is 0 on the beat and rises to 1.
- `inputImage`: the scene, for a `post` layer (before tone mapping) or a `late` one (after the trails); black for a
  `background` layer, which draws only where the scene has nothing. Sample with `linearSampler`; prefer
  `textureSampleLevel(tex, linearSampler, uv, 0.0)`, which is valid anywhere, loops and branches included.
- `audioSpectrum`: binCount x 1, `.r` the log magnitude 0..1 (sample it at x = frequency position).
- `audioWaveform`: 2048 x 1, the sound itself (about the last 43 ms, oldest left): `.r` left, `.g` right, `.b` their mean,
  -1..1, 0 in silence. It starts on a rising zero crossing, so a line drawn from it stands still. For a line of one
  thickness take the distance to its nearest pieces, as the scope example below does; a plain `abs(uv.y - wave)` is thick
  where the wave is flat and breaks up where it is steep.
- A long that is a choice names its values: `{"NAME": "shape", "TYPE": "long", "VALUES": [0, 1, 2], "LABELS": ["Round",
  "Square", "Star"], "DEFAULT": 1}`. The person then picks a name from a list, and `shader.list` gives the names as
  `choices`; the value you set, route or map is still the number.
- `inputs.<name>` for each INPUT. Types: float, long, bool, color (vec4), point2D (vec2), event (1 for one frame), and
  `image`, which is a texture and not a value (see "An effect on the words"). Give
  each a NAME, TYPE, DEFAULT, and MIN and MAX for numbers. Each becomes the parameter `shader/<layer>/<input>`.
- PASSES: each pass but the last renders into a named TARGET (a texture the later passes and the next frame read by
  that name); the last draws the layer. `"PERSISTENT": true` keeps a target's previous frame (feedback);
  `"FLOAT": true` makes it HDR; `"WIDTH": "$WIDTH/2"` draws it at half size (cheaper).

## Reading the scene's depth

With `"DEPTH": true` in the header, a `post` or `late` layer can ask what the camera sees at a pixel. Use it for a glow
that objects hide, rings that run along the ground, mist that thickens with distance:

- `sceneDistance(uv)`: metres from the camera to the surface there; 1e7 where there is only sky.
- `scenePosition(uv)`: the world position of that surface. `sceneRay(uv)`: the world direction through the pixel.
- `sceneIsSky(uv)`: nothing solid was drawn there. Decide what sky does; do not leave it to the 1e7.
- `sceneProject(world)`: `.xy` is the uv of a world position, `.z` its distance, negative when it is behind the camera.
- `sceneHidden(world, margin)`: 1 when something solid stands more than `margin` metres in front of a world position, 0
  when it can be seen (or is outside the picture), soft between. Use it for "is this point covered" instead of comparing
  distances yourself: a bare comparison flickers. For a light inside a lamp, make the margin larger than the lamp.
- `sceneCamera.position`: the camera.

Only a layer that asks pays; `result.shaderCheck.estimatedDepthMsAt1080p` is roughly what the reads cost. What to know:

- Only solid surfaces are in the depth. See-through surfaces, water, most particles, ribbons, clouds and fog are not: a
  pixel of one has the distance of what is behind it. Over water that is the bed, so rings placed by `scenePosition`
  follow the bed, not the surface; for a level lake, meet the water yourself: `sceneCamera.position + sceneRay(uv) * t`
  at the water's height, where `t` is less than `sceneDistance(uv)`.
- A `background` layer draws before the scene, so it cannot read depth (refused). Use `post` and test `sceneIsSky`.
- Each read is the nearest pixel, never an average, so an edge has no false distances. Do not blur distances yourself:
  that draws a halo. Edges are smooth in a render with supersampling.
- Heat haze and other bends move the picture, not the depth; what shows through a portal has the distance of its opening.
- Depth of field and motion blur run after every layer, so they blur what a layer draws, by the depth behind it.
- The camera is this frame's. After a cut, a PERSISTENT target still holds the old shot; do not mix it with this frame's
  positions.
- Distances are in metres and do not depend on the resolution, so the live picture and the render agree. Make a width
  that must not shimmer far away grow with the distance, as the ring below does.

## A model's own surface

A surface shader has the same file, header, limits, tools and inputs, and draws the surface of one model. Its body defines

    fn surface(p: SurfacePoint, base: Surface) -> Surface

in place of mainImage. Pass `node` (the model) to `shader.check`, and `material` to reach only one of its materials.

- `base` is the model's own material at that point, its textures applied. Start from `var s = base;`, change what the look
  needs, return it. The engine then lights it as any material, with shadows, haze, reflections and bloom.
- `Surface`: `color`, `roughness`, `metallic`, `emission` (above 1 it blooms), `opacity`, `occlusion`, `normal` (world space).
- `SurfacePoint`: `position` (world, metres), `local` (the model's own space, which moves with it: anchor patterns to
  this), `normal`, `view` (towards the camera), `uv`, `distance` (metres), `pixel` (metres of surface under one pixel).
- Relief comes from the normal. Work out how steeply a height rises in each direction, in metres per metre, and return
  `surfaceBumpLocal(s.normal, slope)` for a pattern over `p.local`, or `surfaceBump(s.normal, slope)` over `p.position`.
  A slope of 0.3 is a clear ripple; above 1 it looks like foil.
- Fade detail finer than about two pixels with `p.pixel`, as below, or it shimmers when the model is far away.
- Changing colour alone looks painted on. Move the relief and the roughness together, so the light moves over the model.
- It works out nothing outside the point: no textures to sample, no scene picture, no depth, no discard, no dpdx or
  fwidth. For the music use `sys.audio`, `sys.beat` and inputs driven by routes.

What it cannot do yet: the outline does not move, so keep relief to about 1% of the model's size. Animated characters,
scattered copies and shapes made from primitives are refused. A path-traced render shows the model's own material. A
see-through surface needs a model whose material is already see-through. At most 8 in a scene.

## Limits

Limits the check enforces: no `loop` or `while`; a `for` counts a `var` from a number to a number (or a `const`) by a fixed
step, at most 256 times, and never changes its counter inside; nested loops multiply, at most 4096 loop trips per pixel;
at most 4 passes; no target larger than the frame; at most 2 FLOAT targets, 32 inputs and 64 KB of source.

## Examples

A soft colour bleed with paper grain (post):

```wgsl
/*{
  "DESCRIPTION": "Soft colour bleed with paper grain",
  "INPUTS": [
    {"NAME": "bleed", "TYPE": "float", "DEFAULT": 2.0, "MIN": 0.0, "MAX": 8.0},
    {"NAME": "grain", "TYPE": "float", "DEFAULT": 0.15, "MIN": 0.0, "MAX": 1.0}
  ]
}*/
fn hash(p: vec2<f32>) -> f32 {
    return fract(sin(dot(p, vec2<f32>(127.1, 311.7))) * 43758.5453);
}

fn mainImage(uv: vec2<f32>, fragCoord: vec2<f32>) -> vec4<f32> {
    let texel = 1.0 / sys.renderSize;
    var sum = vec3<f32>(0.0);
    for (var i = 0; i < 12; i++) {
        let a = f32(i) * 0.5236;
        let offset = vec2<f32>(cos(a), sin(a)) * texel * inputs.bleed * (1.0 + hash(fragCoord + f32(i)));
        sum += textureSampleLevel(inputImage, linearSampler, uv + offset, 0.0).rgb;
    }
    let base = textureSampleLevel(inputImage, linearSampler, uv, 0.0).rgb;
    let soft = mix(base, sum / 12.0, 0.6);
    let paper = 1.0 - inputs.grain * hash(floor(fragCoord * 0.5));
    return vec4<f32>(soft * paper, 1.0);
}
```

Rings that pulse out on the beat, brighter with the bass (post):

```wgsl
/*{
  "DESCRIPTION": "Rings that pulse out from a point on the beat",
  "INPUTS": [
    {"NAME": "tint", "TYPE": "color", "DEFAULT": [0.3, 0.8, 1.0, 1.0]},
    {"NAME": "strength", "TYPE": "float", "DEFAULT": 0.6, "MIN": 0.0, "MAX": 4.0},
    {"NAME": "center", "TYPE": "point2D", "DEFAULT": [0.5, 0.5]}
  ]
}*/
fn mainImage(uv: vec2<f32>, fragCoord: vec2<f32>) -> vec4<f32> {
    let scene = textureSampleLevel(inputImage, linearSampler, uv, 0.0).rgb;
    let aspect = sys.renderSize.x / sys.renderSize.y;
    let d = length((uv - inputs.center) * vec2<f32>(aspect, 1.0));
    let phase = sys.audio2.w;
    let x = (d - phase * 0.8) * 18.0;
    let ring = exp(-x * x);
    let energy = inputs.strength * (0.3 + sys.audio.y);
    return vec4<f32>(scene + inputs.tint.rgb * ring * energy * (1.0 - phase), 1.0);
}
```

Light trails: what is bright lingers and fades, through a persistent target (post):

```wgsl
/*{
  "DESCRIPTION": "Bright parts leave trails that fade",
  "INPUTS": [{"NAME": "decay", "TYPE": "float", "DEFAULT": 0.9, "MIN": 0.0, "MAX": 0.99}],
  "PASSES": [
    {"TARGET": "trail", "PERSISTENT": true, "FLOAT": true},
    {}
  ]
}*/
fn mainImage(uv: vec2<f32>, fragCoord: vec2<f32>) -> vec4<f32> {
    let scene = textureSampleLevel(inputImage, linearSampler, uv, 0.0);
    let previous = textureSampleLevel(trail, linearSampler, uv, 0.0);
    if (sys.passIndex < 0.5) {
        let bright = max(scene.rgb - vec3<f32>(1.0), vec3<f32>(0.0));
        return vec4<f32>(previous.rgb * inputs.decay + bright, 1.0);
    }
    return vec4<f32>(scene.rgb + previous.rgb, 1.0);
}
```

Rings that run along the ground on the beat, and mist that thickens with distance (post, reads depth):

```wgsl
/*{
  "DESCRIPTION": "Rings that run along the ground from a point, and mist that thickens with distance",
  "DEPTH": true,
  "INPUTS": [
    {"NAME": "centreX", "TYPE": "float", "DEFAULT": 0.0, "MIN": -500.0, "MAX": 500.0},
    {"NAME": "centreZ", "TYPE": "float", "DEFAULT": 0.0, "MIN": -500.0, "MAX": 500.0},
    {"NAME": "reach", "TYPE": "float", "DEFAULT": 30.0, "MIN": 1.0, "MAX": 500.0},
    {"NAME": "ringColour", "TYPE": "color", "DEFAULT": [0.3, 0.9, 1.0, 1.0]},
    {"NAME": "ringGlow", "TYPE": "float", "DEFAULT": 2.0, "MIN": 0.0, "MAX": 10.0},
    {"NAME": "mistColour", "TYPE": "color", "DEFAULT": [0.35, 0.4, 0.55, 1.0]},
    {"NAME": "mistMetres", "TYPE": "float", "DEFAULT": 120.0, "MIN": 5.0, "MAX": 2000.0}
  ]
}*/
fn mainImage(uv: vec2<f32>, fragCoord: vec2<f32>) -> vec4<f32> {
    let scene = textureSampleLevel(inputImage, linearSampler, uv, 0.0).rgb;
    if (sceneIsSky(uv)) {
        return vec4<f32>(scene, 1.0);
    }
    let away = sceneDistance(uv);
    let ground = scenePosition(uv).xz - vec2<f32>(inputs.centreX, inputs.centreZ);
    let phase = sys.audio2.w;
    let width = max(inputs.reach * 0.02, away * 0.004);
    let x = (length(ground) - phase * inputs.reach) / width;
    let ring = exp(-x * x) * (1.0 - phase) * inputs.ringGlow;
    let mist = 1.0 - exp(-away / inputs.mistMetres);
    return vec4<f32>(mix(scene + inputs.ringColour.rgb * ring, inputs.mistColour.rgb, mist), 1.0);
}
```

A glow at a point in the world that objects in front of it hide (post, reads depth):

```wgsl
/*{
  "DESCRIPTION": "A glow at a point in the world; whatever stands nearer covers it",
  "DEPTH": true,
  "INPUTS": [
    {"NAME": "x", "TYPE": "float", "DEFAULT": 0.0, "MIN": -500.0, "MAX": 500.0},
    {"NAME": "y", "TYPE": "float", "DEFAULT": 2.0, "MIN": -100.0, "MAX": 500.0},
    {"NAME": "z", "TYPE": "float", "DEFAULT": 0.0, "MIN": -500.0, "MAX": 500.0},
    {"NAME": "size", "TYPE": "float", "DEFAULT": 1.5, "MIN": 0.05, "MAX": 50.0},
    {"NAME": "tint", "TYPE": "color", "DEFAULT": [1.0, 0.6, 0.2, 1.0]},
    {"NAME": "strength", "TYPE": "float", "DEFAULT": 3.0, "MIN": 0.0, "MAX": 20.0}
  ]
}*/
fn mainImage(uv: vec2<f32>, fragCoord: vec2<f32>) -> vec4<f32> {
    let scene = textureSampleLevel(inputImage, linearSampler, uv, 0.0).rgb;
    let source = vec3<f32>(inputs.x, inputs.y, inputs.z);
    let along = dot(source - sceneCamera.position, sceneRay(uv));
    if (along <= 0.0) {
        return vec4<f32>(scene, 1.0);
    }
    let near = sceneCamera.position + sceneRay(uv) * along;
    let r = distance(near, source) / inputs.size;
    let halo = exp(-r * r * 3.0) * smoothstep(-inputs.size, inputs.size, sceneDistance(uv) - along);
    let flare = exp(-r * 0.8) * 0.15 * (1.0 - sceneHidden(source, inputs.size));
    return vec4<f32>(scene + inputs.tint.rgb * inputs.strength * (halo + flare), 1.0);
}
```

Rings that run over a model from a point on it, with a sheen that turns with the view (surface; pass `node`):

```wgsl
/*{
  "DESCRIPTION": "Rings run over the model from a point; their crests glow and the sheen turns with the view",
  "INPUTS": [
    {"NAME": "fromX", "TYPE": "float", "DEFAULT": 0.0, "MIN": -50.0, "MAX": 50.0},
    {"NAME": "fromY", "TYPE": "float", "DEFAULT": 0.0, "MIN": -50.0, "MAX": 50.0},
    {"NAME": "fromZ", "TYPE": "float", "DEFAULT": 0.0, "MIN": -50.0, "MAX": 50.0},
    {"NAME": "ringMetres", "TYPE": "float", "DEFAULT": 0.15, "MIN": 0.005, "MAX": 10.0},
    {"NAME": "speed", "TYPE": "float", "DEFAULT": 0.6, "MIN": 0.0, "MAX": 4.0},
    {"NAME": "steepness", "TYPE": "float", "DEFAULT": 0.35, "MIN": 0.0, "MAX": 1.5},
    {"NAME": "sheen", "TYPE": "color", "DEFAULT": [0.25, 0.7, 1.0, 1.0]},
    {"NAME": "glow", "TYPE": "float", "DEFAULT": 0.6, "MIN": 0.0, "MAX": 10.0}
  ]
}*/
fn surface(p: SurfacePoint, base: Surface) -> Surface {
    var s = base;
    let away = p.local - vec3<f32>(inputs.fromX, inputs.fromY, inputs.fromZ);
    let r = max(length(away), 1e-4);
    let phase = 6.2832 * (r / inputs.ringMetres - sys.time * inputs.speed);
    let fine = smoothstep(2.0, 6.0, inputs.ringMetres / max(p.pixel, 1e-6));
    s.normal = surfaceBumpLocal(s.normal, away / r * cos(phase) * inputs.steepness * fine);
    let crest = pow(0.5 + 0.5 * sin(phase), 6.0) * fine;
    let rim = pow(1.0 - clamp(dot(s.normal, p.view), 0.0, 1.0), 3.0);
    s.color = mix(s.color, inputs.sheen.rgb, 0.6 * rim);
    s.roughness = mix(s.roughness, 0.15, 0.7 * crest);
    s.emission += inputs.sheen.rgb * inputs.glow * (crest * 0.3 + rim * 0.4);
    return s;
}
```

`ringMetres`, `speed` and the point suit the model's own size: check them in the preview. Changing `speed` or `ringMetres`
while it plays makes the rings jump; drive `steepness` and `glow` with the music, and leave those two alone.

The sound as an oscilloscope line, equally thick where it is steep (post or late); route `audio.stereo` to `height`, or bind
`tint` to a palette that follows the chord (the scene-authoring skill):

```wgsl
/*{ "DESCRIPTION": "The sound as a line of one thickness",
  "INPUTS": [
    { "NAME": "thickness", "TYPE": "float", "DEFAULT": 3.0, "MIN": 1.0, "MAX": 6.0 },
    { "NAME": "height", "TYPE": "float", "DEFAULT": 0.3, "MIN": 0.0, "MAX": 0.5 },
    { "NAME": "tint", "TYPE": "color", "DEFAULT": [0.4, 1.6, 1.2, 1.0] } ] }*/

fn lineY(x: f32) -> f32 {
    let s = textureSampleLevel(audioWaveform, linearSampler, vec2<f32>(x / sys.passSize.x, 0.5), 0.0).b;
    return sys.passSize.y * (0.5 - clamp(s, -1.0, 1.0) * inputs.height);
}

fn mainImage(uv: vec2<f32>, fragCoord: vec2<f32>) -> vec4<f32> {
    var nearest = 1.0e6;
    var a = vec2<f32>(fragCoord.x - 8.0, lineY(fragCoord.x - 8.0));
    for (var i = 1; i <= 16; i++) {
        let x = fragCoord.x - 8.0 + f32(i);
        let b = vec2<f32>(x, lineY(x));
        let along = clamp(dot(fragCoord - a, b - a) / dot(b - a, b - a), 0.0, 1.0);
        nearest = min(nearest, distance(fragCoord, mix(a, b, along)));
        a = b;
    }
    let radius = 0.5 * inputs.thickness * sys.passSize.y / 1080.0;
    let line = 1.0 - smoothstep(radius - 0.5, radius + 0.5, nearest);
    let scene = textureSampleLevel(inputImage, linearSampler, uv, 0.0).rgb;
    return vec4<f32>(scene + inputs.tint.rgb * line, 1.0);
}
```

## Do not

- Do not leave a surface shader's look to one still: check it moving, and with the music quiet and loud.
- Do not build a set of effects before one of them is proven, in a still and in a short clip.
- Do not write a layer for what a setting already does (a grade, bloom, a vignette): set the setting.
- Do not add a layer whose preview you have not looked at.
- Do not try to get round the limits (a loop counter changed inside, a loop with no number bound): the check refuses it,
  and the limits are there because an endless loop on the GPU freezes the whole computer.
