#!/usr/bin/env python3
"""Is there a certificate in this keychain that can sign? Says why not, without quoting anything from it.

  certificate_fits.py application|installer <keychain>

The name it has to have comes from MACOS_CODESIGN_IDENTITY or MACOS_INSTALLER_IDENTITY. The log is public, so no name, team, hash or
part of a secret is printed: only fixed sentences, Apple's own words for a kind of certificate, and macOS's error constants.
"""
import os
import re
import subprocess
import sys
import tempfile

KINDS = {
    "application": ("Developer ID Application", "MACOS_APPLICATION_P12", "MACOS_CODESIGN_IDENTITY", ["-p", "codesigning"]),
    "installer": ("Developer ID Installer", "MACOS_INSTALLER_P12", "MACOS_INSTALLER_IDENTITY", []),
}
# Apple's names for what it issues. Nothing but these is ever said about what a certificate is.
OTHERS = ["Developer ID Application", "Developer ID Installer", "Apple Development", "Apple Distribution", "Mac Developer",
          "Mac Developer Installer", "3rd Party Mac Developer Application", "3rd Party Mac Developer Installer", "iPhone Developer",
          "iPhone Distribution"]
SYSTEM = ["/Library/Keychains/System.keychain", "/System/Library/Keychains/SystemRootCertificates.keychain"]


def run(*args):
    done = subprocess.run(args, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL)
    return done.stdout.decode("utf-8", "replace")


def identities(keychain, *options):
    """{hash: (name, error constant or "")}: certificates with their private key, whether or not they are valid."""
    found = {}
    for line in run("security", "find-identity", *options, keychain).splitlines():
        m = re.match(r'\s*\d+\) ([0-9A-F]{40}) "(.*)"(?: \((CSSMERR_[A-Z_]+)\))?\s*$', line)
        if m:
            found[m[1]] = (m[2], m[3] or found.get(m[1], ("", ""))[1])
    return found


class Certificate:
    def __init__(self, pem):
        with tempfile.NamedTemporaryFile("w", suffix=".pem") as f:
            f.write(pem)
            f.flush()
            ask = lambda *what: run("/usr/bin/openssl", "x509", "-in", f.name, "-noout", *what).strip()
            self.hash = ask("-fingerprint", "-sha1").split("=")[-1].replace(":", "").upper()
            self.subject, self.issuer = ask("-subject_hash"), ask("-issuer_hash")
            self.signs_code = "Code Signing" in ask("-text")
            self.second_generation = bool(re.search(r"OU ?= ?G2\b", ask("-issuer")))
            self.expired = subprocess.run(["/usr/bin/openssl", "x509", "-in", f.name, "-noout", "-checkend", "0"],
                                          stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL).returncode != 0


def certificates(*where):
    pems = re.findall(r"-----BEGIN CERTIFICATE-----.*?-----END CERTIFICATE-----\n?", run("security", "find-certificate", "-a", "-p", *where), re.S)
    return [Certificate(p) for p in pems]


def bare(name):
    return "".join(name.split()).strip("\"'“”‘’")


def reason(kind, keychain, wanted):
    """None when one fits, else a sentence."""
    title, p12, secret, policy = KINDS[kind]
    valid = identities(keychain, "-v", *policy)
    if wanted.strip() and any(wanted in '%s "%s"' % (h, name) and name.startswith(title + ": ") for h, (name, _) in valid.items()):
        return None

    here = {c.hash: c for c in certificates(keychain)}
    have = identities(keychain)
    if not have:
        if here:
            return ("%s holds a certificate without its private key. In Keychain Access, under My Certificates, open the triangle beside the "
                    "certificate, select the certificate and its key, and export both." % p12)
        return "%s holds no certificate." % p12
    # What macOS objects to when it checks for signing code says more than what it objects to in general.
    for h, (name, error) in identities(keychain, *policy).items():
        have[h] = (name, error or have.get(h, ("", ""))[1])

    right = {h: v for h, v in have.items() if v[0].startswith(title + ": ")}
    if not right:
        kinds = sorted({next((k for k in OTHERS if name.startswith(k + ": ")), "") for name, _ in have.values()} - {""})
        what = "It is of the kind %s." % " and ".join(kinds) if kinds else "It is not of a kind Apple gives to developers."
        if kind == "application" and not any(here[h].signs_code for h in have if h in here):
            return "%s holds a certificate with its key, but not one for signing code. %s It has to be a %s certificate." % (p12, what, title)
        return "%s holds a certificate with its key, but the wrong kind. %s It has to be a %s certificate." % (p12, what, title)

    named = {h: v for h, v in right.items() if wanted.strip() and wanted in '%s "%s"' % (h, v[0])}
    if not named:
        says = "%s holds a %s certificate with its key, but %s is not its name. " % (p12, title, secret)
        names = [name for name, _ in right.values()]
        if any(wanted.strip().strip("\"'“”‘’").strip() == n for n in names):
            return says + "It would be without the spaces, quotes or line ends around it: enter the secret again without them."
        if any(bare(wanted) == bare(n) for n in names):
            return says + "It would be but for spaces, quotes or line ends in it: copy the name again."
        if any(bare(wanted).lower() == bare(n).lower() for n in names):
            return says + "Only capital and small letters differ: copy the name again."
        other = next((k for k in OTHERS if k != title and wanted.strip().strip("\"'").startswith(k + ": ")), None)
        if other:
            return says + "The secret names a %s certificate." % other
        if any(n[len(title) + 2:] and bare(n[len(title) + 2:]) in bare(wanted) for n in names):
            return says + "The part after the kind is right: it has to begin with \"%s: \"." % title
        return says + "They differ in more than spaces and quotes. Copy the whole name from Keychain Access, with the kind before it and the team in brackets after it."

    says = "%s holds the %s certificate that %s names, but macOS does not accept it here: " % (p12, title, secret)
    h, (_, error) = next(iter(named.items()))
    cert = here.get(h)
    if (cert and cert.expired) or error == "CSSMERR_TP_CERT_EXPIRED":
        return says + "it has expired. Make a new one."
    if error == "CSSMERR_TP_CERT_NOT_VALID_YET":
        return says + "it is not valid yet by this Mac's clock."
    if error == "CSSMERR_TP_CERT_REVOKED":
        return says + "Apple has revoked it. Make a new one."
    if cert:
        chain = list(here.values()) + certificates() + [c for k in SYSTEM for c in certificates(k)]
        if not any(c.subject == cert.issuer and c.hash != cert.hash and not c.expired for c in chain):
            return says + "Apple's intermediate certificate for it is missing or expired (Developer ID Certification Authority, %s)." % (
                "the second, G2" if cert.second_generation else "the first, not G2")
    return says + "Apple's intermediate certificate is there and it has not expired; macOS says %s." % (error or "nothing more")


def main():
    if len(sys.argv) != 3 or sys.argv[1] not in KINDS:
        sys.exit("usage: certificate_fits.py application|installer <keychain>")
    kind, keychain = sys.argv[1:]
    try:
        why = reason(kind, keychain, os.environ.get(KINDS[kind][2], ""))
    except Exception as e:  # a traceback could quote a name
        why = "the certificate could not be looked at (%s)." % type(e).__name__
    if why:
        print(why)
        sys.exit(1)


if __name__ == "__main__":
    main()
