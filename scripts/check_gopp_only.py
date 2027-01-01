#!/usr/bin/env python3
"""
Checks that Jolt's code in src/, tests/ and cmd/ reaches the operating
system only through go++ and makes no thread-blocking calls (ADR-0021).

It reports each violation as

    file:line: <what> (ADR-0021: use <go++ replacement>)

and exits with 1 if a file that isn't on the list of files not yet migrated
(scripts/gopp_only_allowlist.txt) has one. The list only shrinks: the check
also fails when a listed file no longer exists or no longer has a violation,
asking for its line to be removed. A new file is never added to it.

Which files it checks: the C++ files the builds compile, which are the
sources src/*/*.cpp, tests/*.cpp, tests/*/*.cpp and cmd/*/*.cpp (the
client's main), and the headers (src/*/*.hpp, tests/*/*.hpp, ...) that
those sources include, directly or through other headers. A header that no source includes, such as someone's
untracked work in progress, isn't checked. By default it finds the files
itself, relative to --root; the new Jolt's job, whose sandbox lets it read
only its inputs, passes them as arguments instead.

Before matching, comments and the contents of string and character literals
are blanked, so a comment that mentions std::filesystem doesn't count.

Python 3 standard library only.

Usage:
    python3 scripts/check_gopp_only.py                 # the check, as the builds run it
    python3 scripts/check_gopp_only.py --all           # also list the violations of listed files
    python3 scripts/check_gopp_only.py --shrink        # remove migrated files from the list
"""

import argparse
import glob
import os
import re
import sys

ALLOWLIST = "scripts/gopp_only_allowlist.txt"

# The patterns of the files the builds compile (build.jolt and jolt.build).
PATTERNS = ["src/*/*", "tests/*", "tests/*/*", "cmd/*/*"]
SOURCE_EXTS = {".cpp", ".cc", ".cxx", ".c"}
HEADER_EXTS = {".hpp", ".h", ".hh", ".hxx", ".ipp", ".inl", ".tpp"}
CXX_EXTS = SOURCE_EXTS | HEADER_EXTS

# The directories an include is looked up in after the including file's own
# directory: the include paths of jolt/lib (src) and jolt/tests (tests).
INCPATHS = ["src", "tests"]

# What to use instead, by kind (the ADR's table).
FS = "os, io/fs and path/filepath; paths are std::string"
FILEIO = "os::File, os::ReadFile, bufio, fmt::Fprintf(os::Stdout, ...)"
THREADS = "go, channels, select, sync, time::Sleep, context"
PROC = "os/exec, syscall::StartProcess with SysProcAttr"
OS = "os, syscall, net, os/signal"
TIME = "time::Now, time::Sleep"
# Homebrew's GCC has the wall clock for it.
CLOCK = "util::SteadyClock (util/clock.hpp)"
ENV = "os::Getenv, os::Setenv, os::Unsetenv, os::Environ"

# Headers whose every facility is ruled out. <mutex> and <shared_mutex> aren't
# among them: std::lock_guard, std::unique_lock and std::shared_lock work with
# go++'s sync::Mutex and sync::RWMutex, which include <mutex> for them
# (gopp/sync.hpp); std::mutex and std::shared_mutex themselves are flagged.
INCLUDES = {
    "filesystem": FS,
    "fstream": FILEIO,
    "iostream": FILEIO,
    "thread": THREADS,
    "condition_variable": THREADS,
    "semaphore": THREADS,
    "latch": THREADS,
    "barrier": THREADS,
    "future": THREADS,
}

STD_NAMES = {
    "filesystem": FS,
    "ifstream": FILEIO, "ofstream": FILEIO, "fstream": FILEIO, "filebuf": FILEIO,
    "basic_ifstream": FILEIO, "basic_ofstream": FILEIO, "basic_fstream": FILEIO, "basic_filebuf": FILEIO,
    "wifstream": FILEIO, "wofstream": FILEIO, "wfstream": FILEIO,
    "cout": FILEIO, "cerr": FILEIO, "clog": FILEIO, "cin": FILEIO,
    "wcout": FILEIO, "wcerr": FILEIO, "wclog": FILEIO, "wcin": FILEIO,
    "thread": THREADS, "jthread": THREADS, "async": THREADS,
    "mutex": THREADS, "recursive_mutex": THREADS, "timed_mutex": THREADS, "recursive_timed_mutex": THREADS,
    "shared_mutex": THREADS, "shared_timed_mutex": THREADS,
    "condition_variable": THREADS, "condition_variable_any": THREADS,
    "counting_semaphore": THREADS, "binary_semaphore": THREADS, "latch": THREADS, "barrier": THREADS,
}

