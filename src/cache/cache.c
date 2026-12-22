/*
 * cache/cache.c - Per-function content-addressed on-disk `.o` cache.
 */

#include "cache/cache.h"

#include <dirent.h>
#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "ir/hash.h"

static constexpr size_t MAX_OBJ_BYTES = 64u << 20; /* 64 MiB sanity cap */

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

static const char *ns_dir_root(arena_t *arena, const char *root, const char *ns) {
    size_t n = strlen(root) + strlen(ns) + 32;
    char *buf = arena_alloc(arena, n);
    if (buf == nullptr) return nullptr;
    snprintf(buf, n, "%s/v%" PRIu32 "/%s", root, XO_IR_CACHE_SCHEMA, ns);
    return buf;
}

static const char *schema_dir_root(arena_t *arena, const char *root) {
    size_t n = strlen(root) + 24;
    char *buf = arena_alloc(arena, n);
    if (buf == nullptr) return nullptr;
    snprintf(buf, n, "%s/v%" PRIu32, root, XO_IR_CACHE_SCHEMA);
    return buf;
}

/* Each namespace holds one kind of entry. */
static const char *ns_ext(const char *ns) {
    return strcmp(ns, "verify") == 0 ? ".ok" : ".o";
}

static const char *ns_entry_paths(arena_t *arena, const char *root, const char *ns,
                                  const uint8_t key[XO_BLAKE3_OUT_LEN],
                                  const char **subdir_out) {
    const char *base = ns_dir_root(arena, root, ns);
    if (base == nullptr) return nullptr;
    char hex[65];
    xo_blake3_hex(key, hex);

    size_t sub_n = strlen(base) + 4; /* "/xx\0" */
    char *sub = arena_alloc(arena, sub_n);
    if (sub == nullptr) return nullptr;
    snprintf(sub, sub_n, "%s/%.2s", base, hex);
    if (subdir_out != nullptr) *subdir_out = sub;

    size_t path_n = sub_n + 1 + 64 + strlen(ns_ext(ns)); /* "/<64><ext>" */
    char *path = arena_alloc(arena, path_n);
    if (path == nullptr) return nullptr;
    snprintf(path, path_n, "%s/%s%s", sub, hex, ns_ext(ns));
    return path;
}

static bool cache_get_ns(arena_t *arena, const char *ns,
                         const uint8_t key[XO_BLAKE3_OUT_LEN],
                         const char **path_out, const uint8_t **bytes_out,
                         size_t *size_out) {
    const char *root = xo_cache_dir(arena);
    if (root == nullptr) {
        return false;
    }
    const char *path = ns_entry_paths(arena, root, ns, key, nullptr);
    if (path == nullptr) {
        return false;
    }
    struct stat sb;
    if (stat(path, &sb) != 0 || !S_ISREG(sb.st_mode) ||
        sb.st_size <= 0 || (uint64_t)sb.st_size > MAX_OBJ_BYTES) {
        return false;
    }
    size_t sz = (size_t)sb.st_size;
    if (bytes_out != nullptr) {
        FILE *fp = fopen(path, "rb");
        if (fp == nullptr) {
            return false;
        }
        uint8_t *buf = arena_alloc(arena, sz);
        if (buf == nullptr) {
            fclose(fp);
            return false;
        }
        bool ok = fread(buf, 1, sz, fp) == sz;
        fclose(fp);
        if (!ok) {
            return false;
        }
        *bytes_out = buf;
    } else if (access(path, R_OK) != 0) {
        return false;
    }
    if (path_out != nullptr) *path_out = path;
    if (size_out != nullptr) *size_out = sz;
    return true;
}

static bool cache_put_ns(arena_t *arena, const char *ns,
                         const uint8_t key[XO_BLAKE3_OUT_LEN],
                         const uint8_t *obj_bytes, size_t obj_size) {
    if (obj_bytes == nullptr || obj_size == 0 || obj_size > MAX_OBJ_BYTES) {
        return false;
    }
    const char *root = xo_cache_dir(arena);
    if (root == nullptr) {
        return false;
    }
    const char *subdir = nullptr;
    const char *path = ns_entry_paths(arena, root, ns, key, &subdir);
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
    bool ok = fwrite(obj_bytes, 1, obj_size, fp) == obj_size && fflush(fp) == 0;
    if (fclose(fp) != 0) {
        ok = false;
    }
    if (!ok || rename(tmp, path) != 0) {
        remove(tmp);
        return false;
    }
    return true;
}

