# ADR-3102: reference.fetch_image brings one image from the web into the project, behind a strict network guard

Status: accepted

## Context

The owner wants to "be able to ultimately fetch an image from the web -> use that potentially for 3d sampler to create
materials etc". Studio's agents can already find pages with Claude Code's WebSearch and WebFetch, but neither puts an
image file in the project: WebFetch hands the model text. The orchestrator, the engine agent and the art agent should
all be able to save a reference photo (a material, a surface, a look) into the project, with a note of where it came
from, so a later Substance Sampler step (or a person) can work from it.

A tool that fetches a URL an agent chose is a server-side request forgery risk: the URL (or a redirect, or a DNS answer)
can point at the machine itself, the local network, or a cloud metadata address. It is also a way to put arbitrary bytes
on disk. So security is most of this decision.

## Decision

### The tool

`reference.fetch_image {url, name?, purpose?}` saves `<project>/references/web/<name>.<png|jpg|hdr>` and
`<name>.source.json` beside it: `url`, `finalUrl` (after redirects), `redirects`, `fetchedAt` (UTC), `contentType` (the
server's word, recorded only), `bytes`, `sha256`, `container` (from the bytes), `width`, `height`, `purpose`.

- It is a CPU job (the `fetch` kind, `api/cpu_jobs.hpp`): it answers `{job}` at once and `job.wait` gives `{path,
  relativePath, source, bytes, width, height, container, sha256, url, finalUrl, summary}`. A fetch can take seconds; on
  the host thread it would freeze Studio. It can be cancelled.
- It needs a project folder. A project that was never saved is refused with "save the project first". The folder is
  checked through the session's path policy for writing before the job starts.
- Not undoable, like a render's output: the files are beside the document, never in it (`mutatesProject: false`).
- Its live tier is Never: a fetch competes with the live frame.

### Who may call it

A new session permission, `network`, off by default. A tool that names it in its annotations is refused in a session
without it, with "start the session with --allow-network".

- Studio's assistant session (`studioSessionOptions`) has it, so all three roles can fetch. The orchestrator and the
  engine agent may call every tool already; `roleMayCall` adds `reference.fetch_image` to the art agent's short list of
  writes (it is the role that looks at references most).
- The engine API (`avgen serve`, `avgen mcp`, `avgen call`) offers it only with `--allow-network`, so a script or an
  outside MCP client never reaches the web unless whoever started it said so.
- MCP's `openWorldHint` is true for a tool with the `network` permission (only this one), false for every other.

### What it says to the agents

The orchestrator's text and the engine and art agents' web-research paragraph say: to keep an image as a reference (a
photo of a material, a surface or a look to work from, or later something to sample from), save it with
`reference.fetch_image` and the image file's own https URL; it lands in references/web/ beside a note that keeps where it
came from; say the source when you use it; fetch only what the request needs. No UI changes and no hint text.

### The network guard (`assets/web_fetch.cpp`)

- **System networking only.** The system libcurl (macOS ships it; SecureTransport for TLS), linked like libarchive. No
  new third-party code, nothing downloaded or installed. Other platforms use a system libcurl if CMake finds one; a
  build without it answers "this build of AV Gen cannot fetch from the web".
- **https only.** `CURLOPT_PROTOCOLS_STR` and `CURLOPT_REDIR_PROTOCOLS_STR` are `https`, and the URL's scheme is checked
  before anything happens: `http:`, `file:`, `data:`, `ftp:`, `javascript:` and every custom scheme are refused. Plain
  http is not allowed at all: an image's bytes can be altered on the way, and the hosts worth fetching from all serve
  https. Certificates are verified (peer and host).
- **No credentials.** A URL with a user name, password or login options is refused. No cookie engine is ever turned on, and each hop
  is a fresh transfer with nothing shared, so a `Set-Cookie` on a redirect is not sent back, `.netrc` is ignored, HTTP auth is none, and no proxy is used
  (`CURLOPT_PROXY ""`, `NOPROXY "*"`) whatever the environment says, so there is no proxy auth either. Nothing reads the
  Keychain. The User-Agent is `AVGen-ReferenceFetch/1`: no person, machine or project in it, and no Referer.
- **Only public addresses (SSRF).** Refused: IPv4 0/8, 10/8, 100.64/10 (CGNAT), 127/8, 169.254/16 (link-local, with the
  metadata address 169.254.169.254), 172.16/12, 192.0.0/24, 192.0.2/24, 192.88.99/24, 192.168/16, 198.18/15,
  198.51.100/24, 203.0.113/24, 224/4 (multicast), 240/4 and the broadcast address; IPv6 `::`, `::1`, the v4-mapped and
  v4-compatible forms, NAT64 64:ff9b::/96 and 2002::/16 (6to4) by the IPv4 address inside them, 64:ff9b:1::/48, 100::/64,
  2001::/23 (Teredo among them), 2001:db8::/32, fc00::/7 (ULA), fe80::/10, fec0::/10 and ff00::/8.
  - An IP-literal host is refused before the fetch starts (curl's URL parser normalises `2130706433` and `0x7f.1` to
    127.0.0.1 first, so the odd spellings are caught).
  - **Every connection is checked where it is made.** `CURLOPT_OPENSOCKETFUNCTION` sees the exact address curl is about
    to connect to, after DNS, for every address it tries and every hop, and refuses a blocked one before a socket
    exists. The check and the connection use the same address, so DNS rebinding (a name that answers a public address to
    a first lookup and 127.0.0.1 to the next) has no second lookup to win. If any address curl tries is blocked, the
    fetch is refused, even if another would have worked. After the transfer the address it used
    (`CURLINFO_PRIMARY_IP`) is classified again.
  - **Redirects are followed here, not by curl.** At most 5; each Location is checked as a new URL (scheme,
    credentials, IP literal) and its connection by the socket check. A redirect off https (to `http:`, `file:` or
    anything else) is a downgrade and is refused.
- **Size and time.** At most 25 MB: the declared length is checked (`CURLOPT_MAXFILESIZE_LARGE`) and the streamed body is
  counted and the transfer aborted past it, so a server that lies or sends no length cannot fill the disk or memory.
  25 MB is several times a large JPEG or PNG photo and a 4K HDR. 10 s to connect, 60 s for the whole fetch with its
  redirects.

### What is kept

- **Image only, by the bytes.** The magic bytes decide (`assets::sniffImageContainer`), never the Content-Type or the
  URL's extension. Accepted: PNG, JPEG and Radiance HDR, the formats the engine's own loader (stb) decodes from memory.
  Refused by name: WebP, TIFF, GIF, BMP, EXR, PSD, PDF, ZIP, HTML/XML, and SVG with its own reason (markup that can
  carry scripts and links, not pixels). WebP and TIFF are common on the web; converting them through ImageIO is a
  possible follow-up, not done here, so the agent is told to find a PNG or JPEG.
- **Decompression bombs.** The header's pixel size is read first (stb's info call, no pixels decoded): at most 16,384 a
  side and 67 million pixels (8192 x 8192), 33 million for HDR (8192 x 4096). Then the image is decoded once with the
  engine's loader (`assets::loadImageFromMemory`), so a file that would not load is never saved. Nothing is executed or
  unpacked.
