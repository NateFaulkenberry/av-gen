#!/usr/bin/env python3
"""check-certificates.sh with a stand-in for `security`: every reason a certificate cannot sign, and that none of them gives anything away.

The certificates are made here by openssl and are real ones, of an invented person. No keychain of this Mac is opened or listed.
"""
import base64
import hashlib
import json
import os
import re
import subprocess
import sys
import tempfile
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
WHO, TEAM = "Erika Musterfrau", "ZZ9PLURAL9"
APP, PKG = "Developer ID Application: %s (%s)" % (WHO, TEAM), "Developer ID Installer: %s (%s)" % (WHO, TEAM)
PASSWORDS = {"application": "open-sesame-1", "installer": "open-sesame-2"}

SECURITY = r'''#!/usr/bin/env python3
import json, os, sys
a = sys.argv[1:]
store = os.environ["STORE"]
def load(kind): return json.load(open(os.path.join(store, kind + ".json")))
open(os.path.join(store, "calls"), "a").write(a[0] + "\n")
if a[0] == "create-keychain":
    open(a[-1], "w").write("")
elif a[0] == "import":
    kind = open(a[1]).read()
    if a[a.index("-P") + 1] != load(kind)["password"]:
        print("security: SecKeychainItemImport: MAC verification failed", file=sys.stderr); sys.exit(1)
    open(a[a.index("-k") + 1], "w").write(kind)
elif a[0] == "list-keychains" and "-s" not in a:
    print('    "/nowhere/login.keychain-db"')
elif a[0] == "find-identity":
    kind, sign = open(a[-1]).read(), "codesigning" in a
    d = load(kind)
    if not a[-1].startswith(os.environ["RUNNER_TEMP"]): sys.exit("another keychain was asked")
    shown = [] if not d["key"] else [d] if not sign or d["signs"] else []
    line = '  1) %s "%s"' % (d["hash"], d["name"])
    if "-v" in a:
        shown = [x for x in shown if not d["error"]]
        for _ in shown: print(line)
        print("     %d valid identities found" % len(shown))
    else:
        print("\nPolicy: %s\n  Matching identities" % ("Code Signing" if sign else "X.509 Basic"))
        for _ in shown: print(line + (" (%s)" % d["error"] if d["error"] else ""))
        print("     %d identities found\n\n  Valid identities only" % len(shown))
        shown = [x for x in shown if not d["error"]]
        for _ in shown: print(line)
        print("     %d valid identities found" % len(shown))
elif a[0] == "find-certificate":
    where = a[a.index("-p") + 1:]
    if where and where[0].startswith(os.environ["RUNNER_TEMP"]): print(load(open(where[0]).read())["pem"], end="")
    elif where and "System.keychain" in where[0]: print(open(os.path.join(store, "system.pem")).read(), end="")
elif a[0] == "delete-keychain":
    os.remove(a[-1])
'''


def openssl(cwd, *args):
    subprocess.run(["/usr/bin/openssl", *args], cwd=cwd, check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)


def make(folder, name, usage=None, by=None, days=30, generation="G2"):
    """A certificate, signed by `by` or by itself: (pem, sha1)."""
    tag = re.sub(r"\W", "", name + str(days) + generation)
    with open(os.path.join(folder, tag + ".cnf"), "w") as f:
        f.write("[req]\ndistinguished_name=dn\nprompt=no\n[dn]\nO=Example\nOU=%s\nCN=%s\n[e]\n%s\n"
                % (generation, name, "extendedKeyUsage=" + usage if usage else "basicConstraints=CA:TRUE"))
    openssl(folder, "req", "-new", "-newkey", "rsa:2048", "-nodes", "-config", tag + ".cnf", "-keyout", tag + ".key", "-out", tag + ".csr")
    if days < 0: # `x509 -req` takes no day in the past; `ca` does
        with open(os.path.join(folder, "ca.cnf"), "w") as f:
            f.write("[ca]\ndefault_ca=d\n[d]\ndatabase=index\nnew_certs_dir=.\nserial=serial\ndefault_md=sha256\npolicy=p\n"
                    "[p]\nO=optional\nOU=optional\nCN=supplied\n")
        for name_, text in (("index", ""), ("serial", "07\n")):
            with open(os.path.join(folder, name_), "w") as f:
                f.write(text)
        openssl(folder, "ca", "-batch", "-notext", "-config", "ca.cnf", "-cert", by + ".pem", "-keyfile", by + ".key", "-in", tag + ".csr", "-extfile",
                tag + ".cnf", "-extensions", "e", "-startdate", "20200101000000Z", "-enddate", "20210101000000Z", "-out", tag + ".pem")
    else:
        signer = ["-CA", by + ".pem", "-CAkey", by + ".key", "-set_serial", "7"] if by else ["-signkey", tag + ".key"]
        openssl(folder, "x509", "-req", "-in", tag + ".csr", "-days", str(days), "-extfile", tag + ".cnf", "-extensions", "e", "-out", tag + ".pem", *signer)
    with open(os.path.join(folder, tag + ".pem")) as f:
        pem = f.read()
    der = base64.b64decode("".join(pem.split("-----")[2].split()))
    return tag, pem, hashlib.sha1(der).hexdigest().upper()


