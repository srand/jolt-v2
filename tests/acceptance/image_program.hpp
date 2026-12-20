// The program of the images that the tests of SANDBOX-008 build, by the
// name it is run as: python3 writes a report of what it sees to its last
// but one argument, or, run as a Python job (DSL-025), to report.txt in its
// ${out}; gcc, g++ and ar act as a toolchain of version 13.2.0 that writes
// text for objects, archives and programs; go acts as go 1.22.5 with its
// GOROOT at /usr/lib/go, and rustc and cargo as rust 1.80.0 with its
// sysroot at /usr (run as <dir>/bin/go or <dir>/bin/rustc outside /usr, as
// outside an image, GOROOT and the sysroot are <dir>), which write text for programs, list the packages of the
// module or the workspace in their directory, and report their tests as
// passing, with one more test skipped (go) or ignored (cargo) whose message
// names the program and the environment it ran with; zig acts as zig
// 0.14.1, whose build-exe writes text for the program naming itself, the
// target and its cache directories, and whose test reports one passing
// test; app prints "app ran". The tests build it with rule.cxx.executable, linked statically, so that
// it runs in any image.
#pragma once

namespace jolt::testing {

inline const char* ImageProgramSource = R"C(#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/wait.h>
#include <unistd.h>

static const char* base(const char* p) {
    const char* s = strrchr(p, '/');
    return s ? s + 1 : p;
}

/* For a program run as <dir>/bin/<name> outside /usr, as outside an image:
   <dir>, and 1; otherwise 0. */
static int installed_at(const char* argv0, char* out, size_t size) {
    if (argv0[0] != '/' || !strncmp(argv0, "/usr/", 5)) return 0;
    snprintf(out, size, "%s", argv0);
    for (int k = 0; k < 2; ++k) {
        char* s = strrchr(out, '/');
        if (!s || s == out) return 0;
        *s = 0;
    }
    return 1;
}

/* python3 -m pytest <program> <report> <host path> */
static int python(int argc, char** argv) {
    if (argc != 6) {
        fprintf(stderr, "python3: %d arguments\n", argc);
        return 2;
    }
    FILE* r = fopen(argv[4], "w");
    if (!r) {
        perror(argv[4]);
        return 1;
    }
    fprintf(r, "run: %s %s %s %s\n", argv[0], argv[1], argv[2], argv[3]);
    /* Whether / is read-only, without trying to write it, which would
       break a sandbox rule (SANDBOX-001 rule 6). */
    struct statvfs vfs;
    fprintf(r, "root: %s\n", statvfs("/", &vfs) == 0 && (vfs.f_flag & ST_RDONLY) ? "read-only" : "writable");
    struct stat st;
    fprintf(r, "host: %s\n", stat(argv[5], &st) == 0 ? "visible" : "missing");
    const char* v = getenv("IMAGE_VAR");
    fprintf(r, "IMAGE_VAR: %s\n", v ? v : "(unset)");
    fprintf(r, "PATH: %s\n", getenv("PATH"));
    fprintf(r, "USER: %s\n", getenv("USER"));
    const char* lang = getenv("LANG");
    const char* tz = getenv("TZ");
    fprintf(r, "LANG: %s\nTZ: %s\n", lang ? lang : "(unset)", tz ? tz : "(unset)");
    /* The users /etc/passwd lists (SANDBOX-008 S10). */
    FILE* pw = fopen("/etc/passwd", "r");
    fprintf(r, "users:");
    if (pw) {
        char l[1024];
        while (fgets(l, sizeof l, pw)) {
            char* c = strchr(l, ':');
            if (c) {
                *c = 0;
                fprintf(r, " %s", l);
            }
        }
        fclose(pw);
    } else {
        fprintf(r, " (no /etc/passwd)");
    }
    fprintf(r, "\n");
    int p[2];
    if (pipe(p) != 0) return 1;
    pid_t pid = fork();
    if (pid == 0) {
        dup2(p[1], 1);
        close(p[0]);
        execl(argv[3], argv[3], (char*)0);
        _exit(127);
    }
    close(p[1]);
    char buf[256];
    ssize_t n = read(p[0], buf, sizeof buf - 1);
    if (n < 0) n = 0;
    buf[n] = 0;
    int ws = 0;
    waitpid(pid, &ws, 0);
    fprintf(r, "program: %s", buf);
    fclose(r);
    return 0;
}

/* python3 -I -S -B <bootstrap> <values> <cpus> code <code> <label>: a Python
   job (DSL-025), which writes report.txt to its ${out}, as the values file
   gives it: "Gout", "P1", "r<path>". */
static int python_job(int argc, char** argv) {
    if (argc < 7) return 2;
    FILE* v = fopen(argv[5], "r");
    if (!v) {
        perror(argv[5]);
        return 1;
    }
    char line[4096], out[4096] = "";
    int state = 0;
    while (fgets(line, sizeof line, v)) {
        line[strcspn(line, "\n")] = 0;
        if (state == 0 && !strcmp(line, "Gout")) state = 1;
        else if (state == 1) state = 2;
        else if (state == 2) {
            snprintf(out, sizeof out, "%s", line + 1);
            break;
        }
    }
    fclose(v);
    if (!out[0]) {
        fprintf(stderr, "python3: no out in %s\n", argv[5]);
        return 1;
    }
    char file[4200];
    snprintf(file, sizeof file, "%s/report.txt", out);
    FILE* r = fopen(file, "w");
    if (!r) {
        perror(file);
        return 1;
    }
    fprintf(r, "python job: %s %s %s %s\n", argv[0], argv[1], argv[2], argv[3]);
    const char* iv = getenv("IMAGE_VAR");
    fprintf(r, "IMAGE_VAR: %s\n", iv ? iv : "(unset)");
    fprintf(r, "PATH: %s\n", getenv("PATH"));
    fclose(r);
    return 0;
}

/* Whether a file name is a Go file, a test file if tests. */
static int is_go(const char* name, int tests) {
    size_t n = strlen(name);
    int test = n > 8 && !strcmp(name + n - 8, "_test.go");
    return n > 3 && !strcmp(name + n - 3, ".go") && test == tests;
}

static int has_go(const char* dir) {
    DIR* d = opendir(dir[0] ? dir : ".");
    if (!d) return 0;
    int found = 0;
    struct dirent* e;
    while ((e = readdir(d))) found = found || is_go(e->d_name, 0) || is_go(e->d_name, 1);
    closedir(d);
    return found;
}

/* The packages of a pattern in the module of the current directory,
   example.com/svc, as directories relative to it ("" for its own): ".",
   "./<dir>", "example.com/svc", "example.com/svc/<dir>", or "./...", the
   module's directory if it has Go files and each directory below it that
   has. */
static int packages(const char* pattern, char dirs[][256], int max) {
    int n = 0;
    const char* rel = 0;
    if (!strcmp(pattern, ".") || !strcmp(pattern, "example.com/svc")) rel = "";
    else if (!strncmp(pattern, "./", 2) && strcmp(pattern, "./...")) rel = pattern + 2;
    else if (!strncmp(pattern, "example.com/svc/", 16) && strcmp(pattern, "example.com/svc/...")) rel = pattern + 16;
    if (rel) {
        if (max > 0) snprintf(dirs[n++], 256, "%s", rel);
        return n;
    }
    if (max > 0 && has_go("")) dirs[n++][0] = 0;
    DIR* d = opendir(".");
    if (!d) return n;
    struct dirent* e;
    while (n < max && (e = readdir(d))) {
        struct stat st;
        if (e->d_name[0] == '.' || stat(e->d_name, &st) != 0 || !S_ISDIR(st.st_mode) || !has_go(e->d_name)) continue;
        snprintf(dirs[n++], 256, "%s", e->d_name);
    }
    closedir(d);
    return n;
}

/* The packages of a go list or go test command line's patterns: its
   arguments that aren't flags or -run's value. */
static int patterns(int argc, char** argv, char dirs[][256], int max) {
    int n = 0;
    for (int k = 2; k < argc; ++k) {
        if (!strcmp(argv[k], "-run")) {
            ++k;
            continue;
        }
        if (argv[k][0] != '-') n += packages(argv[k], dirs + n, max - n);
    }
    return n;
}

static void import_path(const char* rel, char* out, size_t size) {
    if (rel[0]) snprintf(out, size, "example.com/svc/%s", rel);
    else snprintf(out, size, "example.com/svc");
}

/* The Go files of a package's directory, its test files if tests, as a
   JSON array. */
static void go_files(const char* rel, int tests) {
    putchar('[');
    DIR* d = opendir(rel[0] ? rel : ".");
    int first = 1;
    struct dirent* e;
    while (d && (e = readdir(d))) {
        if (!is_go(e->d_name, tests)) continue;
        printf("%s\"%s\"", first ? "" : ",", e->d_name);
        first = 0;
    }
    if (d) closedir(d);
    putchar(']');
}

/* go test -json: each func Test<name> of a package's test files passes,
   and TestStandIn is skipped with the go and the environment it ran with
   as its message. */
static int go_test(int argc, char** argv) {
    char dirs[64][256];
    int n = patterns(argc, argv, dirs, 64);
    const char* cc = getenv("CC");
    for (int p = 0; p < n; ++p) {
        char pkg[512];
        import_path(dirs[p], pkg, sizeof pkg);
        DIR* d = opendir(dirs[p][0] ? dirs[p] : ".");
        struct dirent* e;
        while (d && (e = readdir(d))) {
            if (!is_go(e->d_name, 1)) continue;
            char file[600];
            snprintf(file, sizeof file, "%.255s%s%.255s", dirs[p], dirs[p][0] ? "/" : "", e->d_name);
            FILE* f = fopen(file, "r");
            char line[1024], name[256];
            while (f && fgets(line, sizeof line, f)) {
                if (strncmp(line, "func Test", 9) || sscanf(line + 5, "%255[A-Za-z0-9_]", name) != 1) continue;
                printf("{\"Action\":\"run\",\"Package\":\"%s\",\"Test\":\"%s\"}\n", pkg, name);
                printf("{\"Action\":\"pass\",\"Package\":\"%s\",\"Test\":\"%s\",\"Elapsed\":0}\n", pkg, name);
            }
            if (f) fclose(f);
        }
        if (d) closedir(d);
        printf("{\"Action\":\"output\",\"Package\":\"%s\",\"Test\":\"TestStandIn\",\"Output\":\"%s for %s/%s, CGO_ENABLED=%s, CC=%s\"}\n", pkg, argv[0],
               getenv("GOOS"), getenv("GOARCH"), getenv("CGO_ENABLED"), cc ? cc : "(unset)");
        printf("{\"Action\":\"skip\",\"Package\":\"%s\",\"Test\":\"TestStandIn\",\"Elapsed\":0}\n", pkg);
        printf("{\"Action\":\"pass\",\"Package\":\"%s\",\"Elapsed\":0}\n", pkg);
    }
    return 0;
}

/* What $CC -dumpfullversion prints, run as cgo runs it. */
static void cc_version(const char* cc, char* out, size_t size) {
    snprintf(out, size, "(none)");
    int p[2];
    if (!cc || pipe(p) != 0) return;
    pid_t pid = fork();
    if (pid == 0) {
        dup2(p[1], 1);
        close(p[0]);
        execl(cc, cc, "-dumpfullversion", (char*)0);
        _exit(127);
    }
    close(p[1]);
    ssize_t n = read(p[0], out, size - 1);
    close(p[0]);
    int ws = 0;
    waitpid(pid, &ws, 0);
    if (n <= 0 || !WIFEXITED(ws) || WEXITSTATUS(ws) != 0) {
        snprintf(out, size, "(failed)");
        return;
    }
    out[n] = 0;
    out[strcspn(out, "\n")] = 0;
}

/* go env GOROOT GOVERSION; go list ... <patterns>: their packages in the
   module of the current directory, example.com/svc; go test -json ...
   <patterns>; go build ... -o <program>, which with CGO_ENABLED=1 runs
   $CC; go build ... without -o, which writes $GOCACHE/README. */
static int go(int argc, char** argv) {
    if (argc < 2) return 2;
    if (!strcmp(argv[1], "env")) {
        /* GOROOT: /usr/lib/go, or the directory above bin outside /usr. */
        char goroot[4096];
        if (!installed_at(argv[0], goroot, sizeof goroot)) snprintf(goroot, sizeof goroot, "/usr/lib/go");
        return printf("%s\ngo1.22.5\n", goroot) < 0;
    }
    if (!strcmp(argv[1], "list")) {
        char cwd[4096], dirs[64][256], pkg[512];
        if (!getcwd(cwd, sizeof cwd)) return 1;
        int n = patterns(argc, argv, dirs, 64);
        for (int p = 0; p < n; ++p) {
            import_path(dirs[p], pkg, sizeof pkg);
            printf("{\"ImportPath\":\"%s\",\"Dir\":\"%s%s%s\",\"GoFiles\":", pkg, cwd, dirs[p][0] ? "/" : "", dirs[p]);
            go_files(dirs[p], 0);
            printf(",\"TestGoFiles\":");
            go_files(dirs[p], 1);
            printf("}\n");
        }
        return 0;
    }
    if (!strcmp(argv[1], "test")) return go_test(argc, argv);
    for (int k = 2; k + 1 < argc; ++k) {
        if (strcmp(argv[k], "-o")) continue;
        FILE* f = fopen(argv[k + 1], "w");
        if (!f) {
            perror(argv[k + 1]);
            return 1;
        }
        fprintf(f, "built by %s 1.22.5 for %s/%s", argv[0], getenv("GOOS"), getenv("GOARCH"));
        const char* cgo = getenv("CGO_ENABLED");
        if (cgo && !strcmp(cgo, "1")) {
            char version[256];
            const char* cc = getenv("CC");
            const char* cxx = getenv("CXX");
            cc_version(cc, version, sizeof version);
            fprintf(f, " with cgo, CC=%s %s, CXX=%s", cc ? cc : "(unset)", version, cxx ? cxx : "(unset)");
        }
        fprintf(f, "\n");
        fclose(f);
        chmod(argv[k + 1], 0755);
        return 0;
    }
    /* go build without -o, as go build std (GO-001 rule 9): only its
       cache, where it writes a README naming the go that wrote it. */
    if (!strcmp(argv[1], "build")) {
        const char* cache = getenv("GOCACHE");
        if (!cache) return 0;
        mkdir(cache, 0777);
        char file[4200];
        snprintf(file, sizeof file, "%s/README", cache);
        FILE* f = fopen(file, "w");
        if (!f) {
            perror(file);
            return 1;
        }
        fprintf(f, "cache of %s 1.22.5 for %s/%s\n", argv[0], getenv("GOOS"), getenv("GOARCH"));
        fclose(f);
        return 0;
    }
    fprintf(stderr, "go: %s isn't supported\n", argv[1]);
    return 1;
}

static int rustc(int argc, char** argv) {
    for (int k = 1; k < argc; ++k) {
        if (!strcmp(argv[k], "-vV")) {
            /* The host triple: x86_64-unknown-linux-gnu, or outside /usr the
               line of <dir>/host-triple, if there is one (RUST-001 S13). */
            char host[256] = "x86_64-unknown-linux-gnu", dir[4096], file[4200];
            if (installed_at(argv[0], dir, sizeof dir)) {
                snprintf(file, sizeof file, "%s/host-triple", dir);
                FILE* f = fopen(file, "r");
                if (f) {
                    if (fscanf(f, "%255s", host) != 1) snprintf(host, sizeof host, "x86_64-unknown-linux-gnu");
                    fclose(f);
                }
            }
            return printf("rustc 1.80.0 (image)\nbinary: rustc\nhost: %s\nrelease: 1.80.0\n", host) < 0;
        }
        if (!strcmp(argv[k], "--print") && k + 1 < argc && !strcmp(argv[k + 1], "sysroot")) {
            /* /usr, or the directory above bin outside /usr. */
            char sysroot[4096];
            if (!installed_at(argv[0], sysroot, sizeof sysroot)) snprintf(sysroot, sizeof sysroot, "/usr");
            return puts(sysroot) < 0;
        }
    }
    fprintf(stderr, "rustc: unsupported\n");
    return 1;
}

/* The name of the package of Cargo.toml in the current directory. */
static void package_name(char* out, size_t size) {
    snprintf(out, size, "(none)");
    FILE* f = fopen("Cargo.toml", "r");
    char line[1024], name[256];
    while (f && fgets(line, sizeof line, f)) {
        if (sscanf(line, "name = \"%255[^\"]\"", name) == 1) {
            snprintf(out, size, "%s", name);
            break;
        }
    }
    if (f) fclose(f);
}

/* cargo test --no-run: the package's test binary; cargo test: its tests,
   it_works passing and stand_in ignored with the cargo, rustc and linker
   it ran with as the reason. */
static int cargo_test(int argc, char** argv, const char* name, const char* id) {
    const char* dir = getenv("CARGO_TARGET_DIR");
    if (!dir) return 1;
    for (int k = 2; k < argc; ++k) {
        if (strcmp(argv[k], "--no-run")) continue;
        printf("{\"reason\":\"compiler-artifact\",\"package_id\":\"%s\",\"target\":{\"name\":\"%s\",\"kind\":[\"bin\"]},"
               "\"executable\":\"%s/debug/deps/%s-0123abcd\"}\n",
               id, name, dir, name);
        return 0;
    }
    const char* linker = getenv("CARGO_TARGET_X86_64_UNKNOWN_LINUX_GNU_LINKER");
    printf("     Running unittests src/main.rs (target/debug/deps/%s-0123abcd)\n\nrunning 2 tests\n", name);
    printf("test tests::it_works ... ok\n");
    printf("test tests::stand_in ... ignored, %s 1.80.0 with %s, linked by %s\n", argv[0], getenv("RUSTC"), linker ? linker : "(none)");
    printf("\ntest result: ok. 1 passed; 0 failed; 1 ignored; 0 measured; 0 filtered out\n\n");
    return 0;
}

/* cargo metadata: the package of Cargo.toml in the directory of
   --manifest-path=<file> (the current directory without it), with a binary
   that has tests; cargo test ...; cargo build ... --bin <name>: the program
   in $CARGO_TARGET_DIR, and the message that names it. */
static int cargo(int argc, char** argv) {
    char cwd[4096], name[256], id[4400];
    for (int k = 1; k < argc; ++k) {
        if (strncmp(argv[k], "--manifest-path=", 16)) continue;
        snprintf(cwd, sizeof cwd, "%s", argv[k] + 16);
        char* slash = strrchr(cwd, '/');
        if (slash && slash != cwd) *slash = 0;
        if (chdir(cwd)) return 1;
    }
    if (!getcwd(cwd, sizeof cwd)) return 1;
    package_name(name, sizeof name);
    snprintf(id, sizeof id, "path+file://%s#%s@0.1.0", cwd, name);
    if (argc >= 2 && !strcmp(argv[1], "metadata")) {
        printf("{\"packages\":[{\"id\":\"%s\",\"name\":\"%s\",\"manifest_path\":\"%s/Cargo.toml\",\"dependencies\":[],"
               "\"targets\":[{\"name\":\"%s\",\"kind\":[\"bin\"],\"test\":true,\"doctest\":false}]}],\"version\":1}\n",
               id, name, cwd, name);
        return 0;
    }
    if (argc >= 2 && !strcmp(argv[1], "test")) return cargo_test(argc, argv, name, id);
    if (argc < 2 || strcmp(argv[1], "build")) {
        fprintf(stderr, "cargo: unsupported\n");
        return 1;
    }
    const char* bin = 0;
    for (int k = 2; k + 1 < argc; ++k) {
        if (!strcmp(argv[k], "--bin")) bin = argv[k + 1];
    }
    const char* dir = getenv("CARGO_TARGET_DIR");
    if (!bin || !dir) return 1;
    char path[4200];
    snprintf(path, sizeof path, "%s/%s", dir, bin);
    FILE* f = fopen(path, "w");
    if (!f) {
        perror(path);
        return 1;
    }
    const char* linker = getenv("CARGO_TARGET_X86_64_UNKNOWN_LINUX_GNU_LINKER");
    fprintf(f, "built by %s 1.80.0 with %s, linked by %s\n", argv[0], getenv("RUSTC"), linker ? linker : "(none)");
    /* Cross-compiling for aarch64: the program's linker (RUST-001 S08). */
    const char* target = getenv("CARGO_TARGET_AARCH64_UNKNOWN_LINUX_GNU_LINKER");
    if (target) fprintf(f, "for aarch64-unknown-linux-gnu linked by %s\n", target);
    fclose(f);
    chmod(path, 0755);
    printf("{\"reason\":\"compiler-artifact\",\"target\":{\"name\":\"%s\",\"kind\":[\"bin\"]},\"executable\":\"%s\"}\n", bin, path);
    return 0;
}

/* zig version; zig build-exe|build-lib ... -target <t> -femit-bin=<file>:
   the program, as text; zig test: one passing test. */
static int zig(int argc, char** argv) {
    if (argc >= 2 && !strcmp(argv[1], "version")) return puts("0.14.1") < 0;
    if (argc >= 2 && !strcmp(argv[1], "test")) return printf("1/1 main.test.stand in...OK\nAll 1 tests passed.\n") < 0;
    const char* target = "(none)";
    const char* bin = 0;
    for (int k = 2; k < argc; ++k) {
        if (!strcmp(argv[k], "-target") && k + 1 < argc) target = argv[k + 1];
        if (!strncmp(argv[k], "-femit-bin=", 11)) bin = argv[k] + 11;
    }
    if (argc < 2 || (strcmp(argv[1], "build-exe") && strcmp(argv[1], "build-lib")) || !bin) {
        fprintf(stderr, "zig: unsupported\n");
        return 1;
    }
    FILE* f = fopen(bin, "w");
    if (!f) {
        perror(bin);
        return 1;
    }
    const char* global = getenv("ZIG_GLOBAL_CACHE_DIR");
    fprintf(f, "built by %s 0.14.1 for %s, global cache %s\n", argv[0], target, global ? global : "(none)");
    fclose(f);
    chmod(bin, 0755);
    return 0;
}

static int write_text(const char* file, const char* who, int argc, char** argv) {
    FILE* f = fopen(file, "w");
    if (!f) {
        perror(file);
        return 1;
    }
    fprintf(f, "built by %s 13.2.0 from", who);
    for (int k = 1; k < argc; ++k) {
        if (argv[k][0] != '-' && strstr(argv[k], ".c")) fprintf(f, " %s", base(argv[k]));
    }
    fprintf(f, "\n");
    fclose(f);
    return 0;
}

static int compiler(int argc, char** argv) {
    for (int k = 1; k < argc; ++k) {
        if (!strcmp(argv[k], "-dumpfullversion")) return puts("13.2.0") < 0;
        if (!strcmp(argv[k], "-dumpversion")) return puts("13") < 0;
        if (!strcmp(argv[k], "-print-search-dirs")) return puts("install: /usr/lib/gcc/\nprograms: =/usr/libexec/gcc\nlibraries: =/usr/lib") < 0;
        if (!strcmp(argv[k], "-E")) {
            fputs("Target: x86_64-linux-gnu\n#include <...> search starts here:\n /usr/include\nEnd of search list.\n", stderr);
            return 0;
        }
    }
    for (int k = 1; k + 1 < argc; ++k) {
        if (!strcmp(argv[k], "-MF")) {
            FILE* d = fopen(argv[k + 1], "w");
            if (d) fclose(d);
        }
    }
    for (int k = 1; k + 1 < argc; ++k) {
        if (!strcmp(argv[k], "-o")) return write_text(argv[k + 1], argv[0], argc, argv);
    }
    fprintf(stderr, "%s: no -o\n", argv[0]);
    return 1;
}

int main(int argc, char** argv) {
    const char* name = base(argv[0]);
    if (!strcmp(name, "python3") && argc > 1 && !strcmp(argv[1], "-I")) return python_job(argc, argv);
    if (!strcmp(name, "python3")) return python(argc, argv);
    if (!strcmp(name, "go")) return go(argc, argv);
    if (!strcmp(name, "rustc")) return rustc(argc, argv);
    if (!strcmp(name, "cargo")) return cargo(argc, argv);
    if (!strcmp(name, "zig")) return zig(argc, argv);
    if (!strcmp(name, "gcc") || !strcmp(name, "g++")) return compiler(argc, argv);
    if (!strcmp(name, "ar") && argc > 2) return write_text(argv[2], argv[0], argc, argv);
    if (!strcmp(name, "app")) return puts("app ran") < 0;
    fprintf(stderr, "%s: unknown\n", name);
    return 1;
}
)C";

}  // namespace jolt::testing