- **Names.** `name` is one plain name: letters, digits, spaces and `- _ ( ) .`, at most 80 characters, no separators, no
  NUL, not starting with a dot, not dots only; a typed image extension is dropped (the bytes decide it). Without a name,
  the URL's last path segment is cleaned the same way (or `image`). The two files are reserved together with
  `O_CREAT|O_EXCL|O_NOFOLLOW`: a name already taken (by either file, or by a link) gets `-2`, `-3`; nothing is
  overwritten and nothing is written through a link. The bytes then go in by an atomic write.

### Tests never touch the internet

`tests/tools/fetch_test_server.py` is a local HTTPS server on 127.0.0.1 with a certificate `/usr/bin/openssl` makes for
the run. The tests that fetch from it set `SessionOptions::webFetchPolicy` to a policy with `allowLoopback` (only
loopback; private, metadata and the rest stay refused) and the run's certificate as an extra CA. The policy's
`pinnedNames` (`CURLOPT_RESOLVE`) lets a test make a name answer a chosen address, which is how rebinding and "a redirect
to a name that is private" are proved. Nothing under `src/` sets `webFetchPolicy` (a hygiene test greps for it), so the
product always fetches under the default policy, which cannot reach this machine; a test proves that the default policy
refuses `localhost`, `127.0.0.1` and `[::1]` and that the server saw no request.