class Certificates(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.shared = tempfile.TemporaryDirectory()
        d = cls.shared.name
        cls.ca, cls.ca_pem, _ = make(d, "Developer ID Certification Authority")
        cls.old, cls.old_pem, _ = make(d, "Developer ID Certification Authority", generation="first")
        cls.made = {}
        for name, usage in ((APP, "codeSigning"), (PKG, "1.2.840.113635.100.4.13"), ("Apple Development: %s (%s)" % (WHO, TEAM), "codeSigning")):
            cls.made[name] = make(d, name, usage, cls.ca)[1:]
        cls.made["old"] = make(d, APP + " ", "codeSigning", cls.old)[1:]
        cls.made["expired"] = make(d, APP, "codeSigning", cls.ca, days=-1)[1:]

    @classmethod
    def tearDownClass(cls):
        cls.shared.cleanup()

    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        for part in ("bin", "store", "run"):
            os.mkdir(os.path.join(self.tmp.name, part))
        with open(os.path.join(self.tmp.name, "bin/security"), "w") as f:
            f.write(SECURITY)
        os.chmod(f.name, 0o755)
        self.system(self.ca_pem)
        self.secrets = {"MACOS_CODESIGN_IDENTITY": APP, "MACOS_INSTALLER_IDENTITY": PKG}
        self.put("application", APP)
        self.put("installer", PKG)

    def system(self, pem):
        with open(os.path.join(self.tmp.name, "store/system.pem"), "w") as f:
            f.write(pem)

    def put(self, kind, name, made=None, key=True, error="", certificate=True):
        pem, sha = self.made[made or name]
        with open(os.path.join(self.tmp.name, "store", kind + ".json"), "w") as f:
            json.dump({"password": PASSWORDS[kind], "name": name, "hash": sha, "pem": pem if certificate else "", "key": key, "error": error,
                       "signs": "Installer" not in name}, f)
        self.secrets["MACOS_%s_P12" % kind.upper()] = base64.b64encode(kind.encode()).decode()
        self.secrets["MACOS_%s_P12_PASSWORD" % kind.upper()] = PASSWORDS[kind]

    def check(self, *kinds):
        env = dict(os.environ, PATH=os.path.join(self.tmp.name, "bin") + ":" + os.environ["PATH"], STORE=os.path.join(self.tmp.name, "store"),
                   RUNNER_TEMP=os.path.join(self.tmp.name, "run"), GITHUB_STEP_SUMMARY=os.path.join(self.tmp.name, "summary"), **self.secrets)
        r = subprocess.run([os.path.join(HERE, "check-certificates.sh"), *(kinds or ("application",))], env=env, stdout=subprocess.PIPE,
                           stderr=subprocess.STDOUT, universal_newlines=True)
        said = r.stdout + self.summary()
        for private in [WHO, "Erika", "Musterfrau", TEAM, *PASSWORDS.values()] + [sha for _, sha in self.made.values()] \
                + [v for k, v in self.secrets.items() if len(v) > 4]:
            self.assertNotIn(private.lower(), said.lower())
        self.assertNotIn("Traceback", said)
        self.assertEqual(os.listdir(env["RUNNER_TEMP"]), [], "a keychain or a key was left behind")
        return r.returncode, r.stdout

    def summary(self):
        try:
            with open(os.path.join(self.tmp.name, "summary")) as f:
                return f.read()
        except FileNotFoundError:
            return ""

    def refused(self, *words, kinds=("application",)):
        rc, text = self.check(*kinds)
        self.assertEqual(rc, 1, text)
        for w in words:
            self.assertIn(w, text)
        return text

    def test_both_are_right(self):
        rc, text = self.check("application", "installer")
        self.assertEqual(rc, 0, text)
        self.assertIn("application certificate can sign", text)
        self.assertIn("installer certificate can sign", text)

    def test_no_private_key(self):
        self.put("application", APP, key=False)
        self.refused("without its private key", "MACOS_APPLICATION_P12")
        self.put("application", APP, key=False, certificate=False)
        self.refused("holds no certificate.")

    def test_not_for_signing_code(self):
        self.put("application", PKG)
        self.refused("not one for signing code", "of the kind Developer ID Installer", "has to be a Developer ID Application")

    def test_not_a_developer_id(self):
        self.put("application", "Apple Development: %s (%s)" % (WHO, TEAM))
        text = self.refused("wrong kind", "of the kind Apple Development", "has to be a Developer ID Application")
        self.assertNotIn("not one for signing code", text)

    def test_another_name(self):
        for wanted, says in ((APP + "\n", "without the spaces, quotes or line ends around it"), (' "%s" ' % APP, "without the spaces, quotes"),
                             (APP.replace(" (", "  ("), "but for spaces, quotes or line ends in it"), (APP.upper(), "Only capital and small letters"),
                             (PKG, "The secret names a Developer ID Installer certificate"), ("Somebody Else", "differ in more than spaces and quotes"),
                             ("Developer ID: %s (%s)" % (WHO, TEAM), "The part after the kind is right")):
            self.secrets["MACOS_CODESIGN_IDENTITY"] = wanted
            self.refused("MACOS_CODESIGN_IDENTITY is not its name", says)
        self.secrets["MACOS_CODESIGN_IDENTITY"] = "\n"
        self.refused("is not its name")

    def test_a_name_without_its_kind_still_signs(self): # codesign takes a part of the name
        self.secrets["MACOS_CODESIGN_IDENTITY"] = "%s (%s)" % (WHO, TEAM)
        self.assertEqual(self.check()[0], 0)

    def test_expired(self):
        self.put("application", APP, made="expired", error="CSSMERR_TP_CERT_EXPIRED")
        self.refused("it has expired")

    def test_the_intermediate_is_missing(self):
        self.put("application", APP, error="CSSMERR_TP_NOT_TRUSTED")
        self.refused("intermediate certificate is there", "CSSMERR_TP_NOT_TRUSTED")
        self.system("")
        self.refused("intermediate certificate for it is missing", "the second, G2")
        self.system(self.ca_pem) # as on GitHub's Macs: only the second is there
        self.put("application", APP, made="old", error="CSSMERR_TP_NOT_TRUSTED")
        self.refused("intermediate certificate for it is missing", "the first, not G2")

    def test_both_faults_in_one_run(self):
        self.put("application", APP, key=False)
        self.put("installer", APP)
        text = self.refused("MACOS_APPLICATION_P12 holds a certificate without", "MACOS_INSTALLER_P12 holds a certificate with its key, but the wrong kind",
                            kinds=("application", "installer"))
        self.assertEqual(text.count("::error"), 2)

    def test_only_the_installer_is_wrong(self):
        self.secrets["MACOS_INSTALLER_IDENTITY"] = APP
        text = self.refused("application certificate can sign", "MACOS_INSTALLER_IDENTITY is not its name", kinds=("application", "installer"))
        self.assertEqual(text.count("::error"), 1)

    def test_a_wrong_password_or_file(self):
        self.secrets["MACOS_APPLICATION_P12_PASSWORD"] = "not-that-one"
        self.refused("MACOS_APPLICATION_P12_PASSWORD is not its password")
        self.secrets["MACOS_APPLICATION_P12"] = "%%%%%"
        self.refused("MACOS_APPLICATION_P12")


if __name__ == "__main__":
    unittest.main()
