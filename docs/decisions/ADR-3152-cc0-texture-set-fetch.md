# ADR-3152: reference.fetch_texture_set: a CC0 texture set from Poly Haven or ambientCG, the art agent's third choice

Status: accepted

## Context

When the person's material library (ADR-3151) and a procedural Designer graph do not give a surface (a moss, a forest
floor), a CC0 scan is better than stitching one in Blender. The owner approved fetching CC0 sets from Poly Haven and
ambientCG only. `reference.fetch_image` saves one picture to `references/web/`; `reference.fetch_file` keeps models and
animation files. A texture set is several images, from one `.zip` (ambientCG) or one file each (Poly Haven's files API), kept
together, with their map roles worked out.

## Decision

A new tool, not an extension of `reference.fetch_file`: that tool's pruning, its licence fields and its destination are
for models, and a texture set needs its own destination, an images-only filter and a map report.

- **Where from.** `WebFetchPolicy::allowedHosts` (empty: any, as before) is checked with the URL's other rules on every
  hop of every redirect. The tool uses `polyhaven.com`, `dl.polyhaven.org` and `ambientcg.com`, exact names (a look-alike or
  `www.` is refused); a session policy that names hosts (a test's server) replaces the list. A redirect to any other host is
  refused ("redirect"), https only, public addresses only, at most 5 redirects, no credentials. ambientCG's links are
  `https://ambientcg.com/get?file=<Name>_2K-PNG.zip`; Poly Haven's files are on `dl.polyhaven.org` (its API is read with web
  fetch, never by this tool). If ambientCG ever serves a download from another host, the fetch is refused with the host named
  and the list is the one place to change.
- **What.** `urls` (one `.zip`, or 1 to 12 image files; a `.zip` is fetched alone), `licence` (as the agent states it, kept
  verbatim; required), `pageUrl`, `name`, `purpose`. Only PNG, JPEG and EXR are kept, decided by the bytes as well as the
  extension, with a PNG or JPEG's header inside what the engine decodes. Everything else in a zip (models, videos, text,
  scripts, an image that is not one) is deleted and listed in `dropped` with a reason. The archive guard is the attachment
  one: no path out of the folder, no links, entry and size limits (600 MB unpacked, 200 MB a file, 200 entries).
- **Size.** `maxTextureSetBytes`, 200 MB for the whole set across all its files, streamed and cut off past it. A 4K PNG set
  is 60 to 150 MB; an 8K one is more than the engine can use (ground maps are 2048 or less), and the error tells the agent to
  ask for 1K, 2K or 4K.
- **Result.** `references/textures/<name>/` and `references/textures/<name>.source.json` (URLs, final URLs, site, licence,
  page, date, sizes, sha256s, kept and dropped, maps, normal convention, the card's image). A name taken gets -2, -3. Create's
  Results shows the set as one card (its colour map, the site as source), as fetched references are.
- **Maps.** `classifyTextureMap` reads the suffix (Color, albedo, diff, NormalGL/nor_gl, NormalDX/nor_dx, Roughness/rough,
  AmbientOcclusion/ao, Displacement/disp/height, Metalness/metal, arm/orm, opacity, emission) and the result maps them to AV
  Gen's slots: `baseColor`, `normal`, `orm` (Poly Haven's ARM is occlusion, roughness, metalness: AV Gen's orm; separate files
  are listed as `ormFrom` to be packed), `height`. AV Gen reads OpenGL (Y+) normals: an OpenGL file is chosen when a set has
  both, and a DirectX-only set is flagged (`flipGreen`) with how to convert it (invert the green channel). Nothing is converted
  by the tool. An EXR pick is warned about: material maps read PNG or JPEG.
- **Permission.** `write` and `network`, as `reference.fetch_image`: refused without the session's network permission.
- **Order.** The art agent's role and skills say: library first, a graph second, this tool only when neither fits, Blender
  last; and to give the set's height map to `material.set_textures` with a `heightDepth`.

## Consequences

- The three hosts are a list in one header; adding a site is a code change and a decision.
- No real download is made by any test: a local HTTPS server stands in, under an injected policy.
