"""Tests of the install scripts, docs/install.sh and docs/install.ps1
(DIST-011), against releases made here: curl and Invoke-WebRequest are
replaced, so nothing is downloaded, and sudo and the programs that describe
the machine are, so nothing of the machine changes but, on Windows, the
user's PATH, which is put back.

.github/workflows/install.yml installs real releases with the scripts.

    python3 -m unittest discover -s scripts -p 'test_install.py'
"""

import hashlib
import io
import os
import re
import shutil
import subprocess
import sys
import tarfile
import tempfile
import textwrap
import unittest
import zipfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
RELEASES = "https://github.com/srand/jolt-v2/releases"
OLD, NEW = "2027.1.1", "2027.2.0"
PLATFORMS = ("linux-amd64", "macos-arm64")


def read(path):
    with open(path, "rb") as f:
        return f.read()


def write(path, data, mode=0o644):
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, "wb") as f:
        f.write(data if isinstance(data, bytes) else data.encode())
    os.chmod(path, mode)


def client(version, platform):
    return ("#!/bin/sh\necho jolt %s %s\n" % (version, platform)).encode()


class Release(unittest.TestCase):
    """A directory that holds the releases OLD and NEW by their URLs."""

    def setUp(self):
        self.tmp = os.path.realpath(tempfile.mkdtemp())
        self.addCleanup(shutil.rmtree, self.tmp, True)
        self.web = os.path.join(self.tmp, "web")
        for version in (OLD, NEW):
            sums = ""
            for platform in PLATFORMS:
                out = io.BytesIO()
                with tarfile.open(fileobj=out, mode="w:gz") as tar:
                    info = tarfile.TarInfo("jolt")
                    data = client(version, platform)
                    info.size, info.mode = len(data), 0o755
                    tar.addfile(info, io.BytesIO(data))
                sums += self.publish(version, "jolt-%s-%s.tar.gz" % (version, platform), out.getvalue())
            out = io.BytesIO()
            with zipfile.ZipFile(out, "w") as z:
                z.writestr("jolt.exe", client(version, "windows-amd64"))
            sums += self.publish(version, "jolt-%s-windows-amd64.zip" % version, out.getvalue())
            write(self.file(version, "SHA256SUMS"), sums)
        write(os.path.join(self.web, "latest", "download", "SHA256SUMS"), sums)

    def file(self, version, name):
        return os.path.join(self.web, "download", "v" + version, name)

    def publish(self, version, name, data):
        write(self.file(version, name), data)
        return "%s  %s\n" % (hashlib.sha256(data).hexdigest(), name)

    def drop_checksum(self, name):
        for path in (self.file(NEW, "SHA256SUMS"), os.path.join(self.web, "latest", "download", "SHA256SUMS")):
            write(path, "".join(l for l in read(path).decode().splitlines(True) if name not in l))