# C stdio on files and the terminal. Formatting into memory (snprintf,
# std::format, std::to_chars) is allowed.
STDIO = ["fopen", "fdopen", "freopen", "fclose", "fread", "fwrite", "fgets", "fputs", "fputc", "fgetc", "fflush",
         "fprintf", "vfprintf", "printf", "vprintf", "puts", "putchar", "getline", "getchar", "fscanf", "scanf",
         "perror", "tmpfile", "popen", "pclose", "system"]

# libc and POSIX calls on files, processes, signals, sockets and devices.
POSIX = {
    PROC: ["fork", "vfork", "execve", "execv", "execvp", "execvpe", "execl", "execlp", "execle", "posix_spawn",
           "posix_spawnp", "waitpid", "wait", "wait4", "waitid"],
    TIME: ["sleep", "usleep", "nanosleep", "clock_nanosleep", "clock_gettime", "gmtime_r", "localtime_r", "time"],
    ENV: ["setenv", "unsetenv", "putenv", "getenv"],
    OS: ["open", "openat", "creat", "close", "read", "write", "pread", "pwrite", "readv", "writev", "lseek",
         "stat", "lstat", "fstat", "fstatat", "statx", "statvfs", "fstatvfs", "statfs", "fstatfs",
         "access", "faccessat", "chmod", "fchmod", "fchmodat", "chown", "fchown", "lchown", "mkdir", "mkdirat",
         "rmdir", "unlink", "unlinkat", "rename", "renameat", "renameat2", "link", "linkat", "symlink",
         "symlinkat", "readlink", "readlinkat", "realpath", "opendir", "fdopendir", "readdir", "closedir",
         "flock", "fcntl", "ioctl", "poll", "ppoll", "select", "pselect", "epoll_create", "epoll_create1",
         "epoll_ctl", "epoll_wait", "epoll_pwait", "fsync", "fdatasync", "ftruncate", "truncate",
         "posix_fadvise", "utimensat", "futimens", "mkfifo", "mknod", "pipe", "pipe2", "dup", "dup2", "dup3",
         "kill", "raise", "signal", "sigaction", "sigprocmask", "pthread_sigmask", "sigwaitinfo",
         "sigtimedwait", "sigsuspend", "socket", "socketpair", "connect", "bind", "listen", "accept",
         "accept4", "send", "recv", "sendto", "recvfrom", "sendmsg", "recvmsg", "setsockopt", "getsockopt",
         "getsockname", "getpeername", "shutdown", "getaddrinfo", "freeaddrinfo", "gethostname", "getifaddrs",
         "inet_pton", "inet_ntop", "mount", "umount", "umount2", "unshare", "setns", "pivot_root", "chdir",
         "fchdir", "chroot", "syscall", "prctl", "sched_getaffinity", "sched_setaffinity", "getrusage",
         "isatty", "tcgetattr", "tcsetattr", "cfmakeraw", "posix_openpt", "grantpt", "unlockpt", "ptsname",
         "_exit", "sysconf", "getpid", "getppid", "getuid", "geteuid", "getgid", "getegid", "mmap", "munmap",
         "memfd_create", "eventfd", "timerfd_create", "inotify_init1", "inotify_add_watch"],
}

# Names that are only flagged as global calls (::name), never as bare calls
# (name), because Jolt and go++ use the bare name for their own functions and
# members: see the test against the code base in
# scripts/test_check_gopp_only.py. A Jolt file that wants the libc function
# writes ::name, which is flagged.
GLOBAL_ONLY = {"accept", "bind", "connect", "kill", "link", "mkdir", "open", "raise", "read", "recv", "rename",
               "select", "send", "symlink", "write"}

# std:: names that aren't the libc function of the same name: std::getline
# reads a string from any stream (std::istringstream too), std::bind binds
# arguments.
STD_NOT_LIBC = {"getline", "bind"}

CALLS = {}
for name in STDIO:
    CALLS[name] = PROC if name in ("popen", "pclose", "system") else FILEIO
for replacement, names in POSIX.items():
    for name in names:
        CALLS[name] = replacement

