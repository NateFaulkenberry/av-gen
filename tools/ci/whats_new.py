#!/usr/bin/env python3
"""What's New, from the titles on main (ADR-3418).

    tools/ci/whats_new.py [--repo DIR] [--last N] [--since VERSION] [--text]

Prints {"version", "entries": [{"version", "date", "text"}]}, newest first, for the N newest versions that changed something a
person notices. --since leaves out that version and older ones; --text prints the lines for a release page instead.

A commit counts when its title is "Merge: <plain sentence>". A line "Whats-new: <sentence>" in its message replaces the title (on
any commit), and "Whats-new: none" hides it. Only main's own line is read. Needs git; a clone without file contents will do."""
import argparse, json, os, re, subprocess, sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import american  # noqa: E402

NUMBER = "src/api/engine_version.hpp"
# Work on the project itself, not on the app. Code names say the same: a::b, a_b, a/b, `a`, a.cpp, and so does a commit's id.
INSIDE = re.compile(r"\b(tests?|tested|testing|ci|e2e|docs?|documentation|branch|wip|adrs?|refactor\w*|sanitizers?|main)\b|::|\w_\w|\w/\w|`"
                    r"|\b(?=[a-f]*\d)[0-9a-f]{7,40}\b"
                    r"|\.(cpp|hpp|mm|sh|py|ya?ml|json|md|wgsl|cmake)\b", re.I)


def sentence(title, override):
    """The line to show, or None."""
    if override:
        text = override.strip()
        if text.lower().rstrip(".") == "none":
            return None
    else:
        if not title.startswith("Merge: "):
            return None
        text = re.sub(r"\s*\((?:ADRs?[- ][^)]*)\)", "", title[len("Merge: "):]).strip()
        if INSIDE.search(text):
            return None
    text = re.sub(r"[\x00-\x1f\x7f]+", " ", text).strip()
    if not text:
        return None
    text = american.text(text)
    if len(text) == 1 or not text[1].isupper():
        text = text[0].upper() + text[1:]
    return text if text[-1] in ".!?" else text + "."


def key(version):
    return [int(n) for n in version.split("+")[0].split(".")]


def collect(repo, last, since):
    def git(*args, check=True):
        r = subprocess.run(["git", "-C", repo, *args], stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, encoding="utf-8")
        if r.returncode != 0 and check:
            sys.exit("whats_new: git %s: %s" % (args[0], r.stderr.strip()))
        return r.stdout.strip("\n") if r.returncode == 0 else None

    entries, versions, tip, newest = [], set(), "HEAD", None
    while tip:  # one round for each MAJOR.MINOR
        base = git("log", "-1", "--format=%H", tip, "--", NUMBER)
        line = re.search(r'kEngineMajorMinor\s*=\s*"(\d+\.\d+)"', git("show", "%s:%s" % (base, NUMBER), check=False) or "") if base else None
        if not line:
            break  # before versions were counted
        number = lambda commit: "%s.%s" % (line.group(1), git("rev-list", "--count", "%s..%s" % (base, commit)))
        newest = newest or number(tip)
        log = git("log", "--first-parent", "--format=%H%x1f%cs%x1f%s%x1f%(trailers:key=Whats-new,valueonly,unfold)%x1e", "%s..%s" % (base, tip))
        for record in filter(None, (r.strip("\n") for r in log.split("\x1e"))):
            commit, date, title, override = record.split("\x1f")
            text = sentence(title, override.strip().split("\n")[0])
            if not text:
                continue
            version = number(commit)
            if since and key(version) <= key(since):
                return newest, entries
            if version not in versions and len(versions) == last:
                return newest, entries
            versions.add(version)
            entries.append({"version": version, "date": date, "text": text})
        tip = git("rev-parse", "--verify", "-q", base + "^", check=False)
    if newest is None:
        sys.exit("whats_new: no version number in this history (%s)" % NUMBER)
    return newest, entries


def main():
    p = argparse.ArgumentParser()
    p.add_argument("--repo", default=os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__)))))
    p.add_argument("--last", type=int, default=30)
    p.add_argument("--since", default="")
    p.add_argument("--text", action="store_true")
    a = p.parse_args()
    version, entries = collect(a.repo, a.last, a.since)
    if a.text:
        print("\n".join("- " + e["text"] for e in entries) or "- Small fixes.")
    else:
        json.dump({"version": version, "entries": entries}, sys.stdout, indent=1, ensure_ascii=False)
        print()


if __name__ == "__main__":
    main()
