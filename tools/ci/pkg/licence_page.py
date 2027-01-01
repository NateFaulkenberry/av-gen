#!/usr/bin/env python3
"""The LICENSE file as HTML for the installer's page. Changes no word: it only draws the few marks the file uses."""
import html, re, sys


def licence_page(text):
    out, kind = [], ""

    def close():
        nonlocal kind
        if kind:
            out.append("</%s>" % kind)
        kind = ""

    for block in text.split("\n\n"):
        said = []                       # lines of the paragraph being read

        def paragraph():
            if said:
                close()
                out.append("<p>%s</p>" % " ".join(said))
                said.clear()

        for line in block.strip().splitlines():
            words = re.sub(r"\*\*(.+?)\*\*", r"<b>\1</b>", html.escape(line.strip(), quote=False))
            head = re.match(r"(#+) (.*)", words)
            item = re.match(r"(?:(\d+)\.|-) (.*)", words)
            if re.fullmatch(r"-{3,}", words):
                paragraph(), close()
                out.append("<hr>")
            elif head:
                paragraph(), close()
                out.append("<h2>%s</h2>" % head[2])
            elif item:
                paragraph()
                want = "ol" if item[1] else "ul"
                if kind != want:
                    close()
                    out.append("<%s>" % want)
                    kind = want
                out.append("<li>%s</li>" % item[2])
            else:
                said.append(words)
        paragraph()
    close()
    return "\n".join(out) + "\n"


if __name__ == "__main__":
    sys.stdout.reconfigure(encoding="utf-8")
    print(licence_page(open(sys.argv[1], encoding="utf-8").read()), end="")
