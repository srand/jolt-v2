// The program of the images that the tests of SANDBOX-008 build, by the
// name it is run as: python3 writes a report of what it sees to its last
// but one argument, or, run as a Python job (DSL-025), to report.txt in its
// ${out}; gcc, g++ and ar act as a toolchain of version 13.2.0 that writes
// text for objects, archives and programs; go acts as go 1.22.5 with its
// GOROOT at /usr/lib/go, and rustc and cargo as rust 1.80.0 with its
// sysroot at /usr, which write text for programs; app prints "app ran".
// The tests build it with rule.cxx.executable, linked statically, so that
// it runs in any image.
#pragma once

namespace jolt::testing {

inline const char* ImageProgramSource = R"C(#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

static const char* base(const char* p) {
    const char* s = strrchr(p, '/');
    return s ? s + 1 : p;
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
    int fd = open("/jolt-root-probe", O_WRONLY | O_CREAT, 0644);
    fprintf(r, "root: %s\n", fd < 0 && errno == EROFS ? "read-only" : "writable");
    struct stat st;
    fprintf(r, "host: %s\n", stat(argv[5], &st) == 0 ? "visible" : "missing");
    const char* v = getenv("IMAGE_VAR");
    fprintf(r, "IMAGE_VAR: %s\n", v ? v : "(unset)");
    fprintf(r, "PATH: %s\n", getenv("PATH"));
    fprintf(r, "USER: %s\n", getenv("USER"));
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

/* python3 -I -B <bootstrap> <values> <cpus> code <code> <label>: a Python
   job (DSL-025), which writes report.txt to its ${out}, as the values file
   gives it: "Gout", "P1", "r<path>". */
static int python_job(int argc, char** argv) {
    if (argc < 6) return 2;
    FILE* v = fopen(argv[4], "r");
    if (!v) {
        perror(argv[4]);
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
        fprintf(stderr, "python3: no out in %s\n", argv[4]);
        return 1;
    }
    char file[4200];
    snprintf(file, sizeof file, "%s/report.txt", out);
    FILE* r = fopen(file, "w");
    if (!r) {
        perror(file);
        return 1;
    }
    fprintf(r, "python job: %s %s %s\n", argv[0], argv[1], argv[2]);
    const char* iv = getenv("IMAGE_VAR");
    fprintf(r, "IMAGE_VAR: %s\n", iv ? iv : "(unset)");
    fprintf(r, "PATH: %s\n", getenv("PATH"));
    fclose(r);
    return 0;
}

/* go env GOROOT GOVERSION; go list ...: the package in the current
   directory, with main.go; go build ... -o <program>. */
static int go(int argc, char** argv) {
    if (argc < 2) return 2;
    if (!strcmp(argv[1], "env")) return puts("/usr/lib/go\ngo1.22.5") < 0;
    if (!strcmp(argv[1], "list")) {
        char cwd[4096];
        if (!getcwd(cwd, sizeof cwd)) return 1;
        printf("{\"ImportPath\":\"example.com/svc\",\"Dir\":\"%s\",\"GoFiles\":[\"main.go\"]}\n", cwd);
        return 0;
    }
    for (int k = 2; k + 1 < argc; ++k) {
        if (strcmp(argv[k], "-o")) continue;
        FILE* f = fopen(argv[k + 1], "w");
        if (!f) {
            perror(argv[k + 1]);
            return 1;
        }
        fprintf(f, "built by %s 1.22.5 for %s/%s\n", argv[0], getenv("GOOS"), getenv("GOARCH"));
        fclose(f);
        chmod(argv[k + 1], 0755);
        return 0;
    }
    fprintf(stderr, "go: %s isn't supported\n", argv[1]);
    return 1;
}

static int rustc(int argc, char** argv) {
    for (int k = 1; k < argc; ++k) {
        if (!strcmp(argv[k], "-vV")) return puts("rustc 1.80.0 (image)\nbinary: rustc\nhost: x86_64-unknown-linux-gnu\nrelease: 1.80.0") < 0;
        if (!strcmp(argv[k], "--print") && k + 1 < argc && !strcmp(argv[k + 1], "sysroot")) return puts("/usr") < 0;
    }
    fprintf(stderr, "rustc: unsupported\n");
    return 1;
}

/* cargo build ... --bin <name>: the program in $CARGO_TARGET_DIR, and the
   message that names it. */
static int cargo(int argc, char** argv) {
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
    fclose(f);
    chmod(path, 0755);
    printf("{\"reason\":\"compiler-artifact\",\"target\":{\"name\":\"%s\",\"kind\":[\"bin\"]},\"executable\":\"%s\"}\n", bin, path);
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
    if (!strcmp(name, "gcc") || !strcmp(name, "g++")) return compiler(argc, argv);
    if (!strcmp(name, "ar") && argc > 2) return write_text(argv[2], argv[0], argc, argv);
    if (!strcmp(name, "app")) return puts("app ran") < 0;
    fprintf(stderr, "%s: unknown\n", name);
    return 1;
}
)C";

}  // namespace jolt::testing
