/*
 * smt/solver.c - Talking to z3.
 *
 * One z3 process answers every question of a run. Each question starts with
 * `(reset)`, so it is solved as if it were the only one, and ends with an
 * `echo` of a line that tells where its answer stops. Only a z3 that dies or
 * is stuck past its time limit is replaced, by a new one for the questions
 * that follow.
 *
 * An `(error` or `unsupported` before the verdict makes the answer
 * SMT_FAILED: z3 carries on past a command it rejects, and what it says then
 * is about a different script.
 */

#include "smt/smt.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#include "base/time.h"

static constexpr size_t MAX_OUTPUT = 1u << 20;

/* How long z3 may take past its own limit, and to start. */
static constexpr uint32_t GRACE_MS = 1000;
static constexpr uint32_t START_MS = 10000;

/* The full path of `name` in $PATH, or NULL. */
static const char *find_in_path(arena_t *arena, const char *name) {
    const char *path = getenv("PATH");
    while (path != nullptr && *path != '\0') {
        const char *end = strchr(path, ':');
        size_t len = end != nullptr ? (size_t)(end - path) : strlen(path);
        if (len > 0) {
            size_t cap = len + strlen(name) + 2;
            char *full = arena_alloc(arena, cap);
            if (full == nullptr) {
                return nullptr;
            }
            snprintf(full, cap, "%.*s/%s", (int)len, path, name);
            if (access(full, X_OK) == 0) {
                return full;
            }
        }
        path = end != nullptr ? end + 1 : nullptr;
    }
    return nullptr;
}

/* Starts the process; false when it cannot be. */
static bool spawn(smt_solver_t *z3) {
    int in[2];
    int out[2];
    if (pipe(in) != 0) {
        return false;
    }
    if (pipe(out) != 0) {
        close(in[0]);
        close(in[1]);
        return false;
    }
    char limit[32];
    char stdin_flag[] = "-in";
    char smt2_flag[] = "-smt2";
    snprintf(limit, sizeof limit, "-t:%u", z3->timeout_ms);
    char *argv[] = {(char *)z3->path, stdin_flag, smt2_flag, limit, nullptr};
    pid_t pid = fork();
    if (pid == 0) {
        int null = open("/dev/null", O_WRONLY);
        if (dup2(in[0], STDIN_FILENO) < 0 || dup2(out[1], STDOUT_FILENO) < 0 ||
            (null >= 0 && dup2(null, STDERR_FILENO) < 0)) {
            _exit(127);
        }
        if (null > STDERR_FILENO) {
            close(null);
        }
        close(in[0]);
        close(in[1]);
        close(out[0]);
        close(out[1]);
        execv(argv[0], argv);
        _exit(127);
    }
    close(in[0]);
    close(out[1]);
    if (pid < 0) {
        close(in[1]);
        close(out[0]);
        return false;
    }
    (void)fcntl(in[1], F_SETFL, O_NONBLOCK);
    z3->pid = pid;
    z3->in = in[1];
    z3->out = out[0];
    return true;
}

void smt_solver_stop(smt_solver_t *z3) {
    if (z3->pid <= 0) {
        return;
    }
    close(z3->in);
    close(z3->out);
    /* It holds nothing worth an orderly exit. */
    (void)kill(z3->pid, SIGKILL);
    while (waitpid(z3->pid, nullptr, 0) < 0 && errno == EINTR) {
    }
    z3->pid = 0;
}

/* True when the `len` bytes of `out` end with the line `mark`. */
static bool ends_with_line(const char *out, size_t len, const char *mark) {
    size_t n = strlen(mark);
    return len >= n && memcmp(out + len - n, mark, n) == 0 &&
           (len == n || out[len - n - 1] == '\n');
}

/*
 * Asks `text`, starting z3 if it is not running. The answer is left in
 * z3->answer, NUL-terminated; false when it is not complete, because z3
 * died, ran out of time (`*timed_out`) or could not start. It is then
 * stopped, so that the next question meets a new one.
 */
