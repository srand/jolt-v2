"""
Tests of scripts/check_gopp_only.py, the ADR-0021 check:

    python3 -m unittest discover -s scripts -p 'test_*.py'
"""

import contextlib
import io
import os
import sys
import tempfile
import unittest

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

import check_gopp_only as check  # noqa: E402

HEADER = "# The files not yet migrated (ADR-0021).\n"


def whats(text):
    return [what for _, what, _ in check.violations(text)]


class Violations(unittest.TestCase):
    def test_includes_and_std_names(self):
        text = "#include <filesystem>\n#include <fstream>\n#include <thread>\n" \
               "namespace fs = std::filesystem;\nstd::ifstream in(p);\nstd::this_thread::sleep_for(d);\n"
        self.assertEqual(whats(text), ["#include <filesystem>", "#include <fstream>", "#include <thread>",
                                       "std::filesystem", "std::ifstream", "std::this_thread::sleep_for"])

    def test_the_steady_clock(self):
        text = "auto t = std::chrono::steady_clock::now();  // std::chrono::steady_clock\nutil::SteadyClock::now();\n"
        [(line, what, use)] = check.violations(text)
        self.assertEqual((line, what), (1, "std::chrono::steady_clock"))
        self.assertIn("util::SteadyClock", use)

    def test_line_and_replacement(self):
        [(line, what, use)] = check.violations("int x;\n\n  std::cout << x;\n")
        self.assertEqual((line, what), (3, "std::cout"))
        self.assertIn("fmt::Fprintf", use)

    def test_mentions_in_comments_and_strings_dont_count(self):
        text = ("// Walks the tree like std::filesystem::recursive_directory_iterator, without ::open(.\n"
                "/* #include <thread>\n   std::mutex */\n"
                "auto s = \"std::cout << ::read(fd)\";\n"
                "auto r = R\"x(std::thread t; \" ::fork())x\";\n"
                "char q = '\"'; int n = 1'000'000; auto w = u8\"std::cerr\";\n")
        self.assertEqual(whats(text), [])

    def test_include_inside_a_raw_string_doesnt_count(self):
        text = 'auto src = R"(\n#include <thread>\nint main() {}\n)";\n#include <fstream>\n'
        self.assertEqual(whats(text), ["#include <fstream>"])

    def test_code_after_a_raw_string_and_a_char_literal_counts(self):
        text = "auto r = R\"(\")\"; char c = '\\''; std::thread t;\n"
        self.assertEqual(whats(text), ["std::thread"])

    def test_global_and_bare_libc_calls(self):
        text = "int fd = ::open(p, 0);\nif (::stat(p, &st) == 0) {}\nauto pid = fork();\nreturn waitpid(pid, 0, 0);\n" \
               "std::printf(\"x\");\nauto v = std::getenv(\"HOME\");\n"
        self.assertEqual(whats(text), ["call of ::open", "call of ::stat", "call of fork", "call of waitpid",
                                       "call of std::printf", "call of std::getenv"])

    def test_member_and_namespaced_calls_dont_count(self):
        text = ("f.read(buf); x->close(); obj.write(s); p -> stat();\n"
                "auto [f, err] = os::Open(path); syscall::Kill(pid, sig);\n"
                "gopp::os::Getenv(\"HOME\"); jolt::engine::wait(ch); Foo<int>::close(x);\n"
                "Session::open(who); std::getline(in, line); auto g = std::bind(f, 1);\n")
        self.assertEqual(whats(text), [])

    def test_declarations_dont_count(self):
        text = ("struct File { Error close(); int read(char* b); std::string* stat(int x); };\n"
                "std::optional<int> time(int x);\nvoid Session::kill() {}\n")
        self.assertEqual(whats(text), [])

    def test_names_only_checked_as_global_calls(self):
        # Jolt's and go++'s own write(, open(, select(recv(... calls.
        self.assertEqual(whats("write(\"a\", b); select(recv(ch, f)); auto c = open();\n"), [])
        self.assertEqual(whats("::write(fd, b, n);\n"), ["call of ::write"])

    def test_allowed_computation(self):
        text = ("#include <mutex>\n#include <format>\nstd::lock_guard g(mu);\n"
                "std::snprintf(buf, sizeof buf, \"%d\", 1); auto s = std::format(\"{}\", 1);\n"
                "std::atomic<int> n; std::chrono::seconds d(1); auto t = std::chrono::system_clock::now();\n")
        self.assertEqual(whats(text), [])


