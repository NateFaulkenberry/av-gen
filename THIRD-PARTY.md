# Parts of this repository that belong to others

AV Gen's own license is in [LICENSE](LICENSE). It does not cover the parts below, and limits none of the rights their
licenses give you.

| What | Where | License |
|---|---|---|
| Libraries the build downloads | listed with version and license in [docs/dependencies.md](docs/dependencies.md) | each library's own |
| CPM.cmake | `cmake/CPM.cmake` | MIT, in the file |
| Inter, JetBrains Mono | `src/ui/kit/fonts` | SIL Open Font License 1.1, beside the fonts |
| Lucide icons | `src/ui/kit/fonts` | ISC, beside the font |
| Kenney Nature Kit models | `assets/kenney` | CC0 1.0 |
| Quaternius models and textures | `assets/quaternius` | CC0 1.0, `License_Standard.txt` |
| Alien, UFO and camera models | `assets/imported` | CC0 1.0, `ATTRIBUTION.md` there |
| The method of the beat finder | `src/music/providers/beat_this*.cpp`, written after CPJKU/beat_this | MIT, [cmake/third-party-notices.md](cmake/third-party-notices.md) |

Credits that published work must carry are in [CREDITS.md](CREDITS.md).

A packaged AV Gen carries a longer THIRD-PARTY.md, which the build writes (`cmake/Install.cmake`): these credits and the
full license text of every library inside the program.

AV Gen's own scripts for Blender, and the versions published before the present license, are under the MIT license:
[docs/licences](docs/licences).