@unittest.skipIf(sys.platform == "win32", "install.sh is for Linux and macOS")
class InstallSh(Release):
    def setUp(self):
        super().setUp()
        self.home = os.path.join(self.tmp, "home")
        self.bin = os.path.join(self.tmp, "bin")
        self.log = os.path.join(self.tmp, "log")
        os.makedirs(self.home)
        os.makedirs(self.bin)
        self.default = os.path.join(self.home, ".local", "bin")
        # The whole PATH: these programs of the machine and the fakes.
        for name in ("sh", "sed", "tr", "cut", "head", "rm", "mv", "mkdir", "mktemp", "chmod", "tar", "gzip",
                     "grep", "readlink", "env", "cat", "touch", "install", "sha256sum", "shasum", "perl"):
            path = shutil.which(name)
            if path:
                os.symlink(path, os.path.join(self.bin, name))
        self.fake("curl", """
            for url; do :; done
            echo "curl $url" >> "$LOG"
            file=$WEB/${url#%s/}
            if [ -n "${BREAK:-}" ] && [ "${url%%%%.tar.gz}" != "$url" ]; then head -c 20 "$file"; exit 56; fi
            [ -f "$file" ] || { echo "curl: (22) 404" >&2; exit 22; }
            cat "$file"
            """ % RELEASES)
        self.machine("Linux", "x86_64")
        self.fake("id", "echo 1000")
        for name in ("newuidmap", "newgidmap"):
            self.fake(name, "")

    def fake(self, name, script):
        path = os.path.join(self.bin, name)
        if os.path.lexists(path):
            os.remove(path)
        write(path, "#!%s\n%s" % (shutil.which("sh"), textwrap.dedent(script)), 0o755)

    def machine(self, system, processor, macos="15.1", translated=0):
        self.fake("uname", 'case $1 in -s) echo %s ;; -m) echo %s ;; esac' % (system, processor))
        self.fake("sw_vers", "echo " + macos)
        self.fake("sysctl", "echo %d" % translated)

    def apparmor(self, restricted):
        """Whether the kernel restricts user namespaces, as /proc says."""
        self.fake("cat", """
            if [ "${1:-}" = /proc/sys/kernel/apparmor_restrict_unprivileged_userns ]; then echo %d; exit; fi
            exec %s "$@"
            """ % (restricted, shutil.which("cat")))

    def sudo(self, script="""
            [ "$1" = -n ] && shift
            [ "$1" = true ] && exit
            echo "sudo $*" >> "$LOG"
            [ "$1" = install ] && cat "$4" >> "$LOG"
            case $* in *shadow*|*uidmap) for p in newuidmap newgidmap; do echo > "$BIN/$p"; chmod 755 "$BIN/$p"; done ;; esac
            exit 0
            """):
        self.fake("sudo", script)

    def run_script(self, path=None, **env):
        e = {"HOME": self.home, "PATH": path or self.bin, "WEB": self.web, "LOG": self.log, "BIN": self.bin}
        e.update(env)
        # As "curl | sh" does, and with no terminal to ask on.
        return subprocess.run([os.path.join(self.bin, "sh")], input=read(os.path.join(ROOT, "docs", "install.sh")),
                              env=e, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, cwd=self.tmp,
                              start_new_session=True, timeout=60)

    def install(self, **env):
        p = self.run_script(**env)
        out = p.stdout.decode()
        self.assertEqual(p.returncode, 0, out)
        return out

    def refuse(self, **env):
        p = self.run_script(**env)
        out = p.stdout.decode()
        self.assertNotEqual(p.returncode, 0, out)
        self.assertIn("error: ", out)
        return out

    def logged(self):
        return read(self.log).decode() if os.path.exists(self.log) else ""

    def assertInstalled(self, version, platform="linux-amd64", directory=None):
        directory = directory or self.default
        self.assertEqual(read(os.path.join(directory, "jolt")), client(version, platform))
        self.assertTrue(os.access(os.path.join(directory, "jolt"), os.X_OK))
        self.assertEqual(os.listdir(directory), ["jolt"])  # no temporary file

    def assertNothingInstalled(self):
        self.assertFalse(os.path.exists(os.path.join(self.default, "jolt")))

    def test_S01_newest_release_on_linux(self):
        out = self.install()
        self.assertInstalled(NEW)
        self.assertIn("Installed Jolt %s as %s/jolt" % (NEW, self.default), out)

    def test_S01_newest_release_on_macos(self):
        self.machine("Darwin", "arm64")
        self.install()
        self.assertInstalled(NEW, "macos-arm64")

    def test_rule5_apple_silicon_under_rosetta(self):
        self.machine("Darwin", "x86_64", translated=1)
        self.install()
        self.assertInstalled(NEW, "macos-arm64")

    def test_rule3_wget_in_place_of_curl(self):
        os.rename(os.path.join(self.bin, "curl"), os.path.join(self.bin, "wget"))
        self.install()
        self.assertInstalled(NEW)

    def test_rule3_missing_programs_are_named(self):
        os.remove(os.path.join(self.bin, "tar"))
        self.assertIn("tar is needed", self.refuse())
        os.remove(os.path.join(self.bin, "curl"))
        self.assertIn("curl or wget is needed", self.refuse())
        self.assertNothingInstalled()

    def test_S03_chosen_version_and_directory(self):
        directory = os.path.join(self.tmp, "a new", "directory")
        self.install(JOLT_VERSION=OLD, JOLT_INSTALL_DIR=directory)
        self.assertInstalled(OLD, directory=directory)
        self.assertNothingInstalled()

    def test_S04_version_never_released(self):
        self.assertIn("Is 2027.1.99 a release", self.refuse(JOLT_VERSION="2027.1.99"))
        self.assertIn("isn't a version", self.refuse(JOLT_VERSION="../x"))
        self.assertNothingInstalled()

    def test_S05_archive_that_differs_is_refused(self):
        self.install(JOLT_VERSION=OLD)
        name = "jolt-%s-linux-amd64.tar.gz" % NEW
        data = bytearray(read(self.file(NEW, name)))
        data[-1] ^= 1
        write(self.file(NEW, name), bytes(data))
        self.assertIn("SHA-256 of " + name, self.refuse())
        self.assertInstalled(OLD)

    def test_S05_archive_without_checksum_is_refused(self):
        self.install(JOLT_VERSION=OLD)
        name = "jolt-%s-linux-amd64.tar.gz" % NEW
        self.drop_checksum(name)
        self.assertIn("no checksum for " + name, self.refuse())
        self.assertInstalled(OLD)

    def test_S06_machines_without_a_client(self):
        for system, processor, macos, found in (
                ("Linux", "aarch64", "", "linux-arm64"),
                ("Darwin", "x86_64", "15.1", "macos-amd64"),
                ("Darwin", "arm64", "14.7.1", "macOS 14.7.1"),
                ("FreeBSD", "amd64", "", "freebsd-amd64")):
            with self.subTest(found):
                self.machine(system, processor, macos)
                out = self.refuse()
                self.assertIn(found, out)
                self.assertIn("linux-amd64, macos-arm64 and windows-amd64", out)
                self.assertEqual(self.logged(), "")
                self.assertNothingInstalled()

    def test_S07_running_again_upgrades(self):
        self.install(JOLT_VERSION=OLD)
        self.install()
        self.assertInstalled(NEW)

    def test_S08_broken_download_keeps_the_old_program(self):
        self.install(JOLT_VERSION=OLD)
        url = "%s/download/v%s/jolt-%s-linux-amd64.tar.gz" % (RELEASES, NEW, NEW)
        self.assertIn(url, self.refuse(BREAK="1"))
        self.assertInstalled(OLD)

    def test_rule2_script_cut_off_does_nothing(self):
        script = read(os.path.join(ROOT, "docs", "install.sh"))
        self.assertTrue(script.endswith(b"\nmain\n"))
        for size in range(0, len(script) - len(b"main\n"), 997):
            subprocess.run([os.path.join(self.bin, "sh")], input=script[:size], env={"PATH": self.bin, "LOG": self.log},
                           stderr=subprocess.DEVNULL, stdout=subprocess.DEVNULL, timeout=60)
        self.assertEqual(self.logged(), "")

    def test_S09_directory_not_on_path(self):
        write(os.path.join(self.home, ".bashrc"), "# mine\n")
        self.assertIn('export PATH="%s:$PATH"' % self.default, self.install())
        self.assertEqual(read(os.path.join(self.home, ".bashrc")), b"# mine\n")
        self.assertEqual(sorted(os.listdir(self.home)), [".bashrc", ".local"])
        self.assertNotIn("export PATH", self.run_script(path=self.bin + ":" + self.default).stdout.decode())

    def test_S11_another_jolt_comes_first(self):
        self.fake("jolt", "echo legacy")
        before = read(os.path.join(self.bin, "jolt"))
        out = self.install(path=self.bin + ":" + self.default)
        self.assertIn("another jolt comes first on PATH: %s/jolt" % self.bin, out)
        self.assertEqual(read(os.path.join(self.bin, "jolt")), before)

    def test_S12_profile_with_sudo(self):
        self.apparmor(True)
        self.sudo()
        self.install()
        log = self.logged()
        profile = "/etc/apparmor.d/jolt"
        if os.path.exists(profile):  # the machine's own
            profile += re.sub(r"[^A-Za-z0-9_-]", ".", self.default + "/jolt")
        self.assertRegex(log, r"sudo install -m 644 \S+ %s\n" % re.escape(profile))
        self.assertIn("sudo apparmor_parser -r %s\n" % profile, log)
        self.assertIn('profile "%s/jolt" flags=(unconfined) {' % self.default, log)
        self.assertNotIn("apt-get", log)
        self.assertInstalled(NEW)

    def test_S12_profile_that_does_not_load_is_removed(self):
        self.apparmor(True)
        self.sudo("""
            [ "$1" = -n ] && shift
            echo "sudo $*" >> "$LOG"
            [ "$1" != apparmor_parser ]
            """)
        self.assertIn("builds fail until it is", self.install())
        self.assertRegex(self.logged(), r"sudo rm -f /etc/apparmor.d/jolt")
        self.assertInstalled(NEW)

    def test_rule10_profile_is_the_repository_s(self):
        def rules(text):
            lines = [l for l in text.splitlines() if l.strip() and not l.lstrip().startswith("#")]
            return [re.sub(r"^profile \S+", "profile PATH", l) for l in lines]

        script = read(os.path.join(ROOT, "docs", "install.sh")).decode()
        embedded = re.search(r"apparmor_profile\(\) \{\n  cat <<END\n(.*?)\nEND\n", script, re.S).group(1)
        self.assertEqual(rules(embedded), rules(read(os.path.join(ROOT, "packaging", "apparmor", "jolt")).decode()))

    def test_rule10_nothing_missing_runs_no_sudo(self):
        self.apparmor(False)
        self.sudo()
        self.install()
        self.assertNotIn("sudo", self.logged())

    def without_uidmap(self):
        for name in ("newuidmap", "newgidmap"):
            os.remove(os.path.join(self.bin, name))

    def test_S15_uidmap(self):
        self.apparmor(False)
        self.without_uidmap()
        self.sudo()
        for manager, command in (
                ("apt-get", "env DEBIAN_FRONTEND=noninteractive apt-get install -y uidmap"),
                ("dnf", "dnf install -y shadow-utils"),
                ("pacman", "pacman -S --noconfirm shadow"),
                ("zypper", "zypper --non-interactive install shadow"),
                ("apk", "apk add --no-cache shadow-uidmap")):
            with self.subTest(manager):
                self.fake(manager, "")
                self.assertIn("rule.oci.build needs them", self.install())
                self.assertIn("sudo %s\n" % command, self.logged())
                os.remove(os.path.join(self.bin, manager))
                self.without_uidmap()

    def test_S15_old_package_lists(self):
        self.apparmor(False)
        self.without_uidmap()
        self.fake("apt-get", "")
        self.sudo("""
            [ "$1" = -n ] && shift
            [ "$1" = true ] && exit
            echo "sudo $*" >> "$LOG"
            [ "$2" = update ] && { touch "$LOG.lists"; exit; }
            [ -e "$LOG.lists" ] || exit 100
            for p in newuidmap newgidmap; do echo > "$BIN/$p"; chmod 755 "$BIN/$p"; done
            """)
        self.assertNotIn("warning", self.install())
        self.assertIn("sudo apt-get update\n", self.logged())

    def test_rule11_package_without_the_programs(self):
        self.apparmor(False)
        self.without_uidmap()
        self.fake("dnf", "")
        self.sudo("exit 0")
        self.assertIn("sudo dnf install -y shadow-utils", self.install())

    def test_S15_unknown_package_manager(self):
        self.apparmor(False)
        self.without_uidmap()
        self.sudo()
        self.assertIn("newuidmap and newgidmap aren't on your PATH", self.install())
        self.assertNotIn("sudo", self.logged())

    def test_S16_root_steps_that_cannot_be_done(self):
        self.apparmor(True)
        self.without_uidmap()
        self.fake("apt-get", "")
        for obstacle in ("no sudo", "a password and no terminal"):
            with self.subTest(obstacle):
                if obstacle != "no sudo":
                    self.sudo('[ "$1" = -n ] && exit 1; echo "sudo $*" >> "$LOG"; exec sleep 50')
                out = self.install()
                self.assertInstalled(NEW)
                self.assertIn('profile "%s/jolt" flags=(unconfined) {' % self.default, out)
                self.assertIn("sudo apparmor_parser -r '/etc/apparmor.d/jolt", out)
                self.assertIn("sudo env DEBIAN_FRONTEND=noninteractive apt-get install -y uidmap", out)
                self.assertNotIn("sudo", self.logged())


