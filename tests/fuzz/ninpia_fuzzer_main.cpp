// SPDX-License-Identifier: MIT
// Copyright (c) 2026 ninpia Contributors
//
// ninpia_fuzzer_main.cpp — Clean-room SanitizerCoverage-guided libFuzzer-compatible
// driver runtime for Apple CommandLineTools (where `-fsanitize=fuzzer-no-link`
// emits full inline-8bit-counters + trace-cmp hooks, without libclang_rt.fuzzer_osx.a).
//
// Hooks:
//   - __sanitizer_cov_8bit_counters_init / __sanitizer_cov_pcs_init
//   - __sanitizer_cov_trace_{const_,}cmp{1,2,4,8}, __sanitizer_cov_trace_switch
//   - __sanitizer_cov_trace_pc_indir, __sanitizer_cov_trace_div{4,8}, __sanitizer_cov_trace_gep
//   - __sanitizer_set_death_callback + POSIX crash/timeout signal handlers
//
// Standard target ABI:
//   extern "C" int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size);
//   extern "C" int LLVMFuzzerInitialize(int *argc, char ***argv); // optional weak

#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <dirent.h>
#include <errno.h>
#include <execinfo.h>
#include <fcntl.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <unistd.h>

#include <algorithm>
#include <string>
#include <unordered_set>
#include <vector>

extern "C" {
int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size);
__attribute__((weak)) int LLVMFuzzerInitialize(int *argc, char ***argv) {
    (void)argc;
    (void)argv;
    return 0;
}
__attribute__((weak_import)) void __sanitizer_set_death_callback(void (*callback)(void));
}

namespace {

constexpr size_t kMaxCovRegions = 256u;
constexpr size_t kTorcSize = 1024u; // power of 2
constexpr size_t kMaxCrashBuf = 4u * 1024u * 1024u;

struct CovRegion {
    uint8_t *start;
    uint8_t *stop;
};

// Static POD storage initialized before dynamic ctors run.
CovRegion g_regions[kMaxCovRegions];
size_t g_num_regions = 0u;
size_t g_total_counters = 0u;
size_t g_total_pcs = 0u;

struct TorcEntry {
    uint64_t a;
    uint64_t b;
    uint8_t width; // 1, 2, 4, or 8 bytes
};

TorcEntry g_torc[kTorcSize];
uint32_t g_torc_idx = 0u;
volatile bool g_tracing = false;

// Crash artifact state (async-signal-safe).
uint8_t g_cur_input[kMaxCrashBuf];
volatile size_t g_cur_size = 0u;
volatile uint64_t g_cur_iter = 0u;
volatile uint64_t g_cur_seed = 0u;
volatile bool g_in_target = false;
volatile sig_atomic_t g_crash_written = 0;
char g_artifact_prefix[512] = "./";
alignas(16) uint8_t g_alt_stack[65536];

static uint64_t fnv1a64(const uint8_t *data, size_t size) {
    uint64_t h = 14695981039346656037ull;
    for (size_t i = 0; i < size; ++i) {
        h ^= data[i];
        h *= 1099511628211ull;
    }
    return h;
}

static size_t fmt_u64_hex(char *out, uint64_t v) {
    static const char kHex[] = "0123456789abcdef";
    for (int i = 15; i >= 0; --i) {
        out[15 - i] = kHex[(v >> (i * 4)) & 0xFu];
    }
    out[16] = '\0';
    return 16u;
}

static size_t fmt_u64_dec(char *out, uint64_t v) {
    char tmp[32];
    size_t n = 0;
    do {
        tmp[n++] = static_cast<char>('0' + (v % 10u));
        v /= 10u;
    } while (v != 0u);
    for (size_t i = 0; i < n; ++i) {
        out[i] = tmp[n - 1u - i];
    }
    out[n] = '\0';
    return n;
}

static void write_all_fd(int fd, const void *buf, size_t len) {
    const uint8_t *p = static_cast<const uint8_t *>(buf);
    while (len > 0u) {
        ssize_t w = ::write(fd, p, len);
        if (w <= 0) {
            if (w < 0 && errno == EINTR) continue;
            break;
        }
        p += static_cast<size_t>(w);
        len -= static_cast<size_t>(w);
    }
}

static void save_artifact_async_safe(const char *kind) {
    if (g_crash_written) return;
    g_crash_written = 1;
    if (!g_in_target) return;

    const size_t sz = g_cur_size <= kMaxCrashBuf ? g_cur_size : kMaxCrashBuf;
    const uint64_t h = fnv1a64(g_cur_input, sz);

    char path[700];
    size_t pos = 0u;
    for (size_t i = 0; g_artifact_prefix[i] && pos < 500u; ++i) {
        path[pos++] = g_artifact_prefix[i];
    }
    for (size_t i = 0; kind[i] && pos < 560u; ++i) {
        path[pos++] = kind[i];
    }
    path[pos++] = '-';
    pos += fmt_u64_hex(path + pos, h);
    const char *ext = ".seed";
    for (size_t i = 0; ext[i]; ++i) path[pos++] = ext[i];
    path[pos] = '\0';

    int fd = ::open(path, O_CREAT | O_WRONLY | O_TRUNC, 0644);
    if (fd >= 0) {
        write_all_fd(fd, g_cur_input, sz);
        ::close(fd);
    }

    char msg[1024];
    size_t mp = 0u;
    auto append = [&](const char *s) {
        while (*s && mp + 1u < sizeof(msg)) msg[mp++] = *s++;
    };
    char num[32];
    append("\n==NINPIA-FUZZER== ");
    append(kind);
    append(" at iter=");
    fmt_u64_dec(num, g_cur_iter);
    append(num);
    append(" seed=");
    fmt_u64_dec(num, g_cur_seed);
    append(num);
    append(" size=");
    fmt_u64_dec(num, sz);
    append(num);
    append(" artifact=");
    append(path);
    append("\n");
    write_all_fd(STDERR_FILENO, msg, mp);
}

static void on_sanitizer_death() {
    save_artifact_async_safe("crash");
}

static void on_fatal_signal(int sig) {
    if (sig == SIGALRM) {
        save_artifact_async_safe("timeout");
    } else {
        save_artifact_async_safe("crash");
    }
    void *frames[32];
    int n = backtrace(frames, 32);
    backtrace_symbols_fd(frames, n, STDERR_FILENO);
    struct sigaction sa{};
    sa.sa_handler = SIG_DFL;
    sigemptyset(&sa.sa_mask);
    sigaction(sig, &sa, nullptr);
    raise(sig);
}

inline void record_cmp(uint64_t a, uint64_t b, uint8_t width) {
    if (!g_tracing || a == b) return;
    // Skip trivial 0/1 comparisons that drown out magic-byte constants.
    if (width >= 2u && a <= 1u && b <= 1u) return;
    const uint32_t slot = (g_torc_idx++) & (kTorcSize - 1u);
    g_torc[slot] = {a, b, width};
}

// AFL/libFuzzer 8-bit counter bucket -> bitmask in uint8_t.
inline uint8_t counter_bucket_bit(uint8_t c) {
    if (c == 0u) return 0u;
    if (c == 1u) return 1u << 0;
    if (c == 2u) return 1u << 1;
    if (c == 3u) return 1u << 2;
    if (c <= 7u) return 1u << 3;
    if (c <= 15u) return 1u << 4;
    if (c <= 31u) return 1u << 5;
    if (c <= 127u) return 1u << 6;
    return 1u << 7;
}

class Rng {
public:
    explicit Rng(uint64_t seed) : s_(seed ? seed : 0x9e3779b97f4a7c15ull) {}