### Save As

`project.save_as` already copies the whole `references/` tree (ADR-3091 amendment), so the fetched images and their
source notes go with a copy of the project; a test here holds that for `references/web/`.

### Inspect

Inspect's references list already walks `references/` and its subfolders, so the fetched images (and their
`.source.json` notes) show there. No UI change, so there is no UI E2E for this.

## Consequences

- An agent can put a reference image in the project and the project keeps where it came from.
- Studio's sessions can now reach the public web through one tool. They could already read the web through Claude Code;
  the new thing is bytes on disk, which the guard above limits to a checked image in one folder.
- WebP, TIFF and EXR from the web are refused for now.

## Amendment (2026-12-20): reference.fetch_file, models and animation files from the web

The owner (20 December, for the Enchanted Forest project): the art agent authors missing clips in Blender, "give it web
fetch too to look for clips". Motion capture and CC0 animation packs are files, not images, so a second tool brings them
in under the same guard.

### A sibling tool, not a wider fetch_image

`reference.fetch_file {url, licence, pageUrl?, licenceUrl?, licenceText?, name?, purpose?}`. A sibling rather than
`fetch_image` with more formats, because what makes each safe differs: an image is accepted when the engine's own loader
decodes it within pixel caps, a model or animation when its structure checks out for Blender's importers, and a licence
must be stated for the second and not the first. One tool would need per-format branches in its arguments, its caps, its
errors and its note; two tools keep each contract short and keep `fetch_image`'s answers exactly as they were. Both share
`assets/web_fetch` (https only, the socket-level SSRF check, redirects checked hop by hop, no credentials or cookies, no
proxy), the `network` session permission, the CPU-job shape, the name rules and the exclusive reservation.

### What is kept

The format comes from the bytes (`modelFileFormat`), never the name or the Content-Type:

- **GLB**: glTF 2.0 magic and version, the declared length equal to the size, a JSON first chunk inside the file that
  parses and says version 2, and every buffer and image inside the file (`data:` or the binary chunk). A GLB pointing at
  another file is refused: it would be missing, and its path is never followed.
- **FBX**: the binary header and version 7100 or later (what Blender imports). An ASCII FBX is refused by name (Blender
  does not import it), as are older versions.
- **BVH**: `HIERARCHY` first (after a BOM and white space), `ROOT`, `MOTION` and `Frames:` present, printable ASCII and
  white space only.
- **ZIP**: unpacked with `assets::unpackArchive` (ADR-3088: zip-slip, absolute paths and drive letters refuse the whole
  archive; links and special files skipped; no executable bit; written through no link; unpacked beside and moved into
  place only when whole) with tighter limits: 500 MB in all, 200 MB a file, 2,000 entries, 16 folders deep, the 200x
  ratio guard. Then only `.glb`, `.fbx` and `.bvh` files whose bytes pass the checks above, `.png`/`.jpg` textures and
  `.txt`/`.md` text are kept; everything else (scripts, executables, a `.glb` that is not one) is removed and listed. A
  zip with no model or animation left is refused and nothing stays. `.gltf` with outside files and other archive formats
  are not taken.
- Refused with a reason: a web page, an image (pointing at `reference.fetch_image`), a PDF, a `.gltf`, an empty zip.

Downloaded files are untrusted and nothing runs them: they are opened only by Blender inside the art sandbox (no network,
writes only `art/`) and by AV Gen's glTF importer.

### Size