bool xo_cache_get_fn(arena_t *arena, const uint8_t key[XO_BLAKE3_OUT_LEN],
                     const char **path_out, const uint8_t **bytes_out,
                     size_t *size_out) {
    return cache_get_ns(arena, "fn", key, path_out, bytes_out, size_out);
}

bool xo_cache_put_fn(arena_t *arena, const uint8_t key[XO_BLAKE3_OUT_LEN],
                     const uint8_t *obj_bytes, size_t obj_size) {
    return cache_put_ns(arena, "fn", key, obj_bytes, obj_size);
}

bool xo_cache_get_hs(arena_t *arena, const uint8_t key[XO_BLAKE3_OUT_LEN],
                     const char **path_out, const uint8_t **bytes_out,
                     size_t *size_out) {
    return cache_get_ns(arena, "hs", key, path_out, bytes_out, size_out);
}

bool xo_cache_put_hs(arena_t *arena, const uint8_t key[XO_BLAKE3_OUT_LEN],
                     const uint8_t *obj_bytes, size_t obj_size) {
    return cache_put_ns(arena, "hs", key, obj_bytes, obj_size);
}

bool xo_cache_has_proof(arena_t *arena, const uint8_t key[XO_BLAKE3_OUT_LEN]) {
    return cache_get_ns(arena, "verify", key, nullptr, nullptr, nullptr);
}

bool xo_cache_put_proof(arena_t *arena, const uint8_t key[XO_BLAKE3_OUT_LEN]) {
    static const uint8_t ok[] = "ok\n";
    return cache_put_ns(arena, "verify", key, ok, sizeof ok - 1);
}

static bool has_ext(const char *name, const char *ext) {
    size_t n = strlen(name);
    size_t el = strlen(ext);
    return n > el && strcmp(name + n - el, ext) == 0;
}

static bool is_entry_or_tmp(const char *name, const char *ext) {
    if (has_ext(name, ext)) {
        return true;
    }
    char marker[16];
    snprintf(marker, sizeof marker, "%s.tmp.", ext);
    const char *p = strstr(name, marker);
    return p != nullptr && p != name;
}

static void stat_bucket_dir(arena_t *arena, const char *base, const char *ext,
                            uint64_t *entries_out, uint64_t *bytes_out) {
    DIR *root = opendir(base);
    if (root == nullptr) {
        return;
    }
    struct dirent *de;
    while ((de = readdir(root)) != nullptr) {
        if (de->d_name[0] == '.') continue;
        size_t sn = strlen(base) + strlen(de->d_name) + 2;
        char *sub = arena_alloc(arena, sn);
        if (sub == nullptr) break;
        snprintf(sub, sn, "%s/%s", base, de->d_name);
        DIR *sd = opendir(sub);
        if (sd == nullptr) continue;
        struct dirent *fe;
        while ((fe = readdir(sd)) != nullptr) {
            if (!has_ext(fe->d_name, ext)) continue;
            size_t fn = sn + strlen(fe->d_name) + 2;
            char *fpath = arena_alloc(arena, fn);
            if (fpath == nullptr) break;
            snprintf(fpath, fn, "%s/%s", sub, fe->d_name);
            struct stat sb;
            if (stat(fpath, &sb) == 0 && S_ISREG(sb.st_mode)) {
                (*entries_out)++;
                *bytes_out += (uint64_t)sb.st_size;
            }
        }
        closedir(sd);
    }
    closedir(root);
}

static uint64_t clear_bucket_dir(arena_t *arena, const char *base, const char *ext) {
    DIR *root = opendir(base);
    if (root == nullptr) {
        return 0;
    }
    uint64_t removed = 0;
    struct dirent *de;
    while ((de = readdir(root)) != nullptr) {
        if (de->d_name[0] == '.') continue;
        size_t sn = strlen(base) + strlen(de->d_name) + 2;
        char *sub = arena_alloc(arena, sn);
        if (sub == nullptr) break;
        snprintf(sub, sn, "%s/%s", base, de->d_name);
        DIR *sd = opendir(sub);
        if (sd == nullptr) continue;
        struct dirent *fe;
        while ((fe = readdir(sd)) != nullptr) {
            if (!is_entry_or_tmp(fe->d_name, ext)) continue;
            size_t fn = sn + strlen(fe->d_name) + 2;
            char *fpath = arena_alloc(arena, fn);
            if (fpath == nullptr) break;
            snprintf(fpath, fn, "%s/%s", sub, fe->d_name);
            if (unlink(fpath) == 0 && has_ext(fe->d_name, ext)) {
                removed++;
            }
        }
        closedir(sd);
        (void)rmdir(sub);
    }
    closedir(root);
    (void)rmdir(base);
    return removed;
}

