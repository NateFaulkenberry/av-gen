#!/usr/bin/env bash
# Regression test for tools/link-generated-scenes.sh exiting 141 (SIGPIPE) when `git worktree list` output is long
# (many worktrees): the primary-checkout lookup closed the pipe early under `set -o pipefail`.
# A fake `git` prints 400 KB of worktree list, far past the pipe buffer. Usage: tools/link-generated-scenes-selftest.sh
set -uo pipefail
here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
tmp="$(mktemp -d)"; trap 'rm -rf "$tmp"' EXIT
mkdir -p "$tmp/bin" "$tmp/primary"
cat > "$tmp/bin/git" <<EOF
#!/usr/bin/env bash
if [[ "\$*" == *"worktree list"* ]]; then
    echo "worktree $tmp/primary"; echo "HEAD 0"; echo "branch refs/heads/main"; echo
    for i in \$(seq 1 4000); do echo "worktree /nonexistent/worktree-\$i"; echo "HEAD 0000000000000000000000000000000000000000"; echo "branch refs/heads/b\$i"; echo; done
else exit 0; fi
EOF
chmod +x "$tmp/bin/git"
out="$(PATH="$tmp/bin:$PATH" AVGEN_GENERATED_CACHE="$tmp/cache" bash "$here/link-generated-scenes.sh" --self-check 2>&1)"; rc=$?
if [[ $rc -ne 0 ]]; then echo "FAIL: link-generated-scenes.sh exited $rc on a long worktree list"; echo "$out"; exit 1; fi
[[ "$out" == *"absent in the primary checkout"* ]] || { echo "FAIL: unexpected output: $out"; exit 1; }
echo "PASS: link-generated-scenes.sh survives a long worktree list"