# Tokens after which name( is a call, although they are identifiers.
KEYWORDS = {"return", "co_return", "co_await", "co_yield", "throw", "case", "else", "do", "not", "and", "or",
            "sizeof", "decltype", "noexcept", "if", "while", "for", "switch", "new", "delete"}

IDENT_CHARS = set("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_")


def strip(text, keep_strings=False):
    """
    The text with comments blanked, and with the contents of string and
    character literals blanked unless keep_strings; newlines are kept so that
    line numbers stay the same. Handles raw strings, literal prefixes and
    digit separators (1'000).
    """
    out = []
    i, n = 0, len(text)

    def blank(s):
        return "".join(c if c == "\n" else " " for c in s)

    while i < n:
        c = text[i]
        if c == "/" and i + 1 < n and text[i + 1] == "/":
            j = i
            while j < n and text[j] != "\n":
                if text[j] == "\\" and j + 1 < n and text[j + 1] == "\n":
                    j += 2
                    continue
                j += 1
            out.append(blank(text[i:j]))
            i = j
        elif c == "/" and i + 1 < n and text[i + 1] == "*":
            j = text.find("*/", i + 2)
            j = n if j < 0 else j + 2
            out.append(blank(text[i:j]))
            i = j
        elif c == '"' or c == "'":
            # The token this quote ends, back to its start: a prefix (u8, L,
            # R, u8R, ...) or a number with digit separators.
            k = i
            while k > 0 and (text[k - 1] in IDENT_CHARS or (text[k - 1] in ".'" and k - 2 >= 0
                                                             and text[k - 2] in IDENT_CHARS)):
                k -= 1
            token = text[k:i]
            if c == "'" and token and token[0].isdigit():
                out.append(c)  # digit separator
                i += 1
                continue
            if c == '"' and token.endswith("R") and token in ("R", "u8R", "uR", "UR", "LR"):
                m = re.compile(r'"([^()\\\s]{0,16})\(').match(text, i)
                if m:
                    end = text.find(")" + m.group(1) + '"', m.end())
                    end = n if end < 0 else end + len(m.group(1)) + 2
                    body = text[i:end]
                    out.append(body if keep_strings else '"' + blank(body[1:-1]) + '"')
                    i = end
                    continue
            j = i + 1
            while j < n and text[j] != c and text[j] != "\n":
                j += 2 if text[j] == "\\" else 1
            j = min(j + 1, n)
            body = text[i:j]
            out.append(body if keep_strings else c + blank(body[1:-1]) + (c if body.endswith(c) and len(body) > 1 else ""))
            i = j
        else:
            out.append(c)
            i += 1
    return "".join(out)


INCLUDE_RE = re.compile(r'^[ \t]*#[ \t]*include[ \t]*([<"])([^>"\n]+)[>"]', re.M)
STEADY_RE = re.compile(r"\bchrono\s*::\s*(steady_clock|high_resolution_clock)\b")
STD_RE = re.compile(r"\bstd\s*::\s*(?:(this_thread)\s*::\s*(sleep_for|sleep_until)|(" +
                    "|".join(sorted(STD_NAMES, key=len, reverse=True)) + r"))\b")
CALL_RE = re.compile(r"\b(" + "|".join(sorted(CALLS, key=len, reverse=True)) + r")\s*\(")


def line_of(text, pos):
    return text.count("\n", 0, pos) + 1


def previous_token(code, pos):
    """ The token that ends before pos, skipping whitespace, and where it starts. """
    j = pos
    while j > 0 and code[j - 1] in " \t\n\r":
        j -= 1
    if j == 0:
        return "", 0
    if code[j - 1] in IDENT_CHARS:
        k = j
        while k > 0 and code[k - 1] in IDENT_CHARS:
            k -= 1
        return code[k:j], k
    for op in ("::", "->", "&&"):
        if code[max(0, j - len(op)):j] == op:
            return op, j - len(op)
    return code[j - 1], j - 1


