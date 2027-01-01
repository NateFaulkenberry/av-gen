# ADR-3490: AV Gen is source-available, under its own license

Status: accepted (2027-01-01)

## Context

AV Gen was published under the MIT license, which lets anyone pass it on or sell it. From here on the code stays public, and
people may build AV Gen and change it for themselves, but not distribute it. No ready-made license says that and also allows
paid shows and client work: PolyForm Strict forbids changes and commercial use, PolyForm Internal Use speaks only of a
company's internal business.

## Decision

- `LICENSE` is the AV Gen Source-Available License. The app carries it, and the double-click installer shows it
  (`tools/ci/pkg/licence_page.py` draws its headings and lists and changes no word).
- It is a license and nothing else: no key, account, activation or check is in the program, and none follows from it.
- Versions published before it stay MIT: `docs/licences/earlier-versions-MIT.txt`. Section 8 names
  the last one.
- Scripts that run inside Blender stay MIT: `docs/licences/blender-scripts-MIT.txt`. Blender asks that published scripts which
  use its Python interface have a license compatible with its own.
- Parts by others keep their licenses (`THIRD-PARTY.md`, `docs/dependencies.md`). Their notices in a package are unchanged.
- The two MIT texts are in `docs/licences` and not in the main folder, where GitHub would show them as AV Gen's license.
- Code from outside is not accepted for now (`CONTRIBUTING.md`).

## Consequences

- AV Gen must not be called open source. "Source-available" is the word.
- New third-party code or assets need a license that allows both publishing here and passing on in the app.
- A new script for Blender is MIT without being listed: the rule is that it imports `bpy`.
