#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""The diagnostic fallback must reject another error, location or value."""

import unittest

from diagnostic_match import match


class DiagnosticMatchTest(unittest.TestCase):
    def test_bounds_and_location(self):
        gold = "value 101 outside of MY_INT range 0 to 100 for signal I\n 9 | i <= i + 1;\n"
        output = (
            "/src/bounds11.vhd:9:14: error: value 101 is outside the range 0 to 100 "
            "of MY_INT [ENZ5012]\n  9 | p1: i <= i + 1 after 10 ns;\n      | ^\n"
        )
        self.assertTrue(match("bounds11", gold, output))
        for changed in (
            output.replace("value 101", "value 102"),
            output.replace("0 to 100", "0 to 101"),
            output.replace("MY_INT", "OTHER"),
            output.replace("bounds11.vhd:9:", "bounds11.vhd:10:"),
            output.replace("i <=", "j <="),
            output.replace("ENZ5012", "ENZ2005"),
        ):
            self.assertFalse(match("bounds11", gold, changed))
        self.assertFalse(match("other", gold, output))

    def test_variable_initialization(self):
        gold = "value -1 outside of NATURAL range 0 to 2147483647 for variable R\n 7 | source\n"
        output = (
            "/src/bounds16.vhd:7:33: error: value -1 is outside the range 0 to 2147483647 "
            "of NATURAL [ENZ5012]\n  7 | variable r : natural := x;\n      | ^\n"
        )
        self.assertTrue(match("bounds16", gold, output))
        self.assertFalse(match("bounds16", gold, output.replace("variable r", "variable s")))

    def test_delay_units_and_error(self):
        gold = "6ns+0: illegal negative delay -3600000 ms\n"
        output = (
            "/src/wait26.vhd:15:18: error: negative delay -3600000000000000000 fs "
            "[ENZ5012]\n"
        )
        self.assertTrue(match("wait26", gold, output))
        self.assertFalse(match("wait26", gold, output.replace("-3600000000000000000", "-3600000000000000001")))
        self.assertFalse(match("wait26", gold, output.replace("ENZ5012", "ENZ2005")))
        self.assertFalse(match("wait26", gold, output.replace("wait26.vhd", "other.vhd")))


if __name__ == "__main__":
    unittest.main()