def libc_call(code, pos, name):
    """
    How name( at pos calls the libc function: "::" for ::name(, "std::" for
    std::name( (but std::getline and std::bind, which are other functions),
    "" for name(, or None if it isn't the libc function: a member (x.name(,
    x->name(), qualified by another namespace or class (os::name(,
    Foo<T>::name(), or a declaration (int name(, T* name(, Foo<T> name().
    """
    tok, at = previous_token(code, pos)
    if tok == "::":
        qual, _ = previous_token(code, at)
        if qual == "std":
            return None if name in STD_NOT_LIBC else "std::"
        # ::name( with no qualifier is the global function (return ::name().
        qualified = qual and (qual[0] in IDENT_CHARS and qual not in KEYWORDS or qual == ">")
        return None if qualified else "::"
    if name in GLOBAL_ONLY or tok in (".", "->", ">", "~"):
        return None
    if tok and tok[0] in IDENT_CHARS and not tok[0].isdigit():
        return "" if tok in KEYWORDS else None
    if tok in ("*", "&", "&&"):
        before, _ = previous_token(code, at)
        return None if before and (before[0] in IDENT_CHARS or before == ">") else ""
    return ""


def violations(text):
    """ The ADR-0021 violations in a C++ file's text: (line, what, replacement). """
    code = strip(text)
    found = []
    for m in include_matches(text, code):
        if m.group(1) == "<" and m.group(2).strip() in INCLUDES:
            found.append((line_of(text, m.start(2)), "#include <%s>" % m.group(2).strip(),
                          INCLUDES[m.group(2).strip()]))
    for m in STD_RE.finditer(code):
        if m.group(1):
            found.append((line_of(code, m.start()), "std::this_thread::" + m.group(2), THREADS))
        else:
            found.append((line_of(code, m.start()), "std::" + m.group(3), STD_NAMES[m.group(3)]))
    for m in STEADY_RE.finditer(code):
        found.append((line_of(code, m.start()), "std::chrono::" + m.group(1), CLOCK))
    for m in CALL_RE.finditer(code):
        name = m.group(1)
        prefix = libc_call(code, m.start(), name)
        if prefix is not None:
            found.append((line_of(code, m.start()), "call of %s%s" % (prefix, name), CALLS[name]))
    found.sort()
    # One report per line and kind of call.
    unique = []
    for v in found:
        if not unique or unique[-1] != v:
            unique.append(v)
    return unique


def include_matches(text, code=None):
    """
    The #include directives of a file's text, as INCLUDE_RE matches. The
    directive's path is read with string literals kept, but a directive counts
    only when its # is code, not text inside a (raw) string literal such as a
    test's generated source file.
    """
    code = strip(text) if code is None else code
    for m in INCLUDE_RE.finditer(strip(text, keep_strings=True)):
        if code[m.start() + m.group(0).index("#")] == "#":
            yield m


def includes(text):
    """ The quoted and angle-bracket includes of a file. """
    return [m.group(2).strip() for m in include_matches(text)]


def relpath(path, root):
    p = os.path.relpath(os.path.abspath(path), root)
    return p.replace(os.sep, "/")


STAGED_RE = re.compile(r"/((?:src/[^/]+|cmd/[^/]+|tests(?:/[^/]+)?)/[^/]+)$")


def workspace_name(path, root):
    """
    The path of a file relative to the workspace root. The new Jolt passes a
    file that a dependency exports, such as jolt.lib's headers src/*/*.hpp,
    as its staged copy in the job's dependency directory
    (.../deps/<config>/jolt.lib/headers/src/sec/token.hpp), which keeps the
    file's workspace path at its end.
    """
    name = relpath(os.path.join(root, path), root)
    if name.startswith("../"):
        m = STAGED_RE.search("/" + os.path.abspath(path).replace(os.sep, "/"))
        if m:
            return m.group(1)
    return name


def build_files(root):
    """ The files the builds compile, and the headers next to them. """
    files = []
    for pattern in PATTERNS:
        for p in glob.glob(os.path.join(root, pattern)):
            if os.path.isfile(p) and os.path.splitext(p)[1] in CXX_EXTS:
                files.append(relpath(p, root))
    return sorted(set(files))


def scanned_files(files, read):
    """
    The files of files that are checked: the sources, and the headers they
    include, directly or through other headers, looked up next to the
    including file and then in INCPATHS, among files.
    """
    known = set(files)
    todo = [f for f in files if os.path.splitext(f)[1] in SOURCE_EXTS]
    seen = set(todo)
    while todo:
        f = todo.pop()
        for inc in includes(read(f)):
            for base in [os.path.dirname(f)] + INCPATHS:
                cand = os.path.normpath(os.path.join(base, inc)).replace(os.sep, "/")
                if cand in known:
                    if cand not in seen:
                        seen.add(cand)
                        todo.append(cand)
                    break
    return sorted(seen)