class Main(unittest.TestCase):
    def setUp(self):
        self.dir = tempfile.TemporaryDirectory()
        self.root = self.dir.name
        self.allowlist = os.path.join(self.root, "list.txt")

    def tearDown(self):
        self.dir.cleanup()

    def write(self, path, text):
        full = os.path.join(self.root, path)
        os.makedirs(os.path.dirname(full), exist_ok=True)
        with open(full, "w") as f:
            f.write(text)

    def run_check(self, *args):
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            code = check.main(["--root", self.root, "--allowlist", self.allowlist] + list(args))
        return code, out.getvalue()

    def test_violation_outside_the_list_fails(self):
        self.write("list.txt", HEADER)
        self.write("src/a/a.cpp", "#include \"a/a.hpp\"\nint f() { return 0; }\n")
        self.write("src/a/a.hpp", "#pragma once\n#include <filesystem>\n")
        code, out = self.run_check()
        self.assertEqual(code, 1)
        self.assertIn("src/a/a.hpp:2: #include <filesystem> (ADR-0021: use os, io/fs and path/filepath", out)

    def test_listed_violation_passes(self):
        self.write("list.txt", HEADER + "src/a/a.cpp\n")
        self.write("src/a/a.cpp", "void f() { std::thread t; }\n")
        code, out = self.run_check()
        self.assertEqual(code, 0, out)
        self.assertNotIn("std::thread", out)

    def test_listed_but_clean_file_fails(self):
        self.write("list.txt", HEADER + "src/a/a.cpp\n")
        self.write("src/a/a.cpp", "// No std::filesystem any more.\nvoid f() {}\n")
        code, out = self.run_check()
        self.assertEqual(code, 1)
        self.assertIn("list.txt:2: src/a/a.cpp: the file has no ADR-0021 violation any more; remove the line", out)

    def test_listed_but_missing_file_fails(self):
        self.write("list.txt", HEADER + "src/a/gone.cpp\n")
        self.write("src/a/a.cpp", "void f() {}\n")
        code, out = self.run_check()
        self.assertEqual(code, 1)
        self.assertIn("src/a/gone.cpp: the file no longer exists; remove the line", out)

    def test_unsorted_list_fails(self):
        self.write("list.txt", HEADER + "src/b/b.cpp\nsrc/a/a.cpp\n")
        self.write("src/a/a.cpp", "std::mutex m;\n")
        self.write("src/b/b.cpp", "std::mutex m;\n")
        code, out = self.run_check()
        self.assertEqual(code, 1)
        self.assertIn("sorted", out)

    def test_the_clients_main_in_cmd_is_checked(self):
        self.write("list.txt", HEADER)
        self.write("cmd/jolt/main.cpp", "#include \"cli/main.hpp\"\nint main() { return ::isatty(1); }\n")
        self.write("src/cli/main.hpp", "#pragma once\n#include <filesystem>\n")
        code, out = self.run_check()
        self.assertEqual(code, 1)
        self.assertIn("cmd/jolt/main.cpp:2: call of ::isatty", out)
        self.assertIn("src/cli/main.hpp:2: #include <filesystem>", out)

    def test_header_no_source_includes_is_not_checked(self):
        # Someone's untracked work in progress, which nothing includes yet.
        self.write("list.txt", HEADER)
        self.write("src/a/a.cpp", "void f() {}\n")
        self.write("src/util/copy.hpp", "#include <filesystem>\n")
        code, out = self.run_check()
        self.assertEqual(code, 0, out)

    def test_files_given_as_arguments(self):
        self.write("list.txt", HEADER)
        self.write("tests/a/a_test.cpp", "#include \"sandbox/helper.hpp\"\n")
        self.write("tests/sandbox/helper.hpp", "inline int f() { return ::getpid(); }\n")
        self.write("tests/b/b_test.cpp", "std::thread t;\n")
        code, out = self.run_check("--output", os.path.join(self.root, "out.txt"),
                                   "tests/a/a_test.cpp", "tests/sandbox/helper.hpp")
        self.assertEqual(code, 1)
        self.assertIn("tests/sandbox/helper.hpp:1: call of ::getpid", out)
        self.assertNotIn("b_test", out)
        self.assertFalse(os.path.exists(os.path.join(self.root, "out.txt")))

    def test_staged_dependency_header_keeps_its_workspace_name(self):
        # The new Jolt passes jolt.lib's exported headers as their staged
        # copies in the job's dependency directory.
        self.write("list.txt", HEADER)
        self.write("src/a/a.cpp", "#include \"a/a.hpp\"\n")
        with tempfile.TemporaryDirectory() as jobs:
            staged = os.path.join(jobs, "deps", "linux-amd64-gcc", "jolt.lib", "headers", "src", "a", "a.hpp")
            os.makedirs(os.path.dirname(staged))
            with open(staged, "w") as f:
                f.write("#pragma once\nstd::mutex m;\n")
            code, out = self.run_check("src/a/a.cpp", staged)
        self.assertEqual(code, 1)
        self.assertIn("src/a/a.hpp:2: std::mutex", out)

    def test_summary_written_when_passing(self):
        self.write("list.txt", HEADER)
        self.write("src/a/a.cpp", "void f() {}\n")
        out_file = os.path.join(self.root, "out.txt")
        code, _ = self.run_check("--output", out_file)
        self.assertEqual(code, 0)
        with open(out_file) as f:
            self.assertEqual(f.read(), "ADR-0021: 1 files checked, 0 on the list of files not yet migrated\n")

    def test_shrink_removes_migrated_files(self):
        self.write("list.txt", HEADER + "src/a/a.cpp\nsrc/b/b.cpp\n")
        self.write("src/a/a.cpp", "void f() {}\n")
        self.write("src/b/b.cpp", "std::mutex m;\n")
        self.write("src/c/c.cpp", "std::mutex m;\n")
        code, out = self.run_check("--shrink")
        with open(self.allowlist) as f:
            self.assertEqual(f.read(), HEADER + "src/b/b.cpp\n")
        # A new file is never added: src/c/c.cpp still fails.
        self.assertEqual(code, 1)
        self.assertIn("src/c/c.cpp:1: std::mutex", out)


class CodeBase(unittest.TestCase):
    """ The check passes on the workspace it is in. """

    def test_workspace_passes(self):
        root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            code = check.main(["--root", root])
        self.assertEqual(code, 0, out.getvalue())


if __name__ == "__main__":
    unittest.main()