    uint64_t next() {
        uint64_t x = s_;
        x ^= x >> 12;
        x ^= x << 25;
        x ^= x >> 27;
        s_ = x;
        return x * 2685821657736338717ull;
    }

    size_t uniform(size_t n) {
        return n ? static_cast<size_t>(next() % n) : 0u;
    }

    bool one_in(size_t n) {
        return n <= 1u || uniform(n) == 0u;
    }

private:
    uint64_t s_;
};

static double now_sec() {
    struct timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<double>(ts.tv_sec) + static_cast<double>(ts.tv_nsec) * 1e-9;
}

static size_t current_rss_mb() {
    struct rusage ru{};
    if (getrusage(RUSAGE_SELF, &ru) != 0) return 0u;
#ifdef __APPLE__
    return static_cast<size_t>(ru.ru_maxrss) / (1024u * 1024u);
#else
    return static_cast<size_t>(ru.ru_maxrss) / 1024u;
#endif
}

static bool read_file(const std::string &path, std::vector<uint8_t> &out) {
    FILE *f = std::fopen(path.c_str(), "rb");
    if (!f) return false;
    if (std::fseek(f, 0, SEEK_END) != 0) {
        std::fclose(f);
        return false;
    }
    const long sz = std::ftell(f);
    if (sz < 0) {
        std::fclose(f);
        return false;
    }
    std::rewind(f);
    out.resize(static_cast<size_t>(sz));
    if (sz > 0) {
        const size_t got = std::fread(out.data(), 1u, out.size(), f);
        if (got != out.size()) {
            std::fclose(f);
            return false;
        }
    }
    std::fclose(f);
    return true;
}

static bool write_file(const std::string &path, const uint8_t *data, size_t size) {
    FILE *f = std::fopen(path.c_str(), "wb");
    if (!f) return false;
    const bool ok = (size == 0u) || (std::fwrite(data, 1u, size, f) == size);
    std::fclose(f);
    return ok;
}

static bool is_dir(const std::string &path) {
    struct stat st{};
    return stat(path.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
}

static void parse_dict_file(const std::string &path, std::vector<std::vector<uint8_t>> &dict) {
    FILE *f = std::fopen(path.c_str(), "r");
    if (!f) {
        std::fprintf(stderr, "WARN: cannot open dict %s\n", path.c_str());
        return;
    }
    char line[4096];
    while (std::fgets(line, sizeof(line), f)) {
        const char *p = line;
        while (*p == ' ' || *p == '\t') ++p;
        if (*p == '\0' || *p == '#' || *p == '\n' || *p == '\r') continue;
        const char *q1 = std::strchr(p, '"');
        if (!q1) continue;
        ++q1;
        std::vector<uint8_t> tok;
        while (*q1 && *q1 != '"') {
            if (*q1 == '\\' && q1[1]) {
                ++q1;
                if (*q1 == 'x' && q1[1] && q1[2]) {
                    char hex[3] = {q1[1], q1[2], '\0'};
                    tok.push_back(static_cast<uint8_t>(std::strtoul(hex, nullptr, 16)));
                    q1 += 3;
                    continue;
                } else if (*q1 == 'n') {
                    tok.push_back('\n');
                } else if (*q1 == 'r') {
                    tok.push_back('\r');
                } else if (*q1 == 't') {
                    tok.push_back('\t');
                } else if (*q1 == '0') {
                    tok.push_back(0u);
                } else {
                    tok.push_back(static_cast<uint8_t>(*q1));
                }
                ++q1;
            } else {
                tok.push_back(static_cast<uint8_t>(*q1++));
            }
        }
        if (!tok.empty()) dict.push_back(std::move(tok));
    }
    std::fclose(f);
}

struct CorpusEntry {
    std::vector<uint8_t> data;
    uint64_t hash = 0u;
    uint32_t new_features = 0u;
    uint32_t exec_hits = 0u;
};

static const int8_t kInteresting8[] = {-128, -1, 0, 1, 16, 32, 64, 100, 127};
static const int16_t kInteresting16[] = {-32768, -129, 128, 255, 256, 512, 1000, 1024, 4096, 32767};
static const int32_t kInteresting32[] = {
    -2147483648, -100663046, -32769, 32768, 65535, 65536, 100663045, 2147483647
};

static void encode_int_bytes(uint64_t val, uint8_t width, bool big_endian, uint8_t out[8]) {
    if (big_endian) {
        for (uint8_t i = 0; i < width; ++i) {
            out[width - 1u - i] = static_cast<uint8_t>((val >> (i * 8u)) & 0xFFu);
        }
    } else {
        for (uint8_t i = 0; i < width; ++i) {
            out[i] = static_cast<uint8_t>((val >> (i * 8u)) & 0xFFu);
        }
    }
}

static void mutate_once(std::vector<uint8_t> &buf,
                        size_t max_len,
                        const std::vector<CorpusEntry> &corpus,
                        const std::vector<std::vector<uint8_t>> &dict,
                        Rng &rng) {
    if (buf.empty()) {
        const size_t n = 1u + rng.uniform(std::min<size_t>(max_len, 32u));
        buf.resize(n);
        for (size_t i = 0; i < n; ++i) buf[i] = static_cast<uint8_t>(rng.next());
        return;
    }

    const size_t op = rng.uniform(14u);
    switch (op) {
    case 0: { // Flip single bit
        const size_t pos = rng.uniform(buf.size());
        buf[pos] ^= static_cast<uint8_t>(1u << rng.uniform(8u));
        break;
    }
    case 1: { // Flip 1..4 consecutive bytes or overwrite with random byte
        const size_t pos = rng.uniform(buf.size());
        if (rng.one_in(2u)) {
            buf[pos] = static_cast<uint8_t>(rng.next());
        } else {
            const size_t n = std::min(buf.size() - pos, 1u + rng.uniform(4u));
            for (size_t i = 0; i < n; ++i) buf[pos + i] ^= 0xFFu;
        }
        break;
    }
    case 2: { // Arithmetic add/sub on 8/16/32-bit value
        const int32_t delta = static_cast<int32_t>(1u + rng.uniform(35u)) * (rng.one_in(2u) ? 1 : -1);
        const size_t w_pick = rng.uniform(3u);
        if (w_pick == 0u || buf.size() < 2u) {
            const size_t pos = rng.uniform(buf.size());
            buf[pos] = static_cast<uint8_t>(buf[pos] + delta);
        } else if (w_pick == 1u || buf.size() < 4u) {
            const size_t pos = rng.uniform(buf.size() - 1u);
            uint16_t v = 0;
            std::memcpy(&v, buf.data() + pos, 2u);
            if (rng.one_in(3u)) v = __builtin_bswap16(static_cast<uint16_t>(__builtin_bswap16(v) + delta));
            else v = static_cast<uint16_t>(v + delta);
            std::memcpy(buf.data() + pos, &v, 2u);
        } else {
            const size_t pos = rng.uniform(buf.size() - 3u);
            uint32_t v = 0;
            std::memcpy(&v, buf.data() + pos, 4u);
            if (rng.one_in(3u)) v = __builtin_bswap32(__builtin_bswap32(v) + static_cast<uint32_t>(delta));
            else v = v + static_cast<uint32_t>(delta);
            std::memcpy(buf.data() + pos, &v, 4u);
        }
        break;
    }
    case 3: { // Interesting 8/16/32-bit values
        const size_t w_pick = rng.uniform(3u);
        if (w_pick == 0u || buf.size() < 2u) {
            const size_t pos = rng.uniform(buf.size());
            buf[pos] = static_cast<uint8_t>(kInteresting8[rng.uniform(sizeof(kInteresting8))]);
        } else if (w_pick == 1u || buf.size() < 4u) {
            const size_t pos = rng.uniform(buf.size() - 1u);
            uint16_t v = static_cast<uint16_t>(
                kInteresting16[rng.uniform(sizeof(kInteresting16) / sizeof(kInteresting16[0]))]);
            if (rng.one_in(2u)) v = __builtin_bswap16(v);
            std::memcpy(buf.data() + pos, &v, 2u);
        } else {
            const size_t pos = rng.uniform(buf.size() - 3u);
            uint32_t v = static_cast<uint32_t>(
                kInteresting32[rng.uniform(sizeof(kInteresting32) / sizeof(kInteresting32[0]))]);
            if (rng.one_in(2u)) v = __builtin_bswap32(v);
            std::memcpy(buf.data() + pos, &v, 4u);
        }
        break;
    }
    case 4: { // Erase byte slice
        if (buf.size() > 1u) {
            const size_t max_del = std::min<size_t>(buf.size() - 1u, std::max<size_t>(1u, buf.size() / 4u));
            const size_t del = 1u + rng.uniform(max_del);
            const size_t pos = rng.uniform(buf.size() - del + 1u);
            buf.erase(buf.begin() + static_cast<ptrdiff_t>(pos),
                      buf.begin() + static_cast<ptrdiff_t>(pos + del));
        }
        break;
    }
    case 5: { // Insert random or repeated bytes
        if (buf.size() < max_len) {
            const size_t avail = max_len - buf.size();
            const size_t ins = 1u + rng.uniform(std::min<size_t>(avail, 32u));
            const size_t pos = rng.uniform(buf.size() + 1u);
            const uint8_t fill = static_cast<uint8_t>(rng.next());
            const bool repeat = rng.one_in(2u);
            buf.insert(buf.begin() + static_cast<ptrdiff_t>(pos), ins, fill);
            if (!repeat) {
                for (size_t i = 0; i < ins; ++i) buf[pos + i] = static_cast<uint8_t>(rng.next());
            }
        }
        break;
    }
    case 6: { // Duplicate / copy internal chunk
        if (buf.size() >= 2u) {
            const size_t max_blk = std::min<size_t>(buf.size(), 64u);
            const size_t blk = 1u + rng.uniform(max_blk);
            const size_t src = rng.uniform(buf.size() - blk + 1u);
            std::vector<uint8_t> tmp(buf.begin() + static_cast<ptrdiff_t>(src),
                                     buf.begin() + static_cast<ptrdiff_t>(src + blk));
            if (rng.one_in(2u) && buf.size() + blk <= max_len) {
                const size_t dst = rng.uniform(buf.size() + 1u);
                buf.insert(buf.begin() + static_cast<ptrdiff_t>(dst), tmp.begin(), tmp.end());
            } else {
                const size_t dst = rng.uniform(buf.size() - blk + 1u);
                std::memcpy(buf.data() + dst, tmp.data(), blk);
            }
        }
        break;
    }
    case 7: { // Shuffle small slice
        if (buf.size() >= 2u) {
            const size_t len = 2u + rng.uniform(std::min<size_t>(buf.size() - 1u, 16u));
            const size_t pos = rng.uniform(buf.size() - len + 1u);
            for (size_t i = len - 1u; i > 0u; --i) {
                const size_t j = rng.uniform(i + 1u);
                std::swap(buf[pos + i], buf[pos + j]);
            }
        }
        break;
    }
    case 8:
    case 9: { // Cross-over with another corpus entry
        if (corpus.size() >= 2u) {
            const auto &other = corpus[rng.uniform(corpus.size())].data;
            if (!other.empty()) {
                const size_t split_a = rng.uniform(buf.size() + 1u);
                const size_t split_b = rng.uniform(other.size());
                const size_t take_b = std::min(other.size() - split_b,
                                               max_len > split_a ? max_len - split_a : 0u);
                if (rng.one_in(2u)) {
                    // Splice tail
                    buf.resize(split_a);
                    buf.insert(buf.end(),
                               other.begin() + static_cast<ptrdiff_t>(split_b),
                               other.begin() + static_cast<ptrdiff_t>(split_b + take_b));
                } else if (take_b > 0u && buf.size() > 0u) {
                    // Overwrite window from other
                    const size_t pos = rng.uniform(buf.size());
                    const size_t n = std::min({take_b, buf.size() - pos, size_t(128u)});
                    std::memcpy(buf.data() + pos, other.data() + split_b, n);
                }
            }
        }
        break;
    }
    case 10:
    case 11: { // Dictionary token overwrite or insert
        if (!dict.empty()) {
            const auto &tok = dict[rng.uniform(dict.size())];
            if (!tok.empty()) {
                if (rng.one_in(2u) && buf.size() + tok.size() <= max_len) {
                    const size_t pos = rng.uniform(buf.size() + 1u);
                    buf.insert(buf.begin() + static_cast<ptrdiff_t>(pos), tok.begin(), tok.end());
                } else if (buf.size() >= tok.size()) {
                    const size_t pos = rng.uniform(buf.size() - tok.size() + 1u);
                    std::memcpy(buf.data() + pos, tok.data(), tok.size());
                }
            }
        }
        break;
    }
    case 12:
    case 13: { // TORC CMP-guided substitution (magic bytes / compare operands!)
        const TorcEntry e = g_torc[rng.uniform(kTorcSize)];
        if (e.width == 1u || e.width == 2u || e.width == 4u || e.width == 8u) {
            const bool swap_ab = rng.one_in(2u);
            const uint64_t needle_v = swap_ab ? e.b : e.a;
            const uint64_t repl_v = swap_ab ? e.a : e.b;
            const bool be = rng.one_in(3u);
            uint8_t needle[8], repl[8];
            encode_int_bytes(needle_v, e.width, be, needle);
            encode_int_bytes(repl_v, e.width, be, repl);

            bool replaced = false;
            if (buf.size() >= e.width) {
                // Search from a random offset for needle and replace with repl.
                const size_t start = rng.uniform(buf.size() - e.width + 1u);
                const size_t scan_limit = std::min<size_t>(buf.size() - e.width + 1u, 512u);
                for (size_t k = 0; k < scan_limit; ++k) {
                    const size_t pos = (start + k) % (buf.size() - e.width + 1u);
                    if (std::memcmp(buf.data() + pos, needle, e.width) == 0) {
                        std::memcpy(buf.data() + pos, repl, e.width);
                        replaced = true;
                        break;
                    }
                }
                if (!replaced) {
                    const size_t pos = rng.uniform(buf.size() - e.width + 1u);
                    std::memcpy(buf.data() + pos, repl, e.width);
                }
            }
        }
        break;
    }
    default:
        break;
    }
    if (buf.size() > max_len) buf.resize(max_len);
}

static void reset_counters() {
    for (size_t r = 0; r < g_num_regions; ++r) {
        const size_t len = static_cast<size_t>(g_regions[r].stop - g_regions[r].start);
        std::memset(g_regions[r].start, 0, len);
    }
}

struct CovStats {
    size_t new_edges = 0u;
    size_t new_features = 0u;
};

static CovStats harvest_coverage(std::vector<uint8_t> &global_ft,
                                 size_t &total_edges,
                                 size_t &total_features) {
    CovStats st{};
    size_t offset = 0u;
    for (size_t r = 0; r < g_num_regions; ++r) {
        uint8_t *p = g_regions[r].start;
        const size_t len = static_cast<size_t>(g_regions[r].stop - p);
        size_t i = 0u;
        // Fast 64-bit word scan skips untouched edges in 1 cycle.
        while (i + 8u <= len) {
            uint64_t word = 0u;
            std::memcpy(&word, p + i, 8u);
            if (word != 0u) {
                for (size_t b = 0; b < 8u; ++b) {
                    const uint8_t c = p[i + b];
                    if (c != 0u) {
                        const uint8_t bit = counter_bucket_bit(c);
                        uint8_t &g = global_ft[offset + i + b];
                        if ((g & bit) == 0u) {
                            if (g == 0u) {
                                ++total_edges;
                                ++st.new_edges;
                            }
                            g |= bit;
                            ++total_features;
                            ++st.new_features;
                        }
                    }
                }
            }
            i += 8u;
        }
        for (; i < len; ++i) {
            const uint8_t c = p[i];
            if (c != 0u) {
                const uint8_t bit = counter_bucket_bit(c);
                uint8_t &g = global_ft[offset + i];
                if ((g & bit) == 0u) {
                    if (g == 0u) {
                        ++total_edges;
                        ++st.new_edges;
                    }
                    g |= bit;
                    ++total_features;
                    ++st.new_features;
                }
            }
        }
        offset += len;
    }
    return st;
}

static void arm_timeout(int timeout_sec) {
    if (timeout_sec <= 0) return;
    struct itimerval it{};
    it.it_value.tv_sec = timeout_sec;
    setitimer(ITIMER_REAL, &it, nullptr);
}

static void disarm_timeout(int timeout_sec) {
    if (timeout_sec <= 0) return;
    struct itimerval it{};
    setitimer(ITIMER_REAL, &it, nullptr);
}

static void run_one_input(const uint8_t *data, size_t size, int timeout_sec) {
    const size_t copy_sz = std::min(size, kMaxCrashBuf);
    if (copy_sz > 0u) std::memcpy(g_cur_input, data, copy_sz);
    g_cur_size = copy_sz;
    g_in_target = true;
    reset_counters();
    g_tracing = true;
    arm_timeout(timeout_sec);
    (void)LLVMFuzzerTestOneInput(data, size);
    disarm_timeout(timeout_sec);
    g_tracing = false;
    g_in_target = false;
}

} // namespace

// SanitizerCoverage runtime callbacks (exact ABI emitted by clang -fsanitize=fuzzer-no-link).
extern "C" {

void __sanitizer_cov_8bit_counters_init(uint8_t *start, uint8_t *stop) {
    if (!start || stop <= start) return;
    if (g_num_regions < kMaxCovRegions) {
        g_regions[g_num_regions++] = {start, stop};
        g_total_counters += static_cast<size_t>(stop - start);
    }
}

void __sanitizer_cov_pcs_init(const uintptr_t *pcs_beg, const uintptr_t *pcs_end) {
    if (pcs_beg && pcs_end > pcs_beg) {
        g_total_pcs += static_cast<size_t>(pcs_end - pcs_beg) / 2u;
    }
}

void __sanitizer_cov_trace_cmp1(uint8_t a, uint8_t b) { record_cmp(a, b, 1u); }
void __sanitizer_cov_trace_cmp2(uint16_t a, uint16_t b) { record_cmp(a, b, 2u); }
void __sanitizer_cov_trace_cmp4(uint32_t a, uint32_t b) { record_cmp(a, b, 4u); }
void __sanitizer_cov_trace_cmp8(uint64_t a, uint64_t b) { record_cmp(a, b, 8u); }

void __sanitizer_cov_trace_const_cmp1(uint8_t a, uint8_t b) { record_cmp(a, b, 1u); }
void __sanitizer_cov_trace_const_cmp2(uint16_t a, uint16_t b) { record_cmp(a, b, 2u); }
void __sanitizer_cov_trace_const_cmp4(uint32_t a, uint32_t b) { record_cmp(a, b, 4u); }
void __sanitizer_cov_trace_const_cmp8(uint64_t a, uint64_t b) { record_cmp(a, b, 8u); }

void __sanitizer_cov_trace_switch(uint64_t val, uint64_t *cases) {
    if (!g_tracing || !cases) return;
    const uint64_t n = cases[0];
    const uint64_t bits = cases[1];
    const uint8_t w = bits <= 8u ? 1u : (bits <= 16u ? 2u : (bits <= 32u ? 4u : 8u));
    const uint64_t cap = n > 16u ? 16u : n;
    for (uint64_t i = 0; i < cap; ++i) {
        record_cmp(val, cases[2u + i], w);
    }
}

void __sanitizer_cov_trace_div4(uint32_t val) { record_cmp(val, 0u, 4u); }
void __sanitizer_cov_trace_div8(uint64_t val) { record_cmp(val, 0u, 8u); }
void __sanitizer_cov_trace_gep(uintptr_t idx) { (void)idx; }
void __sanitizer_cov_trace_pc_indir(uintptr_t callee) { (void)callee; }
void __sanitizer_cov_trace_pc_guard_init(uint32_t *start, uint32_t *stop) { (void)start; (void)stop; }
void __sanitizer_cov_trace_pc_guard(uint32_t *guard) { (void)guard; }

} // extern "C"

int main(int argc, char **argv) {
    if (LLVMFuzzerInitialize) {
        int rc = LLVMFuzzerInitialize(&argc, &argv);
        if (rc != 0) return rc;
    }

    int64_t max_runs = -1; // -1 = default (0 if explicit files only, else unlimited/time)
    double max_total_time = 0.0;
    size_t max_len = 65536u;
    uint64_t seed = 0u;
    int timeout_sec = 10;
    bool print_final_stats = false;
    bool save_corpus = true;
    std::string dict_path;
    std::vector<std::string> corpus_dirs;
    std::vector<std::string> replay_files;

    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg.rfind("-runs=", 0) == 0) {
            max_runs = std::strtoll(arg.c_str() + 6, nullptr, 10);
        } else if (arg.rfind("-max_total_time=", 0) == 0) {
            max_total_time = std::strtod(arg.c_str() + 16, nullptr);
        } else if (arg.rfind("-max_len=", 0) == 0) {
            const unsigned long long v = std::strtoull(arg.c_str() + 9, nullptr, 10);
            if (v > 0u) max_len = static_cast<size_t>(std::min<unsigned long long>(v, kMaxCrashBuf));
        } else if (arg.rfind("-seed=", 0) == 0) {
            seed = std::strtoull(arg.c_str() + 6, nullptr, 10);
        } else if (arg.rfind("-timeout=", 0) == 0) {
            timeout_sec = std::atoi(arg.c_str() + 9);
        } else if (arg.rfind("-dict=", 0) == 0) {
            dict_path = arg.substr(6);
        } else if (arg.rfind("-artifact_prefix=", 0) == 0) {
            std::snprintf(g_artifact_prefix, sizeof(g_artifact_prefix), "%s", arg.c_str() + 17);
        } else if (arg.rfind("-print_final_stats=", 0) == 0) {
            print_final_stats = (std::atoi(arg.c_str() + 19) != 0);
        } else if (arg.rfind("-save_corpus=", 0) == 0) {
            save_corpus = (std::atoi(arg.c_str() + 13) != 0);
        } else if (arg.empty() || arg[0] == '-') {
            // Ignore unknown libFuzzer compatibility flags (e.g. -rss_limit_mb=...) cleanly.
            continue;
        } else {
            if (is_dir(arg)) corpus_dirs.push_back(arg);
            else replay_files.push_back(arg);
        }
    }

    if (seed == 0u) {
        struct timespec ts{};
        clock_gettime(CLOCK_REALTIME, &ts);
        seed = static_cast<uint64_t>(ts.tv_sec) ^
               (static_cast<uint64_t>(ts.tv_nsec) << 17) ^
               static_cast<uint64_t>(getpid());
    }
    g_cur_seed = seed;

    stack_t ss{};
    ss.ss_sp = g_alt_stack;
    ss.ss_size = sizeof(g_alt_stack);
    ss.ss_flags = 0;
    (void)sigaltstack(&ss, nullptr);

    if (__sanitizer_set_death_callback) {
        __sanitizer_set_death_callback(on_sanitizer_death);
    }
    struct sigaction sa{};
    sa.sa_handler = on_fatal_signal;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = SA_NODEFER | SA_ONSTACK;
    const int sigs[] = {SIGABRT, SIGSEGV, SIGBUS, SIGFPE, SIGILL, SIGALRM};
    for (int s : sigs) sigaction(s, &sa, nullptr);

    std::vector<std::vector<uint8_t>> dict;
    if (!dict_path.empty()) {
        parse_dict_file(dict_path, dict);
    }

    std::vector<uint8_t> global_ft(g_total_counters, 0u);
    size_t total_edges = 0u;
    size_t total_features = 0u;
    std::vector<CorpusEntry> corpus;
    std::unordered_set<uint64_t> seen_hashes;

    std::fprintf(stderr,
                 "INFO: ninpia-fuzzer (SanCov inline-8bit-counters=%zu regions=%zu pcs=%zu) "
                 "seed=%llu max_len=%zu dict=%zu\n",
                 g_total_counters, g_num_regions, g_total_pcs,
                 static_cast<unsigned long long>(seed), max_len, dict.size());

    // Direct file replay mode (reproducing crashes or verifying regression seeds).
    if (!replay_files.empty() && corpus_dirs.empty() && max_runs < 0) {
        size_t ok_cnt = 0u;
        for (const auto &path : replay_files) {
            std::vector<uint8_t> bytes;
            if (!read_file(path, bytes)) {
                std::fprintf(stderr, "ERROR: failed to read %s\n", path.c_str());
                return 1;
            }
            g_cur_iter = ++ok_cnt;
            run_one_input(bytes.data(), bytes.size(), timeout_sec);
            (void)harvest_coverage(global_ft, total_edges, total_features);
        }
        std::fprintf(stderr, "INFO: replayed %zu files cleanly (cov: %zu ft: %zu rss: %zuMb)\n",
                     ok_cnt, total_edges, total_features, current_rss_mb());
        return 0;
    }

    // Load seed corpus from directories and/or files.
    auto ingest_seed = [&](std::vector<uint8_t> &&bytes) {
        if (bytes.size() > max_len) bytes.resize(max_len);
        const uint64_t h = fnv1a64(bytes.data(), bytes.size());
        if (!seen_hashes.insert(h).second) return;
        g_cur_iter = 0u;
        run_one_input(bytes.data(), bytes.size(), timeout_sec);
        const CovStats st = harvest_coverage(global_ft, total_edges, total_features);
        CorpusEntry ce;
        ce.data = std::move(bytes);
        ce.hash = h;
        ce.new_features = static_cast<uint32_t>(st.new_features);
        corpus.push_back(std::move(ce));
    };

    for (const auto &f : replay_files) {
        std::vector<uint8_t> b;
        if (read_file(f, b)) ingest_seed(std::move(b));
    }
    for (const auto &dir : corpus_dirs) {
        DIR *dp = opendir(dir.c_str());
        if (!dp) continue;
        std::vector<std::string> names;
        while (struct dirent *de = readdir(dp)) {
            if (de->d_name[0] == '.') continue;
            names.emplace_back(de->d_name);
        }
        closedir(dp);
        std::sort(names.begin(), names.end());
        for (const auto &n : names) {
            const std::string full = dir + "/" + n;
            if (is_dir(full)) continue;
            std::vector<uint8_t> b;
            if (read_file(full, b)) ingest_seed(std::move(b));
        }
    }

    if (corpus.empty()) {
        std::vector<uint8_t> empty_seed;
        ingest_seed(std::move(empty_seed));
    }

    size_t corpus_bytes = 0u;
    for (const auto &ce : corpus) corpus_bytes += ce.data.size();
    std::fprintf(stderr, "#%zu\tINITED cov: %zu ft: %zu corp: %zu/%zub rss: %zuMb\n",
                 corpus.size(), total_edges, total_features, corpus.size(),
                 corpus_bytes, current_rss_mb());

    if (max_runs == 0) {
        if (print_final_stats) {
            std::fprintf(stderr, "stat::number_of_executed_units: %zu\n"
                                 "stat::final_cov: %zu\nstat::final_ft: %zu\n",
                         corpus.size(), total_edges, total_features);
        }
        return 0;
    }

    const std::string out_dir = corpus_dirs.empty() ? std::string{} : corpus_dirs[0];
    Rng rng(seed);
    const double t_start = now_sec();
    double last_pulse = t_start;
    uint64_t execs = 0u;
    uint64_t new_units = 0u;
    std::vector<uint8_t> work;
    work.reserve(max_len);

    while (true) {
        if (max_runs > 0 && static_cast<int64_t>(execs) >= max_runs) break;
        if (max_total_time > 0.0 && (execs & 255u) == 0u) {
            if (now_sec() - t_start >= max_total_time) break;
        }

        // Bias selection slightly toward newer/richer corpus entries (last 25% half the time).
        size_t pick = rng.uniform(corpus.size());
        if (corpus.size() > 8u && rng.one_in(2u)) {
            const size_t tail = std::max<size_t>(1u, corpus.size() / 4u);
            pick = corpus.size() - tail + rng.uniform(tail);
        }
        work = corpus[pick].data;
        corpus[pick].exec_hits++;

        const size_t num_muts = 1u + rng.uniform(rng.one_in(4u) ? 8u : 4u);
        for (size_t m = 0; m < num_muts; ++m) {
            mutate_once(work, max_len, corpus, dict, rng);
        }

        ++execs;
        g_cur_iter = execs;
        run_one_input(work.data(), work.size(), timeout_sec);
        const CovStats st = harvest_coverage(global_ft, total_edges, total_features);

        if (st.new_features > 0u) {
            const uint64_t h = fnv1a64(work.data(), work.size());
            if (seen_hashes.insert(h).second) {
                ++new_units;
                corpus_bytes += work.size();
                if (save_corpus && !out_dir.empty()) {
                    char hbuf[20];
                    fmt_u64_hex(hbuf, h);
                    const std::string p = out_dir + "/cov-" + hbuf + ".seed";
                    (void)write_file(p, work.data(), work.size());
                }
                CorpusEntry ce;
                ce.data = work;
                ce.hash = h;
                ce.new_features = static_cast<uint32_t>(st.new_features);
                corpus.push_back(std::move(ce));

                const double elapsed = std::max(1e-6, now_sec() - t_start);
                if (new_units <= 20u || (new_units & 31u) == 0u || (now_sec() - last_pulse) >= 2.0) {
                    last_pulse = now_sec();
                    std::fprintf(stderr,
                                 "#%llu\tNEW    cov: %zu ft: %zu corp: %zu/%zub lim: %zu exec/s: %llu rss: %zuMb\n",
                                 static_cast<unsigned long long>(execs),
                                 total_edges, total_features, corpus.size(), corpus_bytes, max_len,
                                 static_cast<unsigned long long>(static_cast<double>(execs) / elapsed),
                                 current_rss_mb());
                }
            }
        } else if ((execs & 4095u) == 0u) {
            const double now = now_sec();
            if (now - last_pulse >= 5.0) {
                last_pulse = now;
                const double elapsed = std::max(1e-6, now - t_start);
                std::fprintf(stderr,
                             "#%llu\tpulse  cov: %zu ft: %zu corp: %zu/%zub lim: %zu exec/s: %llu rss: %zuMb\n",
                             static_cast<unsigned long long>(execs),
                             total_edges, total_features, corpus.size(), corpus_bytes, max_len,
                             static_cast<unsigned long long>(static_cast<double>(execs) / elapsed),
                             current_rss_mb());
            }
        }
    }

    const double elapsed = std::max(1e-6, now_sec() - t_start);
    std::fprintf(stderr,
                 "Done %llu runs in %.2f second(s) (cov: %zu ft: %zu corp: %zu/%zub exec/s: %llu rss: %zuMb)\n",
                 static_cast<unsigned long long>(execs), elapsed,
                 total_edges, total_features, corpus.size(), corpus_bytes,
                 static_cast<unsigned long long>(static_cast<double>(execs) / elapsed),
                 current_rss_mb());
    if (print_final_stats) {
        std::fprintf(stderr,
                     "stat::number_of_executed_units: %llu\n"
                     "stat::average_exec_per_sec: %llu\n"
                     "stat::new_units_added: %llu\n"
                     "stat::final_cov: %zu\n"
                     "stat::final_ft: %zu\n"
                     "stat::peak_rss_mb: %zu\n",
                     static_cast<unsigned long long>(execs),
                     static_cast<unsigned long long>(static_cast<double>(execs) / elapsed),
                     static_cast<unsigned long long>(new_units),
                     total_edges, total_features, current_rss_mb());
    }
    return 0;
}