static bool ask(smt_solver_t *z3, const char *text, size_t len, uint32_t timeout_ms,
                bool *timed_out) {
    *timed_out = false;
    z3->answer[0] = '\0';
    if (z3->pid <= 0 && !spawn(z3)) {
        return false;
    }
    char mark[32];
    char echo[48];
    snprintf(mark, sizeof mark, "xo-answer-%u\n", ++z3->asked);
    snprintf(echo, sizeof echo, "\n(echo \"%.*s\")\n", (int)strlen(mark) - 1, mark);
    const struct {
        const char *ptr;
        size_t len;
    } parts[] = {{text, len}, {echo, strlen(echo)}};
    size_t part = 0;
    size_t written = 0;

    /* A z3 that is gone must not kill this process with SIGPIPE. */
    struct sigaction ignore = {.sa_handler = SIG_IGN};
    struct sigaction before;
    sigemptyset(&ignore.sa_mask);
    (void)sigaction(SIGPIPE, &ignore, &before);

    uint64_t deadline = xo_now_ns() + (uint64_t)timeout_ms * 1000000u;
    size_t got = 0;
    bool done = false;
    while (!done) {
        while (part < 2 && written == parts[part].len) {
            part++;
            written = 0;
        }
        uint64_t now = xo_now_ns();
        if (now >= deadline) {
            *timed_out = true;
            break;
        }
        struct pollfd fds[2] = {
            {.fd = z3->out, .events = POLLIN},
            {.fd = part < 2 ? z3->in : -1, .events = POLLOUT},
        };
        int ready = poll(fds, 2, (int)((deadline - now) / 1000000u) + 1);
        if (ready < 0 && errno != EINTR) {
            break;
        }
        if (ready <= 0) {
            continue;
        }
        if (part < 2 && fds[1].revents != 0) {
            ssize_t n = write(z3->in, parts[part].ptr + written, parts[part].len - written);
            if (n > 0) {
                written += (size_t)n;
            } else if (n < 0 && errno != EAGAIN && errno != EINTR) {
                part = 2; /* It reads no more; what it said is still to be read. */
            }
        }
        if (fds[0].revents != 0) {
            ssize_t n = read(z3->out, z3->answer + got, MAX_OUTPUT - got);
            if (n == 0 || (n < 0 && errno != EINTR && errno != EAGAIN)) {
                break; /* Also when the answer is too long to hold. */
            }
            got += n > 0 ? (size_t)n : 0;
            done = ends_with_line(z3->answer, got, mark);
        }
    }
    (void)sigaction(SIGPIPE, &before, nullptr);
    z3->answer[done ? got - strlen(mark) : got] = '\0';
    if (!done) {
        smt_solver_stop(z3);
    }
    return done;
}

bool smt_solver_start(arena_t *arena, uint32_t timeout_ms, smt_solver_t *z3,
                      const char **error) {
    *z3 = (smt_solver_t){
        .path = find_in_path(arena, "z3"),
        .timeout_ms = timeout_ms,
        .answer = arena_alloc(arena, MAX_OUTPUT + 1),
    };
    if (z3->path == nullptr) {
        *error = "z3 not found in PATH; install z3";
        return false;
    }
    static const char question[] = "(get-info :version)";
    bool timed_out;
    if (z3->answer == nullptr ||
        !ask(z3, question, sizeof question - 1, START_MS, &timed_out)) {
        *error = "cannot run z3";
        return false;
    }
    /* (:version "4.16.0") */
    const char *open = strchr(z3->answer, '"');
    size_t len = open != nullptr ? strcspn(open + 1, "\"") : 0;
    char *version = len > 0 ? arena_alloc(arena, len + 1) : nullptr;
    if (version == nullptr) {
        smt_solver_stop(z3);
        *error = "cannot run z3";
        return false;
    }
    memcpy(version, open + 1, len);
    version[len] = '\0';
    z3->version = version;
    return true;
}

smt_verdict_t smt_solve(smt_solver_t *z3, const char *script, size_t len,
                        const char **output) {
    *output = "";
    bool timed_out;
    /* z3's own limit answers first; this one ends a stuck process. */
    (void)ask(z3, script, len, z3->timeout_ms + GRACE_MS, &timed_out);
    for (char *line = z3->answer; *line != '\0';) {
        size_t n = strcspn(line, "\n");
        const char *rest = line[n] == '\n' ? line + n + 1 : line + n;
        if (strncmp(line, "(error", 6) == 0 ||
            (n == 11 && strncmp(line, "unsupported", 11) == 0)) {
            line[n] = '\0';
            *output = line;
            return SMT_FAILED;
        }
        bool unsat = n == 5 && strncmp(line, "unsat", 5) == 0;
        bool sat = n == 3 && strncmp(line, "sat", 3) == 0;
        if (unsat || sat) {
            *output = rest;
            return unsat ? SMT_UNSAT : SMT_SAT;
        }
        if (n == 7 && strncmp(line, "unknown", 7) == 0) {
            return SMT_UNKNOWN;
        }
        if (n == 7 && strncmp(line, "timeout", 7) == 0) {
            return SMT_TIMEOUT;
        }
        line += rest - line;
    }
    return timed_out ? SMT_TIMEOUT : SMT_FAILED;
}

