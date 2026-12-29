# Studio plugin

Studio's own skills for its assistant, loaded with `claude --plugin-dir`. Studio resolves this folder at run time from
where the app is installed (see `src/ai/studio_plugin.hpp`); nothing here names a user or a machine.

| Skill | For | Source of truth |
|---|---|---|
| `scene-authoring` | the engine and art agents | `docs/api/tools.md` (generated), `docs/authoring.md`, `docs/api/README.md` |
| `art-handoff` | the engine and art agents | `docs/api/gltf-export.md`, `src/ai/art_lane.cpp`, `src/ai/agent_roles.cpp` |
| `houdini-authoring` | the art agent, when Houdini can run | `src/ai/houdini_lane.cpp` (the runner and its helpers), Houdini's own help |
| `art-apps` | the art agent, when any art application can run | `src/ai/art_apps.hpp`, `src/ai/agent_roles.cpp` |
| `rigged-models` | the art agent, when Blender can run | `src/ai/art_lane.cpp` (the prelude's rig helpers), `docs/api/gltf-export.md` |
| `tiling-materials` | the art agent, when Blender can run | `src/ai/art_tiles.cpp` (the prelude's helpers), `src/api/material_tools.cpp` |
| `character-performance` | the art agent, when Blender can run | `src/ai/performance_format.cpp`, `src/ai/character_motion/acting.py`, `src/ai/character_lane.cpp` |
| `filmed-takes` | the art agent, when Blender can run | `src/api/footage_tools.cpp`, `src/footage/split.cpp`, `src/ai/character_motion/edits.py` |
| `shader-layers` | the engine agent | `docs/shaders.md`, `src/api/shader_tools.cpp`, `src/shaders/shader_safety.hpp` |
| `audio-analysis` | the engine agent; the orchestrator reads it when a request depends on the music | `src/ai/music_tools.cpp`, `src/music/*.hpp` |
| `audio-visual-direction` | the engine agent; the orchestrator reads it before planning how a scene answers its music | `src/ai/creative_direction_tools.cpp`, `docs/api/README.md` |

The skills condense those pages and point at the tools by name. They never restate a parameter range or a schema: the
tools answer those (`parameter.get`, `tools/list`). When a source page changes, change the skill with it.