At most 100 MB (`WebFetchPolicy::maxFileBytes`; the image cap stays 25 MB), declared or streamed, as for images. Single
BVH takes are kilobytes to a few megabytes; a character FBX with embedded textures or a CC0 mocap pack zip runs to tens of
megabytes. 100 MB covers those with room and still bounds memory (the body is held in memory) and disk.

### The note

`<name>.source.json` (or beside `references/web/<name>/` for a zip): `url`, `finalUrl`, `redirects`, `pageUrl`, `licence`
(required, the agent's statement of what the page says, at most 200 characters), `licenceUrl`, `licenceText` (the
licence's words as found, kept up to 20,000 characters, `licenceTextTruncated` when cut), `fetchedAt`, `contentType`,
`bytes`, `sha256`, `format`, `purpose`, and for a zip `files` and `skipped`.

### What the agents are told

Every role's web paragraph (and the orchestrator's) adds: to bring in a model or animation file to adapt, use
`reference.fetch_file` with the file's own https URL, the page and the licence; prefer CC0 or public-domain sources,
never a site that needs a sign-in, never a paid store. The art agent may call it (`roleMayCall`). The rigged-models skill
names sources (the CMU motion-capture database, CC0 packs that say so), forbids signing in anywhere, paid stores, Mixamo
(an Adobe sign-in) and Substance 3D Assets, requires a stated licence, and gives the retarget recipe (ADR-3140).

### Tests

All against the local HTTPS server (now also serving zips it builds: a good pack, `../evil.bvh`, `/tmp/evil.bvh`, text
only). Saved BVH, GLB and FBX with every note field; a taken name; a long licence text cut; ten refusals by format with
nothing saved; http, file, ftp, private, metadata, ULA and credential URLs, path names (`../`, `/`, `\`, dot names) and a
missing, empty or overlong licence, all refused before any request; a redirect to a private address and the release
policy refused; past the cap declared and streamed (a 2 MB test cap; the release caps asserted); the zip kept only its
BVH, text and texture, dropped a script, an executable and a fake GLB, left no executable bit, refused zip-slip and an
absolute entry with nothing written anywhere, refused a zip with no model, and left no temporary archive; every role may
call it, it is a network tool, and a session without the permission is refused.

## Amendment (2026-12-20): a fetched image is a result card, and a board puts several on one picture

Create's Results rail now lists the project's reference pictures beside the renders and the agents' previews, so the person
can open one and put a note on it like any result.

- **Which files.** Each PNG or JPEG under `references/web/` (a fetched image) and `references/boards/` (a board) is one
  card. The card reads the picture's `<name>.source.json`: its `fetchedAt` places it in the iteration it was made during
  (else under Other results), and the host of `finalUrl` (else `url`) is shown on the card, with the whole address in
  the tooltip and the viewer's caption ("Reference from img.example.org"). A board's card says "Board of N". A badge
  "Reference" on the thumbnail tells it from a render. A picture with no note is still a card, without a source.
- **Why the disk, not the delegation record.** `reference.fetch_image` is an engine session call, not an art-lane call, so
  no `produced` list names its file; the folders are the source of truth. They are read at most once a second. Each
  card's id is `ref:<path from the project>`, so a note pinned on it stays with the file and nothing is listed twice.
- **`reference.board {images, name?, title?, columns?}`** (a CPU job, the art agent and the others may call it) puts 2 to 16
  images already under `references/` on one contact sheet of 256 px tiles, `references/boards/<name>.png`, with
  `<name>.source.json` (`board: true`, the title and each member's path and source address). It sits under
  `references/`, not `art/preview/`, because a board is reference material the project keeps and carries through Save As,
  not the art agent's own work; the art lane's folder is for what Blender, Houdini and Designer produce. A name already
  taken gets `-2`, `-3`.

ADR-2420's `preview/` rule is unchanged: Designer's render now writes `art/preview/<name>_designer.png` (the material on a
lit plane and each map, `assets/contact_sheet.hpp`), and a Blender script calls the prelude's `avgen_preview(name,
target, turntable)`, a Workbench render of the scene, an object or eight views around it, so both arrive as `produced`
files and become cards in their iteration.
