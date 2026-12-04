// The program of the images that the tests of SANDBOX-008 build, by the
// name it is run as: python3 writes a report of what it sees to its last
// but one argument; gcc, g++ and ar act as a toolchain of version 13.2.0
// that writes text for objects, archives and programs; app prints "app
// ran". The tests build it with rule.cxx.executable, linked statically, so
// that it runs in any image.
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
    if (!strcmp(name, "python3")) return python(argc, argv);
    if (!strcmp(name, "gcc") || !strcmp(name, "g++")) return compiler(argc, argv);
    if (!strcmp(name, "ar") && argc > 2) return write_text(argv[2], argv[0], argc, argv);
    if (!strcmp(name, "app")) return puts("app ran") < 0;
    fprintf(stderr, "%s: unknown\n", name);
    return 1;
}
)C";

}  // namespace jolt::testing
