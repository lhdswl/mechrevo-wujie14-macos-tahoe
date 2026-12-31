// Host ASan+UBSan unit test for NinpiaMetal v72 sandboxed .phxaco cache directory policy.
#include "../src/compiler/ninpia_cache_dir_policy.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <string>
#include <unordered_set>
#include <vector>

struct FakeFs {
    std::unordered_set<std::string> dirs;
    std::unordered_set<std::string> writable_prefixes;
    std::vector<std::string> probed;
};

static bool fs_dir_exists(const char *path, void *ctx) {
    auto *fs = static_cast<FakeFs *>(ctx);
    return fs->dirs.count(path) > 0;
}

static bool fs_mkdir_dir(const char *path, void *ctx) {
    auto *fs = static_cast<FakeFs *>(ctx);
    for (const auto &pfx : fs->writable_prefixes) {
        if (strncmp(path, pfx.c_str(), pfx.size()) == 0) {
            fs->dirs.insert(path);
            return true;
        }
    }
    return false;
}

static bool fs_probe_writable(const char *path, void *ctx) {
    auto *fs = static_cast<FakeFs *>(ctx);
    fs->probed.push_back(path);
    for (const auto &pfx : fs->writable_prefixes) {
        if (strncmp(path, pfx.c_str(), pfx.size()) == 0) {
            fs->dirs.insert(path);
            return true;
        }
    }
    return false;
}

static ninpia_cache_dir_ops_t make_ops(FakeFs *fs) {
    ninpia_cache_dir_ops_t ops{};
    ops.dir_exists = fs_dir_exists;
    ops.mkdir_dir = fs_mkdir_dir;
    ops.probe_writable = fs_probe_writable;
    ops.ctx = fs;
    return ops;
}

static void test_quicklook_sandbox_xpc(void) {
    // Exact macOS Tahoe QuickLookUIService Seatbelt layout:
    // DARWIN_USER_CACHE_DIR = .../C/ (root NOT writable!),
    // .../C/com.apple.quicklook.QuickLookUIService/ EXISTS and IS writable!
    FakeFs fs;
    fs.dirs.insert("/var/folders/xx/yy/C/com.apple.quicklook.QuickLookUIService");
    fs.writable_prefixes.insert("/var/folders/xx/yy/C/com.apple.quicklook.QuickLookUIService/");

    ninpia_cache_dir_inputs_t in{};
    in.darwin_cache = "/var/folders/xx/yy/C/";
    in.home_dir = "/Users/test";
    in.prog_name = "QuickLookUIService";
    in.bundle_id = "com.apple.quicklook.QuickLookUIService";
    in.is_windowserver = false;

    char out[1024]{};
    ninpia_cache_dir_ops_t ops = make_ops(&fs);
    assert(ninpia_cache_dir_resolve(&in, &ops, out, sizeof(out)));
    assert(strcmp(out, "/var/folders/xx/yy/C/com.apple.quicklook.QuickLookUIService/NinpiaMetal") == 0);
}

static void test_unsandboxed_app_shares_global_pool(void) {
    // Unsandboxed apps (Finder, Dock, Chrome, Terminal) have .../C/<bundleId> AND writable .../C/.
    // Must pick .../C/NinpiaMetal to share the 14k+ global cross-app .phxaco pool!
    FakeFs fs;
    fs.dirs.insert("/var/folders/xx/yy/C/com.apple.dock");
    fs.writable_prefixes.insert("/var/folders/xx/yy/C/");

    ninpia_cache_dir_inputs_t in{};
    in.darwin_cache = "/var/folders/xx/yy/C/";
    in.home_dir = "/Users/test";
    in.prog_name = "Dock";
    in.bundle_id = "com.apple.dock";
    in.is_windowserver = false;

    char out[1024]{};
    ninpia_cache_dir_ops_t ops = make_ops(&fs);
    assert(ninpia_cache_dir_resolve(&in, &ops, out, sizeof(out)));
    assert(strcmp(out, "/var/folders/xx/yy/C/NinpiaMetal") == 0);
}

static void test_iconservicesagent_no_double_nesting(void) {
    // iconservicesagent DARWIN_USER_CACHE_DIR ALREADY ends with /com.apple.iconservicesagent/
    // AND has an inner com.apple.iconservicesagent/ dir; must reuse .../C/com.apple.iconservicesagent/NinpiaMetal.
    FakeFs fs;
    fs.dirs.insert("/var/folders/xx/yy/C/com.apple.iconservicesagent/com.apple.iconservicesagent");
    fs.writable_prefixes.insert("/var/folders/xx/yy/C/com.apple.iconservicesagent/");

    ninpia_cache_dir_inputs_t in{};
    in.darwin_cache = "/var/folders/xx/yy/C/com.apple.iconservicesagent/";
    in.home_dir = "/Users/test";
    in.prog_name = "iconservicesagent";
    in.bundle_id = "com.apple.iconservicesagent";
    in.is_windowserver = false;

    char out[1024]{};
    ninpia_cache_dir_ops_t ops = make_ops(&fs);
    assert(ninpia_cache_dir_resolve(&in, &ops, out, sizeof(out)));
    assert(strcmp(out, "/var/folders/xx/yy/C/com.apple.iconservicesagent/NinpiaMetal") == 0);

    // Even if root wasn't writable, path_ends_with_component prevents double nesting!
    assert(ninpia_cache_path_ends_with_component("/var/folders/xx/yy/C/com.apple.iconservicesagent/", "com.apple.iconservicesagent"));
    assert(!ninpia_cache_path_ends_with_component("/var/folders/xx/yy/C/", "com.apple.iconservicesagent"));
}

