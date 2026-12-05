// wrapper_routing_test.cpp - Call-site routing through malloc wrappers.
//
// Redis/Valkey (MALLOC=libc), glib, CPython and many C/C++ code bases call
// malloc only from a handful of wrapper functions (zmalloc, g_malloc, PyMem_*,
// xmalloc, ...). The return address alloc8 captures then always names the
// wrapper, so every call site of the program would share one arena per size
// class. Smash peels recognised wrappers (src/core/wrapper_routing.h) and
// routes on the wrapper's caller.
//
// This program has 32 call sites of a one-level wrapper (`zmalloc`), 32 of a
// two-level one (`zstrdup` -> `zmalloc`), 32 of a calloc wrapper (`zcalloc`),
// 32 large (>16 KiB) allocations through `zmalloc`, and 32 sites of a
// wrapper whose name is NOT in the built-in list (`app_alloc`, enabled only
// via SMASH_WRAPPER_SYMS). It is built WITHOUT frame pointers: peeling must
// not depend on them.
//
//   argv[1] = "on"   expect each group spread over >= 2 arenas (app_alloc too:
//                    the ctest sets SMASH_WRAPPER_SYMS=app_alloc)
//   argv[1] = "off"  SMASH_WRAPPER_ROUTING=0: expect each group in exactly
//                    ONE arena -- proves the "on" result comes from peeling,
//                    not from something else varying between sites
//   argv[1] = "default" SMASH_WRAPPER_ROUTING unset: peeling is opt-in, so
//                    every group collapses to one arena
//   argv[1] = "list" no SMASH_WRAPPER_SYMS: built-in groups spread, app_alloc
//                    collapses to one arena (the name list is what decides)
//
// Arena routing is a pure function of (site, size class, depth) here: the
// ctest pins SMASH_CPU_ARENA=0 and thread hashing is off by default.

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>

using arena_fn = int (*)(const void*);

static volatile uintptr_t g_sink;
static volatile size_t g_used;

// The wrappers: real calls (noinline), not tail calls (work after malloc),
// exported so dladdr (macOS) / .symtab (Linux) can name them.
extern "C" __attribute__((noinline, visibility("default"))) void* zmalloc(size_t n) {
    void* p = malloc(n);
    if (!p) abort();
    g_used = g_used + n;
    return p;
}
extern "C" __attribute__((noinline, visibility("default"))) void* zcalloc(size_t n) {
    void* p = calloc(1, n);
    if (!p) abort();
    g_used = g_used + n;
    return p;
}
extern "C" __attribute__((noinline, visibility("default"))) char* zstrdup(const char* s) {
    size_t l = strlen(s) + 1;
    char* p = static_cast<char*>(zmalloc(l));
    memcpy(p, s, l);
    g_sink = reinterpret_cast<uintptr_t>(p);
    return p;
}
extern "C" __attribute__((noinline, visibility("default"))) void* app_alloc(size_t n) {
    void* p = malloc(n);
    if (!p) abort();
    g_used = g_used + n * 3;
    return p;
}

static const char kStr[] =
    "a string long enough to land in a 256-byte class...................."
    "......................................................................"
    "..............................................................";

#define SITES(X) \
    X(0) X(1) X(2) X(3) X(4) X(5) X(6) X(7) X(8) X(9) X(10) X(11) X(12) X(13) X(14) X(15) \
    X(16) X(17) X(18) X(19) X(20) X(21) X(22) X(23) X(24) X(25) X(26) X(27) X(28) X(29) X(30) X(31)

#define DEF(n) \
    __attribute__((noinline)) static void* zm_##n() { void* p = zmalloc(256); g_sink = reinterpret_cast<uintptr_t>(p) + (n); return p; } \
    __attribute__((noinline)) static void* zs_##n() { void* p = zstrdup(kStr); g_sink = reinterpret_cast<uintptr_t>(p) + (n); return p; } \
    __attribute__((noinline)) static void* zc_##n() { void* p = zcalloc(512); g_sink = reinterpret_cast<uintptr_t>(p) + (n); return p; } \
    __attribute__((noinline)) static void* zl_##n() { void* p = zmalloc(64 * 1024); g_sink = reinterpret_cast<uintptr_t>(p) + (n); return p; } \
    __attribute__((noinline)) static void* aa_##n() { void* p = app_alloc(256); g_sink = reinterpret_cast<uintptr_t>(p) + (n); return p; }
