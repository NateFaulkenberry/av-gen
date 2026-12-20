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
