#!/bin/bash
# A filmed take -> body motion as a .bvh. Processor only, network off. Needs tools/film_motion/install.sh first.
#   tools/film_motion/film_to_motion.sh <install folder> <take, video> <motion.bvh>
# One person, whole body in frame, camera still. The pictures it works on are deleted when it ends, however it ends. It does not read fingers or the face.
set -euo pipefail
H=$(cd "$(dirname "$0")" && pwd -P); D=$(cd "${1:?install folder}" && pwd -P); V=${2:?take}; O=${3:?motion.bvh}
[ -f "$D/INSTALLED" ] || { echo "Not installed in $D: run $H/install.sh first."; exit 2; }; [ -f "$V" ] || { echo "No such take: $V"; exit 2; }
umask 077; T=$(mktemp -d "$D/.take.XXXXXX"); trap 'rm -rf "$T"' EXIT; export WARP_CACHE_PATH="$D/.warp" HF_HUB_OFFLINE=1
off() { sandbox-exec -p '(version 1)(allow default)(deny network*)' "$@"; }
mkdir "$T/frames"; ffmpeg -loglevel error -i "$V" -an -r 30 -pix_fmt yuv420p -c:v libx264 -crf 10 "$T/take.mp4"; ffmpeg -loglevel error -i "$T/take.mp4" "$T/frames/%06d.png"
off "$D/people" "$T/frames" "$T/people.json"
off "$D/env/bin/python" "$H/read_take.py" "$D/weights" "$D/body" "$T/take.mp4" "$T/people.json" "$T/joints.npz"
"$D/env/bin/python" "$H/to_bvh.py" "$T/joints.npz" "$T/motion.bvh"; mv "$T/motion.bvh" "$O"; echo "DONE $O"
