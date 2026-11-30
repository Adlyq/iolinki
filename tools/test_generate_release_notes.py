#!/usr/bin/env python3
"""Tests for the coverage cell in tools/generate_release_notes.py."""

import os
import sys
import unittest

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

from generate_release_notes import parse_coverage


class ParseCoverageTest(unittest.TestCase):
    def test_percentage(self):
        self.assertEqual(parse_coverage("87.3%\n"), "87.3%")
        self.assertEqual(parse_coverage(" 100% "), "100%")
        self.assertEqual(parse_coverage("5%"), "5%")

    def test_missing_or_placeholder(self):
        self.assertEqual(parse_coverage(""), "N/A")
        self.assertEqual(parse_coverage(None), "N/A")
        self.assertEqual(parse_coverage("\n"), "N/A")
        self.assertEqual(parse_coverage("N/A"), "N/A")

    def test_rejects_malformed_values(self):
        for value in ("85.5", "%", "abc%", "12.3% extra", "| 1 |", "1e3%", ">100%"):
            self.assertEqual(parse_coverage(value), "N/A", value)


if __name__ == "__main__":
    unittest.main()