static void test_windowserver_strict_seatbelt(void) {
    // WindowServer MUST create .../C/WindowServer if missing and NEVER probe shared or $HOME.
    FakeFs fs;
    fs.writable_prefixes.insert("/var/folders/zz/C/WindowServer");

    ninpia_cache_dir_inputs_t in{};
    in.darwin_cache = "/var/folders/zz/C/";
    in.home_dir = "/var/empty";
    in.prog_name = "WindowServer";
    in.bundle_id = "com.apple.WindowServer";
    in.is_windowserver = true;

    char out[1024]{};
    ninpia_cache_dir_ops_t ops = make_ops(&fs);
    assert(ninpia_cache_dir_resolve(&in, &ops, out, sizeof(out)));
    assert(strcmp(out, "/var/folders/zz/C/WindowServer/NinpiaMetal") == 0);
    assert(fs.probed.size() == 1);

    // If WindowServer dir is unwritable, must cleanly fail (never touch shared/HOME)
    FakeFs ro;
    ninpia_cache_dir_ops_t ro_ops = make_ops(&ro);
    assert(!ninpia_cache_dir_resolve(&in, &ro_ops, out, sizeof(out)));
    assert(ro.probed.empty());
}

static void test_home_bundle_fallback_and_security(void) {
    // Sandbox allowing $HOME/Library/Caches/<bundleId> when DARWIN_USER_CACHE_DIR is unavailable
    FakeFs fs;
    fs.dirs.insert("/Users/test/Library/Caches/com.example.App");
    fs.writable_prefixes.insert("/Users/test/Library/Caches/com.example.App/");

    ninpia_cache_dir_inputs_t in{};
    in.darwin_cache = "/var/folders/xx/yy/C/";
    in.home_dir = "/Users/test";
    in.prog_name = "App";
    in.bundle_id = "com.example.App";
    in.is_windowserver = false;

    char out[1024]{};
    ninpia_cache_dir_ops_t ops = make_ops(&fs);
    assert(ninpia_cache_dir_resolve(&in, &ops, out, sizeof(out)));
    assert(strcmp(out, "/Users/test/Library/Caches/com.example.App/NinpiaMetal") == 0);

    // Path traversal & unsafe components MUST be rejected
    assert(!ninpia_cache_component_safe(nullptr));
    assert(!ninpia_cache_component_safe(""));
    assert(!ninpia_cache_component_safe(".hidden"));
    assert(!ninpia_cache_component_safe("../tmp"));
    assert(!ninpia_cache_component_safe("a/b"));
    assert(!ninpia_cache_component_safe("a\\b"));
    assert(!ninpia_cache_component_safe("foo..bar"));
    assert(ninpia_cache_component_safe("com.apple.quicklook.QuickLookUIService"));

    // Env override wins over everything
    FakeFs efs;
    efs.writable_prefixes.insert("/custom/cache");
    in.env_cache_dir = "/custom/cache";
    ninpia_cache_dir_ops_t eops = make_ops(&efs);
    assert(ninpia_cache_dir_resolve(&in, &eops, out, sizeof(out)));
    assert(strcmp(out, "/custom/cache") == 0);
}

static void test_legacy_pool_continuity(void) {
    FakeFs fs;
    fs.dirs.insert("/var/folders/bs/C");
    fs.dirs.insert("/var/folders/bs/C/PhxNativeMetal");
    fs.writable_prefixes.insert("/var/folders/bs/C");

    ninpia_cache_dir_inputs_t in{};
    in.darwin_cache = "/var/folders/bs/C";
    in.prog_name = "Safari";
    in.bundle_id = "com.apple.Safari";
    in.is_windowserver = false;

    ninpia_cache_dir_ops_t ops = make_ops(&fs);
    char out[256] = {};
    // When pre-existing PhxNativeMetal pool exists (and NinpiaMetal does not), reuse it
    assert(ninpia_cache_dir_resolve(&in, &ops, out, sizeof(out)));
    assert(strcmp(out, "/var/folders/bs/C/PhxNativeMetal") == 0);

    // Once NinpiaMetal exists alongside it, NinpiaMetal wins
    fs.dirs.insert("/var/folders/bs/C/NinpiaMetal");
    assert(ninpia_cache_dir_resolve(&in, &ops, out, sizeof(out)));
    assert(strcmp(out, "/var/folders/bs/C/NinpiaMetal") == 0);
}

int main(void) {
    test_quicklook_sandbox_xpc();
    test_unsandboxed_app_shares_global_pool();
    test_iconservicesagent_no_double_nesting();
    test_windowserver_strict_seatbelt();
    test_home_bundle_fallback_and_security();
    test_legacy_pool_continuity();
    printf("PASS: test_ninpia_cache_dir_policy_unit (QuickLook XPC Seatbelt, unsandboxed shared pool, iconservicesagent no double-nesting, WindowServer isolation, HOME bundle fallback, legacy pool continuity, path traversal hardening)\n");
    return 0;
}
