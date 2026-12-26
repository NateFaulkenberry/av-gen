---
name: shader-layers
description: How to write a custom shader layer for an AV Gen project (a full-frame WGSL effect over or behind the scene), check it, see it and add it. Read before reaching past the look, post, grade and environment settings.
---

# Writing a shader layer

Marker: AVGEN-SKILL shader-layers

## Settings first, a shader when they cannot do it

Try the engine's own settings first: `parameter.search` for look/, post/ and grade/ (bloom, exposure, colour grade,
vignette, film grain, chromatic aberration, outlines and the stylised looks) and `environment.set` for the sky, fog and
light. They are tuned, cheap and already react to the music through routes.

Write a shader layer when the look is something no setting makes: a painterly or watercolour treatment, a glow or
pattern of your own design, a distortion, a feedback trail, an effect timed to the beat or shaped by the spectrum. A
layer draws over the whole frame; it cannot change one model's surface.

## Light and patterns, not things

- A layer is for light, mist, liquid, patterns that follow a surface (cracks, veins, rings on the ground), the sky, and a
  treatment of the whole picture.
- A solid thing that stands in the scene (a flower, a creature, a lantern) should be a real model. It then gets the
  scene's light, shadow, haze and occlusion. Drive its size, position and glow with routes. Drawn in a layer it looks
  pasted on.
- Scene depth lets a layer hide behind things. It does not make a flat drawing solid, or give it a shadow or contact with
  the ground.
- A few shared models placed several times can fit a live budget. Measure (`performance.get_stats` before and after)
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
- `inputs.<name>` for each INPUT. Types: float, long, bool, color (vec4), point2D (vec2), event (1 for one frame). Give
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

## Do not

- Do not build a set of effects before one of them is proven, in a still and in a short clip.
- Do not write a layer for what a setting already does (a grade, bloom, a vignette): set the setting.
- Do not add a layer whose preview you have not looked at.
- Do not try to get round the limits (a loop counter changed inside, a loop with no number bound): the check refuses it,
  and the limits are there because an endless loop on the GPU freezes the whole computer.
