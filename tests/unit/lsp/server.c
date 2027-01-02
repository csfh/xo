/*
 * tests/unit/lsp/server.c - Unit tests for src/lsp/server.c. Whole sessions are in tests/lsp.py.
 */

#include "lsp/server.h"

#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "test.h"

/* Sends the messages, and gives what the server answers. */
static char *session(const char *const *messages, size_t count, int *status) {
    int ends[2];
    char *said = nullptr;
    size_t len = 0;
    FILE *out = open_memstream(&said, &len);
    if (out == nullptr || pipe(ends) != 0) {
        return nullptr;
    }
    for (size_t i = 0; i < count; i++) {
        dprintf(ends[1], "Content-Length: %zu\r\nContent-Type: x\r\n\r\n%s", strlen(messages[i]),
                messages[i]);
    }
    close(ends[1]);
    *status = lsp_serve(ends[0], out);
    close(ends[0]);
    fclose(out);
    return said;
}

static void test_session(void) {
    static const char *const messages[] = {
        "{\"id\":1,\"method\":\"initialize\",\"params\":{}}",
        ("{\"method\":\"textDocument/didOpen\",\"params\":{\"textDocument\":"
        "{\"uri\":\"untitled:a\",\"version\":3,\"text\":\"$ a = b\\n\"}}}"),
        "{\"id\":\"two\",\"method\":\"shutdown\"}",
        "{\"method\":\"exit\"}",
    };
    int status = -1;
    char *said = session(messages, 4, &status);
    REQUIRE(said != nullptr);
    CHECK(status == 0);
    CHECK(strstr(said, "\"id\":1,\"result\":{\"capabilities\"") != nullptr);
    CHECK(strstr(said, "\"id\":\"two\",\"result\":null") != nullptr);
    free(said);

    said = session(messages, 2, &status);
    REQUIRE(said != nullptr);
    CHECK(status == 1);
    free(said);
}

int main(void) {
    RUN(test_session);
    return test_failures != 0;
}
