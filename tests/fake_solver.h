/*
 * tests/fake_solver.h - Shell scripts that stand in for z3, so that what
 * `xo` does with each answer is tested without one installed.
 */

#ifndef XO_TESTS_FAKE_SOLVER_H
#define XO_TESTS_FAKE_SOLVER_H

#include <stdio.h>
#include <sys/stat.h>

/*
 * Writes an executable `path` that tells its version, then runs the shell
 * commands `body` for each question it is asked, whose text is in $q. Every
 * start adds a line to `path`.starts.
 */
[[maybe_unused]] static bool fake_solver(const char *path, const char *body) {
    FILE *fp = fopen(path, "w");
    if (fp == nullptr) {
        return false;
    }
    fprintf(fp,
            "#!/bin/sh\n"
            "echo started >>\"$0.starts\"\n"
            "q=\n"
            "while IFS= read -r line; do\n"
            "    case $line in\n"
            "    '(echo \"'*)\n"
            "        case $q in\n"
            "        *:version*) echo '(:version \"fake 1.0\")' ;;\n"
            "        *)\n"
            "%s\n"
            "            ;;\n"
            "        esac\n"
            "        line=${line#'(echo \"'}\n"
            "        echo \"${line%%'\")'}\"\n"
            "        q= ;;\n"
            "    *) q=\"$q $line\" ;;\n"
            "    esac\n"
            "done\n",
            body);
    return fclose(fp) == 0 && chmod(path, 0755) == 0;
}

/* How often the fake at `path` was started since this was last asked. */
[[maybe_unused]] static int fake_starts(const char *path) {
    char name[256];
    snprintf(name, sizeof name, "%s.starts", path);
    FILE *fp = fopen(name, "r");
    int n = 0;
    for (int c; fp != nullptr && (c = fgetc(fp)) != EOF;) {
        n += c == '\n';
    }
    if (fp != nullptr) {
        fclose(fp);
    }
    (void)remove(name);
    return n;
}

#endif
