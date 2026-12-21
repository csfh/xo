/*
 * cache/cache.c - Content-addressed on-disk object cache keyed by BLAKE3.
 */

#include "cache/cache.h"

#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static constexpr uint32_t XOC_MAGIC = 0x31434F58u; /* "XOC1" LE */
static constexpr uint32_t XOC_VERSION = 5u;

typedef struct xoc_header_t {
    uint32_t magic;
    uint32_t version;
    uint32_t main_return_type;
    uint8_t main_uses_wrapper;
    uint8_t pad[3];
    uint64_t obj_size;
} xoc_header_t;

static_assert(sizeof(xoc_header_t) == 24, "unexpected xoc_header_t size");

const char *xo_cache_dir(arena_t *arena) {
    const char *no_cache = getenv("XO_NO_CACHE");
    if (no_cache != nullptr && strcmp(no_cache, "1") == 0) {
        return nullptr;
    }
    const char *env = getenv("XO_CACHE_DIR");
    if (env != nullptr && env[0] != '\0') {
        return arena_strndup(arena, env, strlen(env));
    }
    const char *xdg = getenv("XDG_CACHE_HOME");
    if (xdg != nullptr && xdg[0] != '\0') {
        size_t n = strlen(xdg) + 4;
        char *buf = arena_alloc(arena, n);
        if (buf == nullptr) return nullptr;
        snprintf(buf, n, "%s/xo", xdg);
        return buf;
    }
    const char *home = getenv("HOME");
    if (home != nullptr && home[0] != '\0') {
        size_t n = strlen(home) + 11;
        char *buf = arena_alloc(arena, n);
        if (buf == nullptr) return nullptr;
        snprintf(buf, n, "%s/.cache/xo", home);
        return buf;
    }
    return nullptr;
}

static bool mkdir_p(const char *path) {
    size_t len = strlen(path);
    if (len == 0 || len >= 1024) {
        return false;
    }
    char tmp[1024];
    memcpy(tmp, path, len + 1);
    for (char *p = tmp + 1; *p != '\0'; p++) {
        if (*p == '/') {
            *p = '\0';
            if (mkdir(tmp, 0755) != 0 && errno != EEXIST) {
                return false;
            }
            *p = '/';
        }
    }
    return mkdir(tmp, 0755) == 0 || errno == EEXIST;
}

static const char *entry_paths(arena_t *arena, const char *root,
                               const uint8_t key[XO_BLAKE3_OUT_LEN],
                               const char **subdir_out) {
    char hex[65];
    xo_blake3_hex(key, hex);
    size_t sub_n = strlen(root) + 7; /* "/v1/xx\0" */
    char *sub = arena_alloc(arena, sub_n);
    if (sub == nullptr) return nullptr;
    snprintf(sub, sub_n, "%s/v1/%.2s", root, hex);
    if (subdir_out != nullptr) *subdir_out = sub;

    size_t path_n = sub_n + 1 + 64 + 4; /* "/<64>.xoc" */
    char *path = arena_alloc(arena, path_n);
    if (path == nullptr) return nullptr;
    snprintf(path, path_n, "%s/%s.xoc", sub, hex);
    return path;
}

bool xo_cache_get(arena_t *arena, const uint8_t key[XO_BLAKE3_OUT_LEN],
                  xo_cache_entry_t *out) {
    const char *root = xo_cache_dir(arena);
    if (root == nullptr) {
        return false;
    }
    const char *path = entry_paths(arena, root, key, nullptr);
    if (path == nullptr) {
        return false;
    }
    FILE *fp = fopen(path, "rb");
    if (fp == nullptr) {
        return false;
    }
    xoc_header_t hdr = {0};
    if (fread(&hdr, sizeof hdr, 1, fp) != 1 || hdr.magic != XOC_MAGIC ||
        hdr.version != XOC_VERSION || hdr.obj_size == 0 || hdr.obj_size > (64u << 20)) {
        fclose(fp);
        return false;
    }
    uint8_t *buf = arena_alloc(arena, (size_t)hdr.obj_size);
    if (buf == nullptr) {
        fclose(fp);
        return false;
    }
    bool ok = fread(buf, 1, (size_t)hdr.obj_size, fp) == (size_t)hdr.obj_size;
    fclose(fp);
    if (!ok) {
        return false;
    }
    out->main_return_type = (type_id_t)hdr.main_return_type;
    out->main_uses_wrapper = hdr.main_uses_wrapper != 0;
    out->obj_bytes = buf;
    out->obj_size = (size_t)hdr.obj_size;
    return true;
}

