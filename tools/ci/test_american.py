#!/usr/bin/env python3
"""tools/ci/american.py: which words it changes, and which are a program's.

    python3 tools/ci/test_american.py"""
import os, sys, unittest

sys.dont_write_bytecode = True
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import american  # noqa: E402


class Spelling(unittest.TestCase):
    def test_words(self):
        for british, us in {"Colour of the centre, 5 metres": "Color of the center, 5 meters", "GREY licences": "GRAY licenses",
                            "uncoloured, re-analysed": "uncolored, re-analyzed", "organising (minimised)": "organizing (minimized)",
                            "Travelling towards it: cancelled!": "Traveling toward it: canceled!", "a neighbour's behaviour": "a neighbor's behavior"}.items():
            self.assertEqual(american.text(british), us)
        for same in ("Otherwise precise, exercise, promise, likewise, noise, raise, revised, supervised, improvised", "The analyses agree", "our four hours",
                     "parameters, a diameter and a thermometer", "practice, advice, device", "filled, rolled, controlled, installed"):
            self.assertEqual(american.text(same), same)

    def test_a_program_s_words_stay(self):
        for same in ("/scene/centre", "timeline.organise", "'centre'", "`licence`", "tileMetres", "centre_x", "licences.txt", "colour()"):
            self.assertEqual(american.text("see " + same + " there"), "see " + same + " there")
        for line in ('j["colour"]', 'if (key == "centre") {', "// the colour of it", 'label("x"); // in metres', 'R"(grey metres)"', 'f("{metres, x}", "{centre}")'):
            self.assertEqual(american.code(line), line if "{metres" not in line else 'f("{meters, x}", "{centre}")')
        self.assertEqual(american.code('tip("In \\"colour\\", {metres} metres\\nor grey/blue"); // grey'), 'tip("In \\"colour\\", {metres} meters\\nor gray/blue"); // grey')
        self.assertEqual(american.markdown("The [colour](colour.md) of `colour`\n```\ngrey\n```"), "The [color](colour.md) of `colour`\n```\ngrey\n```")
        self.assertEqual(american.data('{"colour": "grey", "title": "Grey", "text": "a grey one"}'), '{"colour": "grey", "title": "Gray", "text": "a gray one"}')
        self.assertEqual(american.script('grey=1 # grey\nsay "a grey $grey"\ncat <<END\ngrey\nEND\n'), 'grey=1 # grey\nsay "a gray $grey"\ncat <<END\ngray\nEND\n')


if __name__ == "__main__":
    unittest.main()
