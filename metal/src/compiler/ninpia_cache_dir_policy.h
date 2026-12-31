/*
 * ninpia_cache_dir_policy.h — Pure C shader disk-cache directory resolution policy
 * for NinpiaMetal v72+.
 *
 * Zero Objective-C / Metal / kernel dependencies — unit-testable under ASan+UBSan
 * and shared directly by NinpiaMTLDevice.mm.
 *
 * Design invariants:
 *   1. Explicit NINPIA_NATIVE_CACHE_DIR override always wins when valid and writable.
 *   2. WindowServer (uid == 88 or prog == "WindowServer") MUST ONLY use
 *      <darwinCache>/WindowServer/NinpiaMetal (required by Tahoe WindowServer.sb
 *      Seatbelt profile; never probes shared user cache or $HOME).
 *   3. Non-WindowServer processes try <darwinCache>/NinpiaMetal FIRST:
 *        - Unsandboxed apps share the global cross-app .phxaco pool (14k+ files)
 *          with zero cache fragmentation.
 *        - Containerized daemons whose DARWIN_USER_CACHE_DIR already ends with
 *          /<bundleId>/ (e.g. com.apple.iconservicesagent) reuse their existing
 *          per-daemon NinpiaMetal directory.
 *   4. When <darwinCache>/NinpiaMetal is denied by Seatbelt (e.g. sandboxed XPC
 *      services like com.apple.quicklook.QuickLookUIService, screencaptureui,
 *      settings extensions whose DARWIN_USER_CACHE_DIR is .../C/ while Seatbelt
 *      only grants write access inside .../C/<CFBundleIdentifier>/):
 *        - Probe <darwinCache>/<bundleId>/NinpiaMetal (if parent exists and
 *          darwinCache does not already end with /<bundleId>, avoiding double nesting).
 *        - Probe <darwinCache>/<prog>/NinpiaMetal (if parent exists).
 *        - Probe $HOME/Library/Caches/<bundleId>/NinpiaMetal (if parent exists).
 *        - Probe $HOME/Library/Caches/NinpiaMetal.
 *   5. NEVER falls back to world-writable /tmp. Rejects path traversal components
 *      ('/', '\\', "..", leading '.') in bundleId and prog.
 */
#ifndef NINPIA_CACHE_DIR_POLICY_H
#define NINPIA_CACHE_DIR_POLICY_H

#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct ninpia_cache_dir_ops {
    bool (*dir_exists)(const char *path, void *ctx);
    bool (*mkdir_dir)(const char *path, void *ctx);
    bool (*probe_writable)(const char *path, void *ctx);
    void *ctx;
} ninpia_cache_dir_ops_t;

typedef struct ninpia_cache_dir_inputs {
    const char *env_cache_dir;   /* NINPIA_NATIVE_CACHE_DIR (optional) */
    const char *darwin_cache;    /* confstr(_CS_DARWIN_USER_CACHE_DIR) */
    const char *home_dir;        /* getenv("HOME") */
    const char *prog_name;       /* getprogname() */
    const char *bundle_id;       /* [[NSBundle mainBundle] bundleIdentifier] */
    bool        is_windowserver; /* uid == 88 || prog == "WindowServer" */
} ninpia_cache_dir_inputs_t;

static inline bool ninpia_cache_component_safe(const char *s)
{
    if (!s || s[0] == '\0' || s[0] == '.') {
        return false;
    }
    for (const char *p = s; *p != '\0'; ++p) {
        const unsigned char c = (unsigned char)*p;
        if (c == '/' || c == '\\' || c < 0x20u || c == 0x7Fu) {
            return false;
        }
        if (c == '.' && p[1] == '.') {
            return false;
        }
    }
    return true;
}

/* True if `base_dir` (ignoring trailing '/') already ends with "/<component>". */
static inline bool ninpia_cache_path_ends_with_component(const char *base_dir,
                                                      const char *component)
{
    if (!base_dir || !component || component[0] == '\0') {
        return false;
    }
    size_t blen = strlen(base_dir);
    while (blen > 1u && base_dir[blen - 1u] == '/') {
        --blen;
    }
    const size_t clen = strlen(component);
    if (blen < clen + 1u) {
        return false;
    }
    if (base_dir[blen - clen - 1u] != '/') {
        return false;
    }
    return memcmp(base_dir + blen - clen, component, clen) == 0;
}

static inline bool ninpia_cache_join_path(char *out,
                                       size_t out_cap,
                                       const char *base,
                                       const char *sub1,
                                       const char *sub2)
{
    if (!out || out_cap == 0u || !base || base[0] != '/') {
        return false;
    }
    size_t blen = strlen(base);
    while (blen > 1u && base[blen - 1u] == '/') {
        --blen;
    }
    int n = 0;
    if (sub1 && sub2) {
        n = snprintf(out, out_cap, "%.*s/%s/%s", (int)blen, base, sub1, sub2);
    } else if (sub1) {
        n = snprintf(out, out_cap, "%.*s/%s", (int)blen, base, sub1);
    } else {
        n = snprintf(out, out_cap, "%.*s", (int)blen, base);
    }
    return n > 0 && (size_t)n < out_cap;
}