bool xo_cache_put(arena_t *arena, const uint8_t key[XO_BLAKE3_OUT_LEN],
                  const xo_cache_entry_t *entry) {
    if (entry == nullptr || entry->obj_bytes == nullptr || entry->obj_size == 0) {
        return false;
    }
    const char *root = xo_cache_dir(arena);
    if (root == nullptr) {
        return false;
    }
    const char *subdir = nullptr;
    const char *path = entry_paths(arena, root, key, &subdir);
    if (path == nullptr || subdir == nullptr || !mkdir_p(subdir)) {
        return false;
    }
    size_t tmp_n = strlen(path) + 32;
    char *tmp = arena_alloc(arena, tmp_n);
    if (tmp == nullptr) {
        return false;
    }
    snprintf(tmp, tmp_n, "%s.tmp.%ld", path, (long)getpid());
    FILE *fp = fopen(tmp, "wb");
    if (fp == nullptr) {
        return false;
    }
    xoc_header_t hdr = {
        .magic = XOC_MAGIC,
        .version = XOC_VERSION,
        .main_return_type = (uint32_t)entry->main_return_type,
        .main_uses_wrapper = entry->main_uses_wrapper ? 1u : 0u,
        .obj_size = (uint64_t)entry->obj_size,
    };
    bool ok = fwrite(&hdr, sizeof hdr, 1, fp) == 1 &&
              fwrite(entry->obj_bytes, 1, entry->obj_size, fp) == entry->obj_size &&
              fflush(fp) == 0;
    if (fclose(fp) != 0) {
        ok = false;
    }
    if (!ok || rename(tmp, path) != 0) {
        remove(tmp);
        return false;
    }
    return true;
}

static bool has_xoc_ext(const char *name) {
    size_t n = strlen(name);
    return n > 4 && strcmp(name + n - 4, ".xoc") == 0;
}

xo_cache_stats_t xo_cache_stats(arena_t *arena) {
    xo_cache_stats_t st = {0};
    st.dir = xo_cache_dir(arena);
    if (st.dir == nullptr) {
        return st;
    }
    st.available = true;
    size_t v1_n = strlen(st.dir) + 4;
    char *v1 = arena_alloc(arena, v1_n);
    if (v1 == nullptr) return st;
    snprintf(v1, v1_n, "%s/v1", st.dir);
    DIR *root = opendir(v1);
    if (root == nullptr) {
        return st;
    }
    struct dirent *de;
    while ((de = readdir(root)) != nullptr) {
        if (de->d_name[0] == '.') continue;
        size_t sn = v1_n + strlen(de->d_name) + 2;
        char *sub = arena_alloc(arena, sn);
        if (sub == nullptr) break;
        snprintf(sub, sn, "%s/%s", v1, de->d_name);
        DIR *sd = opendir(sub);
        if (sd == nullptr) continue;
        struct dirent *fe;
        while ((fe = readdir(sd)) != nullptr) {
            if (!has_xoc_ext(fe->d_name)) continue;
            size_t fn = sn + strlen(fe->d_name) + 2;
            char *fpath = arena_alloc(arena, fn);
            if (fpath == nullptr) break;
            snprintf(fpath, fn, "%s/%s", sub, fe->d_name);
            struct stat sb;
            if (stat(fpath, &sb) == 0 && S_ISREG(sb.st_mode)) {
                st.entries++;
                st.bytes += (uint64_t)sb.st_size;
            }
        }
        closedir(sd);
    }
    closedir(root);
    return st;
}

uint64_t xo_cache_clear(arena_t *arena) {
    const char *dir = xo_cache_dir(arena);
    if (dir == nullptr) {
        return 0;
    }
    size_t v1_n = strlen(dir) + 4;
    char *v1 = arena_alloc(arena, v1_n);
    if (v1 == nullptr) return 0;
    snprintf(v1, v1_n, "%s/v1", dir);
    DIR *root = opendir(v1);
    if (root == nullptr) {
        return 0;
    }
    uint64_t removed = 0;
    struct dirent *de;
    while ((de = readdir(root)) != nullptr) {
        if (de->d_name[0] == '.') continue;
        size_t sn = v1_n + strlen(de->d_name) + 2;
        char *sub = arena_alloc(arena, sn);
        if (sub == nullptr) break;
        snprintf(sub, sn, "%s/%s", v1, de->d_name);
        DIR *sd = opendir(sub);
        if (sd == nullptr) continue;
        struct dirent *fe;
        while ((fe = readdir(sd)) != nullptr) {
            if (!has_xoc_ext(fe->d_name)) continue;
            size_t fn = sn + strlen(fe->d_name) + 2;
            char *fpath = arena_alloc(arena, fn);
            if (fpath == nullptr) break;
            snprintf(fpath, fn, "%s/%s", sub, fe->d_name);
            if (unlink(fpath) == 0) {
                removed++;
            }
        }
        closedir(sd);
        (void)rmdir(sub);
    }
    closedir(root);
    (void)rmdir(v1);
    return removed;
}
