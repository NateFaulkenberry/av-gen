#!/usr/bin/env bash
# Does this commit's app differ from the last one published? Says app=true or app=false in GITHUB_OUTPUT (ADR-3416).
#
#   tools/ci/app-changed.sh      needs GH_TOKEN and GITHUB_REPOSITORY; run in a checkout
#
# Compared with the highest version published, not with the last push: a push may have been skipped, and after a bad version was
# taken back its repair has to go out. tools/ci/not-in-app.txt names what does not count. When in doubt the answer is true.
set -euo pipefail
cd "$(dirname "$0")/../.."
answer() { echo "app-changed: $2"; echo "app=$1" >> "${GITHUB_OUTPUT:-/dev/stdout}"; exit 0; }

tags="$(gh api --paginate "repos/${GITHUB_REPOSITORY:?}/releases?per_page=100" --jq '.[] | select(.draft | not) | .tag_name')" \
    || answer true "the releases could not be read"
last="$(grep -E '^v[0-9]+\.[0-9]+\.[0-9]+$' <<< "$tags" | sort -t. -k1.2,1n -k2,2n -k3,3n | tail -1 || true)"
[[ -n "$last" ]] || answer true "nothing has been published yet"
git fetch -q --depth=1 origin "refs/tags/$last" || answer true "$last could not be fetched"
files="$(git -c core.quotePath=false diff --no-renames --name-only FETCH_HEAD HEAD)" || answer true "$last could not be compared"

counts=""
while IFS= read -r file; do
    [[ -n "$file" ]] || continue
    skip=0
    while IFS= read -r name; do
        case "$name" in '' | '#'*) continue ;; esac
        if [[ "$file" == "$name" || ( "$name" == */ && "$file" == "$name"* ) ]]; then skip=1; break; fi
    done < tools/ci/not-in-app.txt
    [[ $skip == 1 ]] || counts+="$file"$'\n'
done <<< "$files"
[[ -n "$counts" ]] || answer false "nothing in the app has changed since $last"
echo "$counts" | head -20
answer true "the app has changed since $last"