static inline bool ninpia_cache_probe_leaf(const ninpia_cache_dir_ops_t *ops,
                                           const char *parent,
                                           char *out_dir,
                                           size_t out_cap)
{
    char cand[1024];
    if (ninpia_cache_join_path(cand, sizeof(cand), parent, "NinpiaMetal", NULL) &&
        ops->dir_exists(cand, ops->ctx) &&
        strlen(cand) < out_cap &&
        ops->probe_writable(cand, ops->ctx)) {
        memcpy(out_dir, cand, strlen(cand) + 1u);
        return true;
    }
    /* Compatibility continuity: reuse pre-existing shader pool if present so upgraded
     * systems keep 100% warm cache hits without cold-recompiling thousands of PSOs. */
    char compat[1024];
    if (ninpia_cache_join_path(compat, sizeof(compat), parent, "PhxNativeMetal", NULL) &&
        ops->dir_exists(compat, ops->ctx) &&
        strlen(compat) < out_cap &&
        ops->probe_writable(compat, ops->ctx)) {
        memcpy(out_dir, compat, strlen(compat) + 1u);
        return true;
    }
    if (ninpia_cache_join_path(cand, sizeof(cand), parent, "NinpiaMetal", NULL) &&
        strlen(cand) < out_cap &&
        ops->probe_writable(cand, ops->ctx)) {
        memcpy(out_dir, cand, strlen(cand) + 1u);
        return true;
    }
    return false;
}

static inline bool ninpia_cache_try_subdir(const ninpia_cache_dir_ops_t *ops,
                                        const char *parent_root,
                                        const char *subdir_name,
                                        bool create_parent_if_missing,
                                        char *out_dir,
                                        size_t out_cap)
{
    if (!ninpia_cache_component_safe(subdir_name)) {
        return false;
    }
    if (ninpia_cache_path_ends_with_component(parent_root, subdir_name)) {
        return false;
    }
    char parent[1024];
    if (!ninpia_cache_join_path(parent, sizeof(parent), parent_root, subdir_name, NULL)) {
        return false;
    }
    if (!ops->dir_exists(parent, ops->ctx)) {
        if (!create_parent_if_missing || !ops->mkdir_dir || !ops->mkdir_dir(parent, ops->ctx)) {
            return false;
        }
        if (!ops->dir_exists(parent, ops->ctx)) {
            return false;
        }
    }
    return ninpia_cache_probe_leaf(ops, parent, out_dir, out_cap);
}

/*
 * Resolve the writable .phxaco cache directory into `out_dir`.
 * Returns true if a writable directory was resolved, false otherwise.
 */
static inline bool ninpia_cache_dir_resolve(const ninpia_cache_dir_inputs_t *in,
                                         const ninpia_cache_dir_ops_t *ops,
                                         char *out_dir,
                                         size_t out_cap)
{
    if (!in || !ops || !ops->dir_exists || !ops->probe_writable || !out_dir || out_cap == 0u) {
        return false;
    }
    out_dir[0] = '\0';

    /* 1. Explicit env override */
    if (in->env_cache_dir && in->env_cache_dir[0] == '/' &&
        strlen(in->env_cache_dir) < out_cap &&
        ops->probe_writable(in->env_cache_dir, ops->ctx)) {
        memcpy(out_dir, in->env_cache_dir, strlen(in->env_cache_dir) + 1u);
        return true;
    }

    const bool has_darwin = (in->darwin_cache && in->darwin_cache[0] == '/');

    /* 2. WindowServer Seatbelt profile: strictly <darwinCache>/WindowServer/NinpiaMetal */
    if (in->is_windowserver) {
        if (has_darwin && ninpia_cache_component_safe(in->prog_name)) {
            if (ninpia_cache_try_subdir(ops, in->darwin_cache, in->prog_name, true, out_dir, out_cap)) {
                return true;
            }
        }
        return false;
    }

    /* 3. Non-WindowServer: prefer <darwinCache>/NinpiaMetal first so unsandboxed apps
     *    share the global cross-app .phxaco pool AND containerized daemons whose
     *    DARWIN_USER_CACHE_DIR already points inside .../C/<bundleId>/ reuse their cache. */
    if (has_darwin) {
        if (ninpia_cache_probe_leaf(ops, in->darwin_cache, out_dir, out_cap)) {
            return true;
        }

        /* 4. Seatbelt-sandboxed XPCs / Apple daemons whose DARWIN_USER_CACHE_DIR is .../C/
         *    but only allow writes inside .../C/<CFBundleIdentifier>/ (e.g. QuickLookUIService). */
        if (ninpia_cache_try_subdir(ops, in->darwin_cache, in->bundle_id, false, out_dir, out_cap)) {
            return true;
        }

        /* 5. Fallback per-process subdir .../C/<prog>/NinpiaMetal */
        if (ninpia_cache_try_subdir(ops, in->darwin_cache, in->prog_name, false, out_dir, out_cap)) {
            return true;
        }
    }

    /* 6. $HOME/Library/Caches fallbacks (bundle-scoped first, then shared) */
    if (in->home_dir && in->home_dir[0] == '/') {
        char home_caches[1024];
        if (ninpia_cache_join_path(home_caches, sizeof(home_caches), in->home_dir, "Library", "Caches")) {
            if (ninpia_cache_try_subdir(ops, home_caches, in->bundle_id, false, out_dir, out_cap)) {
                return true;
            }
            if (ninpia_cache_probe_leaf(ops, home_caches, out_dir, out_cap)) {
                return true;
            }
        }
    }

    return false;
}

#ifdef __cplusplus
}
#endif

#endif /* NINPIA_CACHE_DIR_POLICY_H */
