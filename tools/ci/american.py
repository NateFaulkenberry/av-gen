#!/usr/bin/env python3
"""American spelling in every text a person reads: pages, messages, Help, the installer, the README (owner, 1 Jan 2027).

    python3 tools/ci/american.py            lists the British spellings in them; exit 1 when there is one
    python3 tools/ci/american.py --write    corrects them
    python3 tools/ci/american.py [--write] FILE...    those files alone

The words are in src/core/american_words.inc, which the app reads too. What a program reads is left alone: a word in quotes of its
own or in code marks, an id, a path, a call, a one-word literal in small letters (a key), a comment, a raw string."""
import json, os, re, subprocess, sys

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
TABLE = open(os.path.join(ROOT, "src/core/american_words.inc"), encoding="utf-8").read()

# What stays although it is spelled the British way: the start of a path, the words, and why.
EXCEPTIONS = [
    ("src/api/", "{metres, time", "keys of a tool's answer"),
    ("src/api/", "failed, cancelled)", "states of a job, as an answer spells them"),
    ("src/api/jsonrpc_server.cpp", "| cancelled ", "the same"),
    ("examples/index.json", "Silk Theatre", "the name of a project"),
    ("examples/index.json", "Behaviour and Navigation", "the same"),
]

PREFIX = r"(?:un|re|mis|dis|multi|over|under|pre|non|water|de|in)?"
ISE = re.compile(r"^([a-z]{2,}?[a-z])is(e|es|ed|ing|er|ers|able|ation|ations|ational)$")
NOT_ISE = set(re.findall(r'AVGEN_NOT_ISE\("(\w+)"\)', TABLE))
STEMS = [(re.compile("^(%s)%s(%s)$" % (PREFIX, british, "[a-z]*" if kind == "WORD" else "")), american)
         for kind, british, american in re.findall(r'AVGEN_(WORD|WHOLE)\("(\w+)", "(\w+)"\)', TABLE)]


def one(word):
    """American for a word in small letters, or None when it is that already."""
    for stem, american in STEMS:
        m = stem.match(word)
        if m:
            return m.group(1) + american + m.group(2)
    m = ISE.match(word)
    if not m or re.sub("^(un|re)", "", m.group(1) + "ise") in NOT_ISE or m.group(1) + "ise" in NOT_ISE:
        return None
    return None if m.group(1) == "improv" else m.group(1) + "iz" + m.group(2)


def like(source, word):
    return word.upper() if source.isupper() else word[:1].upper() + word[1:] if source[:1].isupper() else word


# A run without spaces is prose when, without the marks round it, it is words joined by hyphens, apostrophes or dashes.
# A path, an id, a file's name, a call and a name in quotes or in code marks is a program's.
CORE = re.compile(r"^[A-Za-z]+(?:(?:[-+'’–—…]|\.\.\.)+[A-Za-z]*)*$")
LEFT, RIGHT = '([{"*“‘>•~|', ')]}"*”’.,;:!?…<>|~'


def text(t):
    def run(m):
        r = m.group(0)
        left = len(r) - len(r.lstrip(LEFT))
        right = max(len(r.rstrip(RIGHT)), left)
        if not CORE.match(r[left:right]):
            return r
        return r[:left] + re.sub(r"[A-Za-z]+", word, r[left:right]) + r[right:]

    def word(m):
        w = m.group(0)
        if not (w.islower() or w.isupper() or w[1:].islower()):
            return w
        american = one(w.lower())
        return like(w, american) if american else w

    return re.sub(r"\S+", run, t)


def literal(t):
    """The inside of a literal: what it escapes, its placeholders and its slashes are no part of a word."""
    hide = lambda m: " " * len(m.group(0))
    bare = re.sub(r'\\"[A-Za-z]+\\"', lambda m: "_" * len(m.group(0)), t)
    bare = re.sub(r'\\x[0-9A-Fa-f]{2}|\\[nt"]|\{[^{}\s]*\}|(?<=[a-z ])/(?=[a-z ])', hide, bare)
    out, at = [], 0
    for old, new in zip(re.split(r"(\s+)", bare), re.split(r"(\s+)", text(bare))):
        out.append(t[at:at + len(old)] if old == new else new)
        at += len(old)
    return "".join(out)


def markdown(t):
    """Markdown or HTML: not code, addresses or marks."""
    out, fence = [], False
    for line in t.split("\n"):
        if line.lstrip().startswith("```"):
            fence = not fence
        elif not fence:
            bits = re.split(r"(`[^`]*`|\]\([^)]*\)|https?://\S+|<[^>]+>|\[\[[^\]|]*\|?)", line)
            line = "".join(b if k % 2 else text(b) for k, b in enumerate(bits))
        out.append(line)
    return "\n".join(out)