/* ---- Reading a model ---- */

static const char *skip_space(const char *p) {
    while (*p == ' ' || *p == '\n' || *p == '\t' || *p == '\r') {
        p++;
    }
    return p;
}

/* The end of the string or quoted symbol at `p`. */
static const char *skip_quoted(const char *p) {
    char quote = *p++;
    while (*p != '\0') {
        if (*p == quote) {
            /* "" inside a string is one quote. */
            if (quote == '"' && p[1] == '"') {
                p += 2;
                continue;
            }
            return p + 1;
        }
        p++;
    }
    return p;
}

/* The end of the expression at `p`. */
static const char *skip_expr(const char *p) {
    uint32_t depth = 0;
    do {
        p = skip_space(p);
        if (*p == '\0') {
            return p;
        }
        if (*p == '(') {
            depth++;
            p++;
        } else if (*p == ')') {
            if (depth == 0) {
                return p;
            }
            depth--;
            p++;
        } else if (*p == '"' || *p == '|') {
            p = skip_quoted(p);
        } else {
            while (*p != '\0' && *p != ' ' && *p != '\n' && *p != '(' && *p != ')') {
                p++;
            }
        }
    } while (depth > 0);
    return p;
}

/* True when the expression from `p` to skip_expr(p) is `text`. */
static bool is_atom(const char *p, const char *text) {
    size_t n = strlen(text);
    return (size_t)(skip_expr(p) - p) == n && strncmp(p, text, n) == 0;
}

const char *smt_model_value(arena_t *arena, const char *model, const char *name) {
    /* A model is a list; its definitions are the items of that list. */
    const char *item = skip_space(model);
    if (*item != '(') {
        return nullptr;
    }
    for (item = skip_space(item + 1); *item != '\0' && *item != ')';
         item = skip_space(skip_expr(item))) {
        if (*item != '(') {
            continue;
        }
        const char *head = skip_space(item + 1);
        if (!is_atom(head, "define-fun")) {
            continue;
        }
        const char *p = skip_space(skip_expr(head));
        if (!is_atom(p, name)) {
            continue;
        }
        /* Past the name, the arguments and the sort. */
        const char *value = skip_space(skip_expr(skip_expr(skip_expr(p))));
        const char *stop = skip_expr(value);
        char *copy = arena_alloc(arena, (size_t)(stop - value) + 1);
        if (copy == nullptr) {
            return nullptr;
        }
        size_t at = 0;
        for (const char *c = value; c < stop; c++) {
            char ch = *c == '\n' || *c == '\t' ? ' ' : *c;
            if (ch != ' ' || (at > 0 && copy[at - 1] != ' ')) {
                copy[at++] = ch;
            }
        }
        copy[at] = '\0';
        return copy;
    }
    return nullptr;
}

const char *smt_eval(arena_t *arena, smt_solver_t *z3, const char *expr) {
    if (z3 == nullptr || z3->pid <= 0 || expr == nullptr) {
        return nullptr;
    }
    int need = snprintf(nullptr, 0, "(eval %s :completion true)\n", expr);
    if (need <= 0) {
        return nullptr;
    }
    char *cmd = arena_alloc(arena, (size_t)need + 1);
    if (cmd == nullptr) {
        return nullptr;
    }
    (void)snprintf(cmd, (size_t)need + 1, "(eval %s :completion true)\n", expr);
    bool timed_out = false;
    if (!ask(z3, cmd, (size_t)need, z3->timeout_ms + GRACE_MS, &timed_out) || timed_out) {
        return nullptr;
    }
    const char *p = skip_space(z3->answer);
    if (*p == '\0' || strncmp(p, "(error", 6) == 0 || is_atom(p, "unsupported")) {
        return nullptr;
    }
    const char *stop = skip_expr(p);
    if (stop <= p || *skip_space(stop) != '\0') {
        return nullptr;
    }
    char *copy = arena_alloc(arena, (size_t)(stop - p) + 1);
    if (copy == nullptr) {
        return nullptr;
    }
    if (*p == '"') {
        size_t len = (size_t)(stop - p);
        memcpy(copy, p, len);
        copy[len] = '\0';
        return copy;
    }
    size_t at = 0;
    for (const char *c = p; c < stop; c++) {
        char ch = *c == '\n' || *c == '\t' || *c == '\r' ? ' ' : *c;
        if (ch != ' ' || (at > 0 && copy[at - 1] != ' ')) {
            copy[at++] = ch;
        }
    }
    copy[at] = '\0';
    return copy;
}
