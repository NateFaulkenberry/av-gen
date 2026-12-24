# Character animation: proof code

Research code, not part of the app. It shows that a performance written as JSON can drive very different characters in headless Blender.

| File | What it does |
|---|---|
| `perform.py` | The shared control skeleton, moving clips onto it, writing the result to a character's own bones, foot planting, measuring |
| `performance.py` | Reads a performance (poses, hands on named places, layered clips, laughs, breath, paths, two-character contact) |
| `edit.py` | Retiming and exaggerating a clip without touching the source |
| `bodies.py` | Which bone plays which part, for each character and clip library |
| `show.py` | Pose strips, films and silhouettes |
| `performances/` | Six working performances |
| `video/` | Video to motion with outside tools, and the scoring against known joints. `ANIMATION_LAB` names the folder that holds the downloads |

`tools/clip_joints.cpp` prints the joints the engine computes for a clip, to compare with Blender's.

Characters, clips, model weights and downloads are never kept in the repository.
