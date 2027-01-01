"""
Tests of scripts/windows_tests.py, which runs the test program on Windows:

    python3 -m unittest discover -s scripts -p 'test_*.py'
"""

import os
import pathlib
import stat
import sys
import tempfile
import unittest

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

import windows_tests as wt  # noqa: E402

XML = """<testsuites><testsuite name="A">
<testcase name="Good" status="run" result="completed" classname="A"/>
<testcase name="Skips" status="run" result="skipped" classname="A"><skipped message="no"/></testcase>
<testcase name="Bad" status="run" result="completed" classname="A"><failure message="1 != 2"/></testcase>
<testcase name="Other" status="notrun" result="suppressed" classname="A"/>
</testsuite></testsuites>"""


class WindowsTests(unittest.TestCase):
    def setUp(self):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.dir = pathlib.Path(directory.name)

    def program(self, body):
        path = self.dir / "tests"
        path.write_text("#!/bin/sh\n" + body)
        path.chmod(path.stat().st_mode | stat.S_IXUSR)
        return path

    def test_list(self):
        text = "Running main() from x.cc\nA.\n  One\n  Two\nP/B.\n  Three/0  # GetParam() = 1\n"
        self.assertEqual(wt.parse_list(text), {"A": ["One", "Two"], "P/B": ["Three/0"]})

    def test_the_shards_run_each_suite_once(self):
        suites = {s: [s] for s in "ABCDE"}
        shards = [wt.shard_of(suites, f"{k}/2") for k in (1, 2)]
        self.assertEqual([list(s) for s in shards], [["A", "C", "E"], ["B", "D"]])
        self.assertRaises(ValueError, wt.shard_of, suites, "3/2")

    def test_path_leaves_out_gits_unix_programs(self):
        self.assertEqual(wt.usable_path("C:\\Program Files\\Git\\usr\\bin;C:\\Program Files\\Git\\cmd;C:\\x"), "C:\\Program Files\\Git\\cmd;C:\\x")

    def test_report(self):
        (self.dir / "r.xml").write_text(XML)
        self.assertEqual(wt.parse_report(self.dir / "r.xml"), (["A.Good"], ["A.Skips"], {"A.Bad": "1 != 2"}))

    def test_skip_reasons(self):
        text = XML.replace('<skipped message="no"/>', '<skipped message="/ws/a_test.cpp:52&#x0A;no gcc on PATH&#x0A;"/>')
        (self.dir / "r.xml").write_text(text)
        self.assertEqual(wt.skip_reasons(self.dir / "r.xml"), {"no gcc on PATH": 1})

    def test_verdict(self):
        known = wt.parse_known("# why\nA.Bad\nA.Good  # passes now\nB.*\n")
        self.assertEqual(wt.verdict(["A.Good", "B.One"], {"A.Bad": "", "A.New": "", "B.Two": ""}, known),
                         (["A.New"], ["A.Good"]))

    def test_what_a_failed_test_said(self):
        log = "[ RUN      ] A.One\nx.cpp:1\nbytes \x01\u00e9\n[  FAILED  ] A.One (1 ms)\n[ RUN      ] A.Two\n[       OK ] A.Two (1 ms)\n"
        self.assertEqual(wt.said(log, "A.One"), "x.cpp:1\nbytes ??")
        self.assertEqual(wt.said(log, "A.Three"), "")

    def test_a_crash_names_the_test_and_those_not_run(self):
        program = self.program("echo '[ RUN      ] A.One'\necho '[       OK ] A.One (0 ms)'\necho '[ RUN      ] A.Two'\nexit 3\n")
        passed, _, failed = wt.run_suite(program, "A", ["One", "Two", "Three"], self.dir, 60)
        self.assertEqual(passed, ["A.One"])
        self.assertEqual(sorted(failed), ["A.Three", "A.Two"])
        self.assertIn("exited with code 3", failed["A.Two"])

    def test_a_test_an_audit_asks_to_repeat_runs_once_more(self):
        program = self.program('echo "$1" >> "$0.ran"\necho "[ RUN      ] A.One"\necho "[       OK ] A.One (0 ms)"\n')
        failed = {"A.One": "x: " + wt.AGAIN, "A.Two": "1 != 2", "B.One": wt.AGAIN}
        passed, still = wt.run_again(program, failed, {"B.One"}, self.dir, 60)
        self.assertEqual(passed, ["A.One"])
        self.assertNotIn("A.One", still)
        self.assertEqual((self.dir / "tests.ran").read_text(), "--gtest_filter=A.One\n")

    def test_it_runs_three_times_at_most(self):
        why = wt.AGAIN
        program = self.program(f'echo "$1" >> "$0.ran"\necho "[ RUN      ] A.One"\necho "{why}"\necho "[  FAILED  ] A.One (0 ms)"\nexit 1\n')
        passed, still = wt.run_again(program, {"A.One": why}, set(), self.dir, 60)
        self.assertEqual(passed, [])
        self.assertIn("A.One", still)
        self.assertEqual((self.dir / "tests.ran").read_text().count("\n"), 3)

    def test_another_failure_isnt_repeated(self):
        program = self.program('echo "$1" >> "$0.ran"\necho "[ RUN      ] A.One"\necho "1 != 2"\necho "[  FAILED  ] A.One (0 ms)"\nexit 1\n')
        passed, still = wt.run_again(program, {"A.One": wt.AGAIN}, set(), self.dir, 60)
        self.assertEqual((passed, still["A.One"]), ([], "1 != 2"))
        self.assertEqual((self.dir / "tests.ran").read_text().count("\n"), 1)

    def test_a_hang_is_ended(self):
        program = self.program("echo '[ RUN      ] A.One'\nexec sleep 60\n")
        _, _, failed = wt.run_suite(program, "A", ["One"], self.dir, 1)
        self.assertIn("timed out", failed["A.One"])

    def test_a_failure_after_the_tests_passed(self):
        good = XML.replace('<failure message="1 != 2"/>', "")
        (self.dir / "A.xml").write_text(good)
        _, _, failed = wt.run_suite(self.program("exit 1\n"), "A", ["Good"], self.dir, 60)
        self.assertEqual(list(failed), ["A.(process)"])


if __name__ == "__main__":
    unittest.main()