@unittest.skipUnless(sys.platform == "win32", "install.ps1 is for Windows")
class InstallPs1(Release):
    shells = [s for s in ("powershell", "pwsh") if shutil.which(s)]

    def setUp(self):
        super().setUp()
        import winreg
        self.winreg = winreg
        with winreg.OpenKey(winreg.HKEY_CURRENT_USER, "Environment") as key:
            try:
                self.saved = winreg.QueryValueEx(key, "Path")
            except FileNotFoundError:
                self.saved = None
        self.addCleanup(self.restore)
        self.dir = os.path.join(self.tmp, "a new", "directory")
        self.program = os.path.join(self.dir, "jolt.exe")

    def restore(self):
        if self.saved:
            self.set_path(*self.saved)
            return
        with self.winreg.OpenKey(self.winreg.HKEY_CURRENT_USER, "Environment", 0, self.winreg.KEY_SET_VALUE) as key:
            try:
                self.winreg.DeleteValue(key, "Path")
            except FileNotFoundError:
                pass

    def set_path(self, value, kind):
        with self.winreg.OpenKey(self.winreg.HKEY_CURRENT_USER, "Environment", 0, self.winreg.KEY_SET_VALUE) as key:
            self.winreg.SetValueEx(key, "Path", 0, kind, value)

    def user_path(self):
        with self.winreg.OpenKey(self.winreg.HKEY_CURRENT_USER, "Environment") as key:
            return self.winreg.QueryValueEx(key, "Path")

    def run_script(self, shell, after="", times=1, **env):
        prelude = """
            function Invoke-WebRequest([switch] $UseBasicParsing, $Uri, $OutFile) {
                $file = $Uri.Replace('%s', $env:WEB)
                if (-not (Test-Path $file)) { throw '404' }
                Copy-Item $file $OutFile
                if ($env:BREAK -and $file -like '*.zip') { throw 'broken' }
            }
            """ % RELEASES
        script = os.path.join(ROOT, "docs", "install.ps1")
        command = prelude + ("Get-Content -Raw '%s' | Invoke-Expression\n" % script) * times + after
        e = dict(os.environ, WEB=self.web, JOLT_INSTALL_DIR=self.dir)
        e.pop("PSModulePath", None)  # each shell's own
        e.update(env)
        p = subprocess.run([shell, "-NoProfile", "-ExecutionPolicy", "Bypass", "-Command", command], env=e,
                           stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=120)
        # An error is wrapped to the console's width.
        return p.returncode, re.sub(r"\s*\r?\n[\s|]*", " ", p.stdout.decode(errors="replace"))

    def each(self):
        for shell in self.shells:
            with self.subTest(shell):
                shutil.rmtree(os.path.dirname(self.dir), True)
                yield shell

    def install(self, shell, **kw):
        code, out = self.run_script(shell, **kw)
        self.assertEqual(code, 0, out)
        return out

    def refuse(self, shell, **kw):
        code, out = self.run_script(shell, **kw)
        self.assertNotEqual(code, 0, out)
        return out

    def assertInstalled(self, version):
        self.assertEqual(read(self.program), client(version, "windows-amd64"))
        self.assertEqual(os.listdir(self.dir), ["jolt.exe"])

    def test_S03_S07_versions_directory_and_upgrade(self):
        for shell in self.each():
            self.install(shell, JOLT_VERSION=OLD)
            self.assertInstalled(OLD)
            self.assertIn("Installed Jolt %s as %s" % (NEW, self.program), self.install(shell))
            self.assertInstalled(NEW)

    def test_S04_S13_failure_exits_non_zero_and_keeps_the_session(self):
        for shell in self.each():
            self.assertIn("2027.1.99", self.refuse(shell, JOLT_VERSION="2027.1.99"))
            self.assertFalse(os.path.exists(self.program))
            # A script that exited would end the session before the last line.
            p = subprocess.run([shell, "-NoProfile", "-Command", "-"], stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                               input=("Get-Content -Raw '%s' | Invoke-Expression\n\n'still ' + 'open'\n"
                                      % os.path.join(ROOT, "docs", "install.ps1")).encode(),
                               env=dict({k: v for k, v in os.environ.items() if k != "PSModulePath"},
                                        JOLT_VERSION="x"), timeout=120)
            self.assertIn(b"still open", p.stdout)

    def test_S05_S08_bad_archives_keep_the_old_program(self):
        name = "jolt-%s-windows-amd64.zip" % NEW
        for shell in self.each():
            self.install(shell, JOLT_VERSION=OLD)
            self.assertIn(name, self.refuse(shell, BREAK="1"))
            self.assertInstalled(OLD)
            good = read(self.file(NEW, name))
            write(self.file(NEW, name), good[:-1] + b"x")
            self.assertIn(name, self.refuse(shell))
            self.assertInstalled(OLD)
            write(self.file(NEW, name), good)
        self.drop_checksum(name)
        for shell in self.shells:
            self.assertIn(name, self.refuse(shell))
            self.assertInstalled(OLD)

    def test_rule8_program_in_use_is_kept(self):
        for shell in self.each():
            os.makedirs(self.dir)
            shutil.copy(os.path.join(os.environ["SystemRoot"], "System32", "PING.EXE"), self.program)
            before = read(self.program)
            p = subprocess.Popen([self.program, "-n", "100", "127.0.0.1"], stdout=subprocess.DEVNULL)
            try:
                self.assertIn("Is jolt running", self.refuse(shell))
                self.assertEqual(read(self.program), before)
                self.assertEqual(os.listdir(self.dir), ["jolt.exe"])
            finally:
                p.kill()
                p.wait()

    def test_S10_path_gets_the_directory_once(self):
        for shell in self.each():
            self.set_path(r"%USERPROFILE%\mine;", self.winreg.REG_EXPAND_SZ)
            out = self.install(shell, times=2, after="(Get-Command jolt).Source")
            self.assertEqual(self.user_path(), (r"%USERPROFILE%\mine;" + self.dir, self.winreg.REG_EXPAND_SZ))
            self.assertIn(self.program, out.split("Installed")[-1].split(" as ", 1)[1])

    def test_S11_another_jolt_comes_first(self):
        for shell in self.each():
            other = os.path.join(self.tmp, "other")
            write(os.path.join(other, "jolt.exe"), "legacy")
            out = self.install(shell, PATH=other + ";" + os.environ["PATH"])
            self.assertIn("another jolt comes first on PATH", out)


if __name__ == "__main__":
    unittest.main()
