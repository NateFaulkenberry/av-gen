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

## The loop

1. `shader.check {name, source, stage}`. Static problems come back at once, refused, with `error.details.diagnostics`:
   each has a `line` and `column` in YOUR source. Fix those lines and check again.
2. Otherwise it returns a `job`: `job.wait` for it. A compile error fails the job; `result.shaderCheck.diagnostics` has
   the lines. A passing job has rendered a preview frame of the project with your layer in place: Read the image at
   `outputs[0].path` and judge the look. `result.shaderCheck.estimatedMsAt1080p` is its cost (a live frame has about
   16 ms for everything); over about 25 ms it is refused.
3. Iterate on the source and check again until the preview looks right. Pass `inputs` to preview other input values.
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

## Do not

- Do not write a layer for what a setting already does (a grade, bloom, a vignette): set the setting.
- Do not add a layer whose preview you have not looked at.
- Do not try to get round the limits (a loop counter changed inside, a loop with no number bound): the check refuses it,
  and the limits are there because an endless loop on the GPU freezes the whole computer.
