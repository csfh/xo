/*
 * modules/std_embed.c - C23 `#embed` table for the versioned xo standard library.
 */

#include "modules/std_embed.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const uint8_t std_io_src[] = {
#embed "../../std/io.xo"
};

static const uint8_t std_os_src[] = {
#embed "../../std/os.xo"
};

static const uint8_t std_fs_src[] = {
#embed "../../std/fs.xo"
};

static const uint8_t std_str_src[] = {
#embed "../../std/str.xo"
};

static const uint8_t std_regex_src[] = {
#embed "../../std/regex.xo"
};

static const uint8_t std_time_src[] = {
#embed "../../std/time.xo"
};

static const uint8_t std_map_src[] = {
#embed "../../std/collections/map.xo"
};

static const std_file_t std_files[] = {
    {
        .module_name = "std/io",
        .rel_path = "std/io.xo",
        .data = std_io_src,
        .len = sizeof std_io_src,
    },
    {
        .module_name = "std/os",
        .rel_path = "std/os.xo",
        .data = std_os_src,
        .len = sizeof std_os_src,
    },
    {
        .module_name = "std/fs",
        .rel_path = "std/fs.xo",
        .data = std_fs_src,
        .len = sizeof std_fs_src,
    },
    {
        .module_name = "std/str",
        .rel_path = "std/str.xo",
        .data = std_str_src,
        .len = sizeof std_str_src,
    },
    {
        .module_name = "std/regex",
        .rel_path = "std/regex.xo",
        .data = std_regex_src,
        .len = sizeof std_regex_src,
    },
    {
        .module_name = "std/time",
        .rel_path = "std/time.xo",
        .data = std_time_src,
        .len = sizeof std_time_src,
    },
    {
        .module_name = "std/collections/map",
        .rel_path = "std/collections/map.xo",
        .data = std_map_src,
        .len = sizeof std_map_src,
    },
};

static bool read_file_bytes(arena_t *arena, const char *path, str_t *out) {
    FILE *fp = fopen(path, "rb");
    if (fp == nullptr) {
        return false;
    }
    size_t cap = 1024;
    size_t len = 0;
    char *buf = malloc(cap);
    if (buf == nullptr) {
        fclose(fp);
        return false;
    }
    for (;;) {
        if (len == cap) {
            size_t next = cap * 2;
            char *grown = realloc(buf, next);
            if (grown == nullptr) {
                free(buf);
                fclose(fp);
                return false;
            }
            buf = grown;
            cap = next;
        }
        size_t n = fread(buf + len, 1, cap - len, fp);
        len += n;
        if (ferror(fp)) {
            free(buf);
            fclose(fp);
            return false;
        }
        if (feof(fp)) {
            break;
        }
    }
    fclose(fp);
    if (len == 0) {
        free(buf);
        *out = (str_t){.ptr = "", .len = 0};
        return true;
    }
    char *copy = arena_alloc(arena, len);
    if (copy == nullptr) {
        free(buf);
        return false;
    }
    memcpy(copy, buf, len);
    free(buf);
    *out = (str_t){.ptr = copy, .len = len};
    return true;
}

bool std_lookup_module(arena_t *arena, str_t name, str_t *src_out, const char **display_path_out) {
    const std_file_t *found = nullptr;
    for (size_t i = 0; i < sizeof std_files / sizeof std_files[0]; i++) {
        if (str_eq_cstr(name, std_files[i].module_name)) {
            found = &std_files[i];
            break;
        }
    }
    if (found == nullptr) {
        return false;
    }

    const char *env_dir = getenv("XO_STD_DIR");
    if (env_dir != nullptr && env_dir[0] != '\0' && strncmp(found->rel_path, "std/", 4) == 0) {
        size_t n = strlen(env_dir) + 1 + strlen(found->rel_path + 4) + 1;
        char *path = arena_alloc(arena, n);
        if (path != nullptr) {
            snprintf(path, n, "%s/%s", env_dir, found->rel_path + 4);
            if (read_file_bytes(arena, path, src_out)) {
                if (display_path_out != nullptr) *display_path_out = path;
                return true;
            }
        }
    }

    *src_out = (str_t){.ptr = (const char *)found->data, .len = found->len};
    if (display_path_out != nullptr) *display_path_out = found->rel_path;
    return true;
}
