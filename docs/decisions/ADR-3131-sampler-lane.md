# ADR-3131: Substance 3D Sampler on the art lane (S1)

Status: accepted

## Context

A material from a photo or scan of a real surface is what Substance 3D Sampler's Image to Material does. The supervised
probe on 20 December 2026 (128-substance, probes/03, report 2) measured Sampler 6.1.1:

- `--run-script-silent <script>` runs a Python script after start-up and exits; the script has the
  `substance_sampler` API (`create_project`, `create_asset`, `Asset.import_images` with
  `image_to_material_AI_powered` or `_B2M`, `export_material`).
- Under the art sandbox it cannot license or start.
- As a normal launch with ONLY outbound network denied by a sandbox profile, it licenses through Creative Cloud's local
  broker and runs AI-powered Image to Material on its bundled Core ML models in about 4 s (all six maps). It exits
  cleanly.
- With the network open it contacted about 8 CDN and AWS hosts at start-up, opened another AWS connection during the
  AI step and retried a local-network address. The same job took minutes, and Sampler did not exit after the script.

The owner decided: Sampler runs as a normal launch with the network denied, driven only by Studio's fixed script.

## Decision

`sampler.image_to_material {image, name, method: ai|b2m, size}` (ai/sampler_lane) joins the art lane as app `sampler`.

- **One wall.** `sandbox-exec` with `(allow default) (deny network-outbound (remote ip))`: Sampler's own folders,
  preferences, Keychain and the broker's local socket work as in a normal launch; no IP connection leaves it, so
  nothing of the image goes to Adobe.
- **Fixed job.** Studio writes its own script (`job.py`, the same text every time) and the job as a JSON file, named by
  `AVGEN_SAMPLER_JOB`. The script creates a scratch project, imports the one image with the chosen method, waits for
  the computation, exports PNGs and writes a result file. The tool takes structured arguments only; unknown keys are
  refused.
- **Inputs.** The image must be a PNG, JPEG, TIFF or EXR inside the project's `references/` or `art/`. Web images
  arrive through `reference.fetch_image` and stay in `references/web/`.
- **Outputs.**
  - `art/materials/<name>/<name>_baseColor.png`;
  - `_orm.png`, packed from Sampler's AO, roughness and metallic;
  - `_normal.png`: measured against the height map and written OpenGL; taken as DirectX when it cannot be measured;
  - `_height.png` and `_opacity.png` when made;
  - `handoff.json`, and the recipe `art/src/sampler/<name>.recipe.json` (the tool and its arguments).
- **Lifetime.** Started per call in its own process group. The group is killed if Sampler has not exited 20 s after
  the job is done, at the job deadline, or on a show or Stop; what the job wrote is then removed. One job at a time;
  `Never` during a show.
- **Status.** Sampler appears in the availability set (default install), with the art role's text, the
  `sampler-authoring` skill and the art-apps chooser row: a photo or scan of a real surface goes to Sampler.

## Proof

- `tests/integration/test_sampler_lane.cpp`, against a stand-in Sampler (tests/tools/fake_sampler.cpp) launched as the
  real one is:
  - the profile denies only outbound network; the script reads the job from its file; the tool takes no code-like key;
  - end to end: the job as data, the shared names, ORM packed, a DirectX normal measured and written OpenGL, the
    recipe, the art folder exactly those files, no process left;
  - NEGATIVE, under the real sandbox: the job's process cannot connect to a listening localhost port;
  - a Sampler lingering after its job is killed; a job error and a cancel leave nothing;
  - refused before starting: an image outside references/ and art/, a `code` key, a bad method, name or size;
  - on the art lane: offered, role text and skill, off with a reason.
- Hidden `[.substance-sampler]`: the real Sampler makes a 512 px material from a generated image, and no Sampler
  process remains.