SITES(DEF)

using site_fn = void* (*)();
#define REF_ZM(n) zm_##n,
#define REF_ZS(n) zs_##n,
#define REF_ZC(n) zc_##n,
#define REF_ZL(n) zl_##n,
#define REF_AA(n) aa_##n,
static site_fn kZm[] = {SITES(REF_ZM)};
static site_fn kZs[] = {SITES(REF_ZS)};
static site_fn kZc[] = {SITES(REF_ZC)};
static site_fn kZl[] = {SITES(REF_ZL)};
static site_fn kAa[] = {SITES(REF_AA)};
static constexpr int kN = 32;

struct Result { int owned, distinct, max_share; };

static Result run(arena_fn arena_for, site_fn* sites) {
    // Several rounds: the first allocation from a site may take a learning
    // path; later ones exercise the memoized fast path. Use the last round.
    void* ptrs[kN];
    for (int round = 0; round < 4; ++round)
        for (int i = 0; i < kN; ++i) ptrs[i] = sites[i]();
    int hist[256] = {};
    Result r{0, 0, 0};
    for (int i = 0; i < kN; ++i) {
        int a = arena_for(ptrs[i]);
        if (a < 0 || a >= 256) continue;
        ++r.owned;
        if (hist[a]++ == 0) ++r.distinct;
    }
    for (int a = 0; a < 256; ++a) if (hist[a] > r.max_share) r.max_share = hist[a];
    return r;
}

int main(int argc, char** argv) {
    const char* mode = argc > 1 ? argv[1] : "on";
    auto arena_for = reinterpret_cast<arena_fn>(dlsym(RTLD_DEFAULT, "smash_arena_for"));
    if (!arena_for) {
        printf("SKIP: smash_arena_for not found (not running under libsmash)\n");
        return 0;
    }
    const char* lo = getenv("SMASH_LARGE_ONLY");
    const bool large_only = lo && lo[0] == '1';

    struct Group { const char* name; site_fn* sites; bool small; bool builtin; };
    const Group groups[] = {
        {"zmalloc(256)", kZm, true, true},
        {"zstrdup->zmalloc", kZs, true, true},
        {"zcalloc(512)", kZc, true, true},
        {"zmalloc(64K) large", kZl, false, true},
        {"app_alloc(256)", kAa, true, false},
    };
    int failures = 0;
    for (const Group& g : groups) {
        if (large_only && g.small) continue;   // passthrough: not smash-owned
        Result r = run(arena_for, g.sites);
        printf("%-22s owned=%d distinct_arenas=%d max_in_one=%d\n", g.name, r.owned,
               r.distinct, r.max_share);
        if (r.owned < kN * 3 / 4) {
            fprintf(stderr, "FAIL: %s: only %d/%d smash-owned\n", g.name, r.owned, kN);
            ++failures;
            continue;
        }
        bool expect_spread;
        if (strcmp(mode, "off") == 0 || strcmp(mode, "default") == 0) expect_spread = false;
        else if (strcmp(mode, "list") == 0) expect_spread = g.builtin;
        else expect_spread = true;
        if (expect_spread && r.distinct < 2) {
            fprintf(stderr, "FAIL: %s: %d call sites behind the wrapper collapsed into ONE "
                    "arena -- wrapper peeling is not working\n", g.name, kN);
            ++failures;
        } else if (!expect_spread && r.distinct != 1) {
            fprintf(stderr, "FAIL: %s: expected one arena (routing on the wrapper RA), got %d\n",
                    g.name, r.distinct);
            ++failures;
        }
    }
    if (failures) return 1;
    printf("PASS (%s)\n", mode);
    return 0;
}
