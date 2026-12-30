# Sourced by sign-app.sh, sign-pkg.sh and check-certificates.sh, which set WORK, KEYCHAIN and die().
# Puts one certificate into a keychain made for this run and says why when it cannot sign. Prints nothing from a secret, and stays free
# of `set -x`.

open_signing_keychain() { # application|installer
    local p12 password tool PASSWORD why
    if [ "$1" = application ]; then
        p12=MACOS_APPLICATION_P12 password=MACOS_APPLICATION_P12_PASSWORD tool=codesign
    else
        p12=MACOS_INSTALLER_P12 password=MACOS_INSTALLER_P12_PASSWORD tool=productsign
    fi
    PASSWORD="$(openssl rand -base64 24)"
    security create-keychain -p "$PASSWORD" "$KEYCHAIN"
    security set-keychain-settings -lut 3600 "$KEYCHAIN"
    security unlock-keychain -p "$PASSWORD" "$KEYCHAIN"
    printf '%s' "${!p12}" | base64 --decode > "$WORK/$1.p12" 2>/dev/null && [ -s "$WORK/$1.p12" ] || { rm -f "${WORK:?}/$1.p12"; die "$p12 is not base64"; }
    security import "$WORK/$1.p12" -k "$KEYCHAIN" -P "${!password}" -T "/usr/bin/$tool" >/dev/null 2>&1 \
        || { rm -f "${WORK:?}/$1.p12"; die "$p12 could not be opened: $password is not its password, or it is not a .p12 file"; }
    rm -f "${WORK:?}/$1.p12"
    # codesign and productsign find identities through the search list. A runner is discarded; its list is not restored.
    security list-keychains -d user -s "$KEYCHAIN" $(security list-keychains -d user | tr -d '"')
    why="$(python3 "$(dirname "${BASH_SOURCE[0]}")/certificate_fits.py" "$1" "$KEYCHAIN")" || die "$why"
    # Without this the first signature waits for a window nobody can answer. These two partition ids and no more: this
    # is the line that has worked for PX3 Synth.
    security set-key-partition-list -S apple-tool:,apple: -s -k "$PASSWORD" "$KEYCHAIN" >/dev/null 2>&1 || die "the key of $p12 could not be opened to $tool"
}
