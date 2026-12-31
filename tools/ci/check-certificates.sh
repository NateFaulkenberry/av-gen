#!/bin/bash
# Can the certificates in the secrets sign? Asked before anything is signed, and for both, so that one run names every fault.
#
#   tools/ci/check-certificates.sh application [installer]
#
# Needs the MACOS_APPLICATION_* and MACOS_CODESIGN_IDENTITY, or MACOS_INSTALLER_*, that sign-app.sh and sign-pkg.sh need. Each certificate
# goes into a keychain of its own, which is deleted again. Nothing here prints a secret; keep it free of `set -x`.
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd -P)"
source "$HERE/signing-keychain.sh"
[ $# -gt 0 ] || { echo "usage: check-certificates.sh application [installer]" >&2; exit 2; }

one() ( # a shell of its own: its keychain goes when it ends, and its failure ends only this one
    set -euo pipefail
    WORK="$(mktemp -d "${RUNNER_TEMP:-${TMPDIR:-/tmp}}/avgen-certificate.XXXXXX")"
    KEYCHAIN="$WORK/signing.keychain-db"
    kind=$1
    die() {
        echo "::error title=CERTIFICATE NOT USABLE ($kind)::$*"
        [ -z "${GITHUB_STEP_SUMMARY:-}" ] || echo "### NOTHING was signed: the $kind certificate cannot be used. $*" >> "$GITHUB_STEP_SUMMARY"
        exit 1
    }
    trap 'security delete-keychain "$KEYCHAIN" >/dev/null 2>&1 || true; rm -rf "${WORK:?}"' EXIT
    open_signing_keychain "$1"
    echo "check-certificates: the $1 certificate can sign"
)

bad=0
for kind in "$@"; do
    case "$kind" in application | installer) ;; *) echo "unknown: $kind" >&2; exit 2 ;; esac
    set +e; one "$kind"; [ $? = 0 ] || bad=1; set -e
done
exit $bad