def read_allowlist(path):
    entries = []
    with open(path, encoding="utf-8") as f:
        for number, line in enumerate(f, 1):
            line = line.strip()
            if line and not line.startswith("#"):
                entries.append((number, line))
    return entries


def main(argv=None):
    parser = argparse.ArgumentParser(description="ADR-0021: OS access only through go++, no blocking calls.")
    parser.add_argument("files", nargs="*",
                        help="the files of the build, relative to --root (default: found below --root)")
    parser.add_argument("--root", default=".", help="the workspace root (default: the current directory)")
    parser.add_argument("--allowlist", help="the list of files not yet migrated (default: %s)" % ALLOWLIST)
    parser.add_argument("--output", help="a file to write a one-line summary to when the check passes")
    parser.add_argument("--all", action="store_true", help="also print the violations of the listed files")
    parser.add_argument("--shrink", action="store_true",
                        help="remove the files that no longer have a violation, or no longer exist, from the list")
    parser.add_argument("--regenerate", action="store_true", help=argparse.SUPPRESS)
    args = parser.parse_args(argv)

    root = os.path.abspath(args.root)
    allowlist = args.allowlist or os.path.join(root, ALLOWLIST)
    allowlist_name = relpath(allowlist, root)
    # The workspace name of each file, and where to read it.
    where = {}
    for f in args.files or build_files(root):
        name = workspace_name(f, root)
        if os.path.splitext(name)[1] in CXX_EXTS:
            where[name] = os.path.join(root, f)
    files = sorted(where)

    texts = {}

    def read(f):
        if f not in texts:
            with open(where[f], encoding="utf-8", errors="replace") as fh:
                texts[f] = fh.read()
        return texts[f]

    listed = read_allowlist(allowlist)
    listed_names = [name for _, name in listed]
    scanned = scanned_files(files, read)
    # A listed file is checked too when no source includes it, so that the
    # list stays exact.
    scan = sorted(set(scanned) | (set(listed_names) & set(files)))
    found = {f: violations(read(f)) for f in scan}

    if args.regenerate or args.shrink:
        keep = sorted(f for f, v in found.items() if v)
        if args.shrink:
            keep = [f for f in listed_names if f in keep]
        header = []
        with open(allowlist, encoding="utf-8") as fh:
            for line in fh:
                if not line.startswith("#"):
                    break
                header.append(line)
        with open(allowlist, "w", encoding="utf-8") as fh:
            fh.writelines(header)
            fh.writelines(f + "\n" for f in keep)
        print("%s: %d files" % (allowlist_name, len(keep)))
        if args.regenerate:
            return 0

    failed = False
    on_list = set(listed_names)
    for f in scan:
        if found[f] and (f not in on_list or args.all):
            for line, what, use in found[f]:
                print("%s:%d: %s (ADR-0021: use %s)" % (f, line, what, use))
            failed = failed or f not in on_list
    if failed:
        print("ADR-0021: Jolt's code reaches the OS only through go++ and makes no thread-blocking calls "
              "(requirements/architecture/decisions/0021-gopp-only-no-blocking-calls.md). "
              "A new file is never added to %s." % allowlist_name)

    previous = ""
    for number, name in listed:
        where = "%s:%d: %s" % (allowlist_name, number, name)
        if name <= previous:
            print("%s: the list must be sorted and without duplicates" % where)
            failed = True
        previous = name
        # Only a file that isn't among the build's is probed: in the new
        # Jolt's sandbox the job may read nothing else.
        if name not in found and not os.path.exists(os.path.join(root, name)):
            print("%s: the file no longer exists; remove the line" % where)
            failed = True
        elif name not in found:
            print("%s: the file is not compiled by the build; remove the line" % where)
            failed = True
        elif not found[name]:
            print("%s: the file has no ADR-0021 violation any more; remove the line "
                  "(python3 scripts/check_gopp_only.py --shrink)" % where)
            failed = True

    if failed:
        return 1
    summary = "ADR-0021: %d files checked, %d on the list of files not yet migrated\n" % (len(scan), len(listed))
    if args.output:
        with open(args.output, "w", encoding="utf-8") as fh:
            fh.write(summary)
    sys.stdout.write(summary)
    return 0


if __name__ == "__main__":
    sys.exit(main())
