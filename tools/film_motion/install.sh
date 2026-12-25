#!/bin/bash
# Installs the optional reader of filmed takes (GEM-X) OUTSIDE this repository, after showing its licences. ADR-3288.
#   tools/film_motion/install.sh <folder>
# A person types "I agree". An agent does not agree for anyone: AVGEN_FILM_MOTION_LICENCES=agreed is for a person who has read licences.txt and said yes.
# Safe to run again: what is there and whole is kept. To remove it, delete the folder.
# Studio runs it too (Settings, "Filmed takes"), with AVGEN_FILM_MOTION_APP=1 after a person agreed there: then it needs no ffmpeg and no compiler
# (Studio decodes and finds the person itself), says where it is in lines that start with "@@ ", and stops when Studio goes.
set -euo pipefail
APP=${AVGEN_FILM_MOTION_APP:-}
if [ -n "$APP" ]; then exec 3<&0; ( cat <&3 >/dev/null; kill -TERM 0 ) & fi
H=$(cd "$(dirname "$0")" && pwd -P); R=$(cd "$H/../.." && pwd -P); D=${1:?usage: install.sh <folder outside the repository>}
[ "$(uname)" = Darwin ] || { echo "This needs a Mac: the person finder is Apple's."; exit 2; }
for t in uv git curl shasum $([ -n "$APP" ] || echo swiftc ffmpeg); do command -v $t >/dev/null || { echo "Missing: $t"; exit 2; }; done
case "$D" in /*) ;; *) D=$PWD/$D ;; esac
near=$D; while [ ! -d "$near" ]; do near=$(dirname "$near"); done; real=$(cd "$near" && pwd -P)
top=$(git -C "$real" rev-parse --show-toplevel 2>/dev/null || true)
case "$real/" in "$R"/*|*.app/*) top=$R ;; esac
[ -z "$top" ] || { echo "Choose a folder outside any repository and outside the app: $D"; exit 2; }
cat "$H/licences.txt"; echo; echo "Folder: $D"
sam=$(mktemp); trap 'rm -f "$sam"; [ -z "$APP" ] || kill $! 2>/dev/null || true' EXIT # Meta may change its licence: the summary above is of one version of it
curl -fsL -o "$sam" https://raw.githubusercontent.com/facebookresearch/sam-3d-body/main/LICENSE || { echo "Meta's licence could not be read, so nothing was installed. Try again."; exit 4; }
if [ "$(shasum -a 256 "$sam" | cut -d' ' -f1)" != b3a5a0e2d973ab80e6610ccf1cffc40756050d0ace3cd4fec879b3ec290b2e9b ]; then
  [ -z "$APP" ] || { echo "Meta's licence has changed since the summary you read was written, so nothing was installed. AV Gen has to be updated first."; exit 5; }
  echo; echo "META'S LICENCE HAS CHANGED since the summary above was written. This is what it says now:"; echo; cat "$sam"; AVGEN_FILM_MOTION_LICENCES= # a yes to the old text is not a yes to this one
fi
if [ "${AVGEN_FILM_MOTION_LICENCES:-}" != agreed ]; then
  [ -t 0 ] || { echo "Nothing was installed: a person has to read this and agree, in a terminal."; exit 3; }
  read -r -p 'Type "I agree" to download and install: ' a; [ "$a" = "I agree" ] || { echo "Nothing was installed."; exit 3; }
fi
mkdir -p "$D/licences" "$D/weights" "$D/body"; export UV_CACHE_DIR="$D/.uv-cache" UV_PYTHON_INSTALL_DIR="$D/python" UV_PYTHON_PREFERENCE=only-managed WARP_CACHE_PATH="$D/.warp" # all of it in this folder
get() { # <sha256> <file> <url>
  if [ -f "$2" ] && [ "$(shasum -a 256 "$2" | cut -d' ' -f1)" = "$1" ]; then return; fi
  if [ -n "$APP" ]; then echo "@@ downloading $(basename "$2")"; bar=-sS; else echo "getting $(basename "$2")"; bar=--progress-bar; fi
  curl -fL --retry 3 $bar -o "$2.part" "$3"
  [ "$(shasum -a 256 "$2.part" | cut -d' ' -f1)" = "$1" ] || { rm -f "$2.part"; echo "$(basename "$2") is not the file that was checked; stopped."; exit 4; }
  mv "$2.part" "$2"
}
C=4aef1452e5df171deff4f293c08e643eb450981e
[ -z "$APP" ] || echo "@@ downloading GEM-X"
if [ "$(git -C "$D/GEM-X" rev-parse HEAD 2>/dev/null || true)" != $C ]; then
  rm -rf "$D/GEM-X"; git init -q "$D/GEM-X"; git -C "$D/GEM-X" fetch -q --depth 1 https://github.com/NVlabs/GEM-X.git $C; git -C "$D/GEM-X" checkout -q FETCH_HEAD
fi
cp "$D/GEM-X/LICENSE" "$D/licences/GEM-X-Apache-2.0.txt"; cp "$D/GEM-X/ATTRIBUTIONS.md" "$D/licences/GEM-X-ATTRIBUTIONS.md"; cp "$D"/GEM-X/LICENSES/* "$D/licences/"; cp "$sam" "$D/licences/SAM-License.txt"; chmod 644 "$D/licences/SAM-License.txt"; cp "$H/licences.txt" "$D/licences/READ-FIRST.txt"
W=https://huggingface.co/nvidia/GEM-X/resolve/b111f2dcf3ebcf57965fd53499cb645dfa5ba25c
get d1a7d615ab8eff4de143b1456f46dabf232f54daf0fcf9a70442bb6f637a9e95 "$D/licences/weights-LICENSE.txt" $W/LICENSE
get bf7350079fd0682d0c63c7beb6bd546b2782002a8bd713a8b14da5a16c1052a7 "$D/licences/weights-model-card.md" $W/README.md
get 796a306aca61e0c928888a23d74996740795bfa7cd1735bdc184d1e5274a02d7 "$D/weights/body_video_native77.yaml" $W/body_video_native77.yaml
get b7719b634e0fc1f001005605d117d77448c8d4a110923149df58529c68112ed6 "$D/weights/motion_stats_raw.npz" $W/motion_stats_raw.npz
get c7790f4587e518bcea40cb8281c9be2233d37f6caa668835462542760dcf82aa "$D/weights/motion_native77_e774_s292175.ckpt" $W/motion_native77_e774_s292175.ckpt
get e244d27f2834eb6382c5f6b9cbf2a38681b685514a1b2e86f8f3d2592d614959 "$D/weights/body_s240000.ckpt" $W/body_s240000.ckpt
get 8e3eec71dbd6bb745eba8c6debe3e4b97bcfd1d01f300099f2eedf50b9a80c8e "$D/weights/vitpose.pth" $W/vitpose.pth
B=https://huggingface.co/nvidia/SOMA-X/resolve/v0.3.3
get d1a7d615ab8eff4de143b1456f46dabf232f54daf0fcf9a70442bb6f637a9e95 "$D/licences/SOMA-X-Apache-2.0.txt" $B/LICENSE
get 5829af4a5333abdba5ad449360b868faacee99d395971e62f35c0e7169432b63 "$D/body/SOMA_neutral.npz" $B/SOMA_neutral.npz
get 9853e19ab51625ffaa7d9e7ccf0e443272c2740837604e6bacd66604e8edf509 "$D/body/SOMA_procedural_transforms.json" $B/SOMA_procedural_transforms.json
get a952cb7bdf4ccd801e355d53122d395b985b69d0d9181439edad5081bb171856 "$D/body/SOMA_template_rig.usda" $B/SOMA_template_rig.usda
get 411d061a651051a7a4ec941543495d35eac21e5a7a69c8ce042b89cd12772a43 "$D/body/correctives_model.pt" $B/correctives_model.pt
# The licence of the weights is a web page: keep it as it stands today. If it cannot be read, say so and go on; the model card names it.
curl -fsL -A "Mozilla/5.0" -o "$D/licences/NVIDIA-Open-Model-License.html" https://www.nvidia.com/en-us/agreements/enterprise-software/nvidia-open-model-license/ || echo "Could not save NVIDIA's licence page: read it at https://www.nvidia.com/en-us/agreements/enterprise-software/nvidia-open-model-license/"
echo "${APP:+@@ }installing the Python packages"
[ -x "$D/env/bin/python" ] || uv venv -q "$D/env" --python 3.12
uv pip install -q --python "$D/env/bin/python" -r "$H/packages.txt"; uv pip install -q --python "$D/env/bin/python" --no-deps "$D/GEM-X"
[ -n "$APP" ] || swiftc -O -o "$D/people" "$H/people.swift"
date -u +"agreed and installed %Y-%m-%dT%H:%MZ" > "$D/INSTALLED"; echo "Done. Next: $H/film_to_motion.sh $D <take.mp4> <motion.bvh>"
