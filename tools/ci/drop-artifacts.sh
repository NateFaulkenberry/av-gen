#!/usr/bin/env bash
# Takes the built programs (bin-release) and the unsigned app (app-unsigned) of one run off GitHub: a public repository
# offers a run's artifacts to every signed-in visitor. The report job of ci.yml runs this at the end of every run.
# They are kept in one case: rerun-unacquired.yml may still run a job again that needs them (every failed or cancelled job
# ran no step, and an attempt is left). That workflow takes them off itself when it decides not to.
#
#   REPO=owner/name RUN_ID=n ATTEMPT=n EVENT=push tools/ci/drop-artifacts.sh      (GH_TOKEN with actions: write)
set -euo pipefail
: "${REPO:?}" "${RUN_ID:?}" "${ATTEMPT:?}" "${EVENT:?}"
if { [ "$EVENT" = push ] || [ "$EVENT" = schedule ]; } && [ "$ATTEMPT" -lt 4 ]; then
    failed="$(gh api "repos/$REPO/actions/runs/$RUN_ID/attempts/$ATTEMPT/jobs?per_page=100" \
        --jq '.jobs[] | select(.conclusion == "failure" or .conclusion == "cancelled") | (.steps | length)')" || failed=""
    if [ -n "$failed" ] && ! grep -qv '^0$' <<< "$failed"; then
        echo "kept for a rerun: every job that failed here ran no step"
        exit 0
    fi
fi
ids="$(gh api "repos/$REPO/actions/runs/$RUN_ID/artifacts?per_page=100" \
    --jq '.artifacts[] | select(.name == "app-unsigned" or .name == "bin-release") | .id')"
status=0
for id in $ids; do
    if gh api -X DELETE "repos/$REPO/actions/artifacts/$id"; then echo "deleted artifact $id"; else status=1; fi
done
[ $status = 0 ] && exit 0
# A pull request from a fork has a token that may not delete; the artifact expires after a day.
if [ "$EVENT" = pull_request ]; then echo "::warning title=Artifact not deleted::it expires after a day"; exit 0; fi
echo "::error title=Artifact not deleted::a built program of this run can still be downloaded, until it expires after a day"
exit 1