static bool is_legacy_schema_dir(const char *name, uint32_t cur_schema) {
    if (name[0] != 'v' || name[1] == '\0') {
        return false;
    }
    char *end = nullptr;
    unsigned long v = strtoul(name + 1, &end, 10);
    return end != nullptr && *end == '\0' && v != (unsigned long)cur_schema;
}

xo_cache_stats_t xo_cache_stats(arena_t *arena) {
    xo_cache_stats_t st = {0};
    st.dir = xo_cache_dir(arena);
    if (st.dir == nullptr) {
        return st;
    }
    st.available = true;
    const char *fn_dir = ns_dir_root(arena, st.dir, "fn");
    if (fn_dir != nullptr) {
        stat_bucket_dir(arena, fn_dir, ".o", &st.entries, &st.bytes);
    }
    const char *hs_dir = ns_dir_root(arena, st.dir, "hs");
    if (hs_dir != nullptr) {
        stat_bucket_dir(arena, hs_dir, ".o", &st.entries, &st.bytes);
    }
    const char *verify_dir = ns_dir_root(arena, st.dir, "verify");
    if (verify_dir != nullptr) {
        stat_bucket_dir(arena, verify_dir, ".ok", &st.entries, &st.bytes);
    }
    DIR *root = opendir(st.dir);
    if (root != nullptr) {
        struct dirent *de;
        while ((de = readdir(root)) != nullptr) {
            if (!is_legacy_schema_dir(de->d_name, XO_IR_CACHE_SCHEMA)) {
                continue;
            }
            size_t dn = strlen(st.dir) + strlen(de->d_name) + 2;
            char *ldir = arena_alloc(arena, dn);
            if (ldir == nullptr) break;
            snprintf(ldir, dn, "%s/%s", st.dir, de->d_name);
            if (strcmp(de->d_name, "v1") == 0) {
                stat_bucket_dir(arena, ldir, ".xoc", &st.legacy_entries, &st.legacy_bytes);
            } else {
                const char *ns_names[3] = {"fn", "hs", "verify"};
                for (int i = 0; i < 3; i++) {
                    size_t nn = dn + 8;
                    char *nd = arena_alloc(arena, nn);
                    if (nd == nullptr) break;
                    snprintf(nd, nn, "%s/%s", ldir, ns_names[i]);
                    stat_bucket_dir(arena, nd, ns_ext(ns_names[i]), &st.legacy_entries,
                                    &st.legacy_bytes);
                }
            }
        }
        closedir(root);
    }
    return st;
}

uint64_t xo_cache_clear(arena_t *arena) {
    const char *dir = xo_cache_dir(arena);
    if (dir == nullptr) {
        return 0;
    }
    uint64_t removed = 0;
    const char *fn_dir = ns_dir_root(arena, dir, "fn");
    if (fn_dir != nullptr) {
        removed += clear_bucket_dir(arena, fn_dir, ".o");
    }
    const char *hs_dir = ns_dir_root(arena, dir, "hs");
    if (hs_dir != nullptr) {
        removed += clear_bucket_dir(arena, hs_dir, ".o");
    }
    const char *verify_dir = ns_dir_root(arena, dir, "verify");
    if (verify_dir != nullptr) {
        removed += clear_bucket_dir(arena, verify_dir, ".ok");
    }
    const char *v_dir = schema_dir_root(arena, dir);
    if (v_dir != nullptr) {
        (void)rmdir(v_dir);
    }
    DIR *root = opendir(dir);
    if (root != nullptr) {
        struct dirent *de;
        while ((de = readdir(root)) != nullptr) {
            if (!is_legacy_schema_dir(de->d_name, XO_IR_CACHE_SCHEMA)) {
                continue;
            }
            size_t dn = strlen(dir) + strlen(de->d_name) + 2;
            char *ldir = arena_alloc(arena, dn);
            if (ldir == nullptr) break;
            snprintf(ldir, dn, "%s/%s", dir, de->d_name);
            if (strcmp(de->d_name, "v1") == 0) {
                removed += clear_bucket_dir(arena, ldir, ".xoc");
            } else {
                const char *ns_names[3] = {"fn", "hs", "verify"};
                for (int i = 0; i < 3; i++) {
                    size_t nn = dn + 8;
                    char *nd = arena_alloc(arena, nn);
                    if (nd == nullptr) break;
                    snprintf(nd, nn, "%s/%s", ldir, ns_names[i]);
                    removed += clear_bucket_dir(arena, nd, ns_ext(ns_names[i]));
                }
                (void)rmdir(ldir);
            }
        }
        closedir(root);
    }
    return removed;
}