LITERAL = re.compile(r'"((?:[^"\\\n]|\\.)*)"')


def prose(t):
    return " " in t or t[:1].isupper() and not t.isupper()


def code(t):
    """C++: the literals of each line, but not its comments and not raw strings."""
    out, raw = [], None
    for line in t.split("\n"):
        if raw is not None:
            if raw in line:
                raw = None
        elif not re.match(r"\s*(//|\*|#)", line):
            m = re.search(r'\b(?:u8)?R"(\w*)\(', line)
            head, tail = (line[:m.start()], line[m.start():]) if m else (line, "")
            if m and ")" + m.group(1) + '"' not in tail:
                raw = ")" + m.group(1) + '"'
            at = head.find(" // ")
            if at >= 0 and head[:at].count('"') % 2 == 0:
                head, tail = head[:at], head[at:] + tail
            line = LITERAL.sub(lambda m: '"' + (literal(m.group(1)) if prose(m.group(1)) else m.group(1)) + '"', head) + tail
        out.append(line)
    return "\n".join(out)


def script(t):
    """A shell script: what it quotes, and the texts it holds (<<END)."""
    out, end = [], None
    for line in t.split("\n"):
        if end is not None:
            if line.strip() == end:
                end = None
            else:
                line = text(line)
        elif not re.match(r"\s*#", line):
            m = re.search(r"<<-?\s*['\"]?(\w+)", line)
            end = m.group(1) if m else None
            line = LITERAL.sub(lambda m: '"' + (literal(m.group(1)) if prose(m.group(1)) else m.group(1)) + '"', line)
        out.append(line)
    return "\n".join(out)


def data(t):
    """JSON: the values that are sentences or titles, never a key."""
    return re.sub(r'(:\s*)"((?:[^"\\]|\\.)*)"', lambda m: m.group(1) + '"' + (literal(m.group(2)) if prose(m.group(2)) else m.group(2)) + '"', t)


KINDS = [
    (r"src/.*\.(cpp|hpp|mm|h)$", code),
    (r"(docs/help/.*|docs/install|README|CREDITS|cmake/third-party-notices)\.md$", markdown),
    (r"tools/ci/pkg/resources/.*\.html$", markdown),
    (r"cmake/Install\.cmake$", script),
    (r"(install|tools/package_app|tools/film_motion/\w+)\.sh$", script),
    (r"tools/film_motion/licences\.txt$", markdown),
    (r"(docs/help/features|examples/index|examples/library/library|examples/lightrigs/[-.\w]+|resources/looks/\w+)\.json$", data),
]


def main():
    write = "--write" in sys.argv
    files = [os.path.relpath(os.path.abspath(a), ROOT) for a in sys.argv[1:] if a != "--write"]
    if not files:
        files = subprocess.run(["git", "-C", ROOT, "ls-files", "-c", "-o", "--exclude-standard"], stdout=subprocess.PIPE, check=True).stdout.decode().split("\n")
    found = 0
    for f in files:
        kind = next((k for pattern, k in KINDS if re.match(pattern, f)), None)
        path = os.path.join(ROOT, f)
        if kind is None or not os.path.isfile(path):
            continue
        keep = [words for start, words, _ in EXCEPTIONS if f.startswith(start)]
        with open(path, encoding="utf-8", errors="surrogateescape", newline="") as h:
            old = h.read()
        new = old
        for n, words in enumerate(keep):
            new = new.replace(words, "\x01%d\x01" % n)
        new = kind(new)
        for n, words in enumerate(keep):
            new = new.replace("\x01%d\x01" % n, words)
        if new == old:
            continue
        for n, (a, b) in enumerate(zip(old.split("\n"), new.split("\n")), 1):
            if a != b:
                found += 1
                changes = ["%s -> %s" % p for p in zip(re.findall(r"[A-Za-z]+", a), re.findall(r"[A-Za-z]+", b)) if p[0] != p[1]]
                print("%s:%d: %s" % (f, n, ", ".join(changes)))
        if write:
            with open(path, "w", encoding="utf-8", errors="surrogateescape", newline="") as h:
                h.write(new)
    if found and not write:
        print("%d lines with a British spelling in what a person reads. tools/ci/american.py --write corrects them." % found)
    sys.exit(1 if found and not write else 0)


if __name__ == "__main__":
    main()
