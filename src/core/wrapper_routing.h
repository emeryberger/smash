#pragma once
// wrapper_routing.h - Recover the real allocation call site behind malloc
// wrappers (zmalloc, g_malloc, PyMem_*, xmalloc, strdup, ...).
//
// Problem. Arena routing hashes the return address the alloc8 wrapper entry
// captured (alloc8_caller_ra). In a program that funnels every allocation
// through a wrapper -- Redis/Valkey built with MALLOC=libc call malloc only
// from the ~12 zmalloc-family functions -- that RA always names the wrapper,
// so every call site of the program shares one arena per size class and
// call-site routing does nothing.
//
// Mechanism. An RA is a WRAPPER RA when it lies in a function whose name
// matches a wrapper pattern (built-in list + SMASH_WRAPPER_SYMS). The symbol
// test runs once per distinct RA (memo miss), never on the fast path. For a
// wrapper RA we want the return address one frame up -- without frame
// pointers (Redis 8 / Valkey 9 build with -fno-omit-frame-pointer, but many
// programs do not) and without unwinding on every malloc. Two facts make that
// O(1):
//   1. The stack slot holding the wrapper RA sits at a fixed offset (d_slot)
//      above the stack pointer smash measures in a given entry path, because
//      the frames between alloc8's entry and that point are smash's own.
//   2. The slot holding the wrapper's own return address sits at a fixed
//      offset (delta) above that slot: the wrapper's frame size at that call
//      instruction, a property of the wrapper's code.
// Both are LEARNED once with the platform unwinder (_Unwind_Backtrace, which
// reads .eh_frame / compact unwind, so frame pointers are not needed) and
// then applied with two loads per level. The fast path verifies the first
// load (the word at sp + d_slot must equal the wrapper RA exactly) and keeps
// every read inside the current thread's stack; it only accepts a recovered
// RA that the slow path already validated (lies in mapped code) and
// memoized. Any failure falls back to routing on the wrapper RA, which is
// the old behaviour. Up to kMaxLevels nested wrappers are
// peeled (zstrdup -> zmalloc -> malloc).
//
// No malloc: tables come from BootstrapAlloc, symbol tables are read with
// open/mmap. Reentrancy: learning is guarded per thread; a malloc reached
// from inside the unwinder or the symbol scan routes on the plain RA. Signal
// handlers / alternate stacks / coroutine stacks: the stack-bounds check
// fails, so the plain RA is used.
//
// Env:
//   SMASH_WRAPPER_ROUTING=1   enable (default OFF). Measured on the Mesh-paper
//                             Redis 8.0.2 / Valkey 9.1.0 MALLOC=libc
//                             fragmentation workload: routing purity rises
//                             (call sites per slab 9.3 -> 1.2) but final
//                             cgroup memory is ~2% HIGHER (+0.8 / +1.0 MiB,
//                             p < 0.001, 25 trials each), so it stays opt-in.
//                             0 = off.
//   SMASH_WRAPPER_SYMS=a,b*   extra wrapper names (trailing * = prefix);
//                             a leading '=' replaces the built-in list

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include <unwind.h>
#if defined(__linux__)
#include <elf.h>
#include <link.h>
#elif defined(__APPLE__)
#include <mach-o/dyld.h>
#include <mach-o/getsect.h>
#endif
#if defined(__has_feature)
#if __has_feature(ptrauth_calls)
#include <ptrauth.h>
#define SMASH_WRAP_PTRAUTH 1
#endif
#endif

#include "core/bootstrap_alloc.h"
#include "util/spinlock.h"
#include "util/safe_printf.h"

namespace smash::wraproute {

inline constexpr int kMaxLevels = 3;          // nested wrappers peeled
inline constexpr uintptr_t kMaxFrameSpan = 1u << 16;  // d_slot / delta bound
inline constexpr int kUnwindFrames = 64;
inline constexpr uint32_t kMaxLearnAttempts = 4096;   // global unwind budget

[[gnu::always_inline]] inline uintptr_t stripRA(uintptr_t v) {
#if defined(SMASH_WRAP_PTRAUTH)
    return reinterpret_cast<uintptr_t>(
        ptrauth_strip(reinterpret_cast<void*>(v), ptrauth_key_return_address));
#else
    return v;
#endif
}

[[gnu::always_inline]] inline uintptr_t loadWord(uintptr_t addr) {
    return *reinterpret_cast<const volatile uintptr_t*>(addr);
}

// ── Configuration ───────────────────────────────────────────────────────────
inline constexpr const char* kDefaultPatterns[] = {
    // Redis / Valkey zmalloc family (MALLOC=libc builds)
    "zmalloc*", "ztry*", "zcalloc*", "zrealloc*", "zstrdup", "zstrndup",
    "valkey_malloc*", "valkey_calloc*", "valkey_realloc*", "valkey_strdup",
    // glib
    "g_malloc*", "g_try_malloc*", "g_realloc*", "g_try_realloc*",
    "g_strdup*", "g_strndup", "g_memdup*",
    // CPython (PYTHONMALLOC=malloc routes PyMem/PyObject through malloc)
    "PyMem_*", "_PyMem_*", "PyObject_Malloc", "PyObject_Calloc",
    "PyObject_Realloc", "_PyObject_Malloc", "_PyObject_Calloc",
    "_PyObject_Realloc",
    // the GNU / BSD xmalloc idiom
    "xmalloc", "xcalloc", "xrealloc", "xzalloc", "xstrdup", "xstrndup",
    "xmemdup",
    // libc duplication helpers
    "strdup", "__strdup", "strndup", "__strndup",
};

struct Config {
    static constexpr int kMaxPatterns = 96;
    const char* pat[kMaxPatterns];
    uint16_t len[kMaxPatterns];     // length without a trailing '*'
    bool prefix[kMaxPatterns];
    int n;
    bool enabled;
    char buf[1024];
    // No default member initializers: g_config must be zero-initialized
    // statically, never by a dynamic initializer -- malloc (and so
    // configSlow()) runs before libsmash's static constructors, which would
    // otherwise wipe the parsed configuration.

    void add(const char* p, size_t l) {
        if (l == 0 || n >= kMaxPatterns) return;
        bool pre = p[l - 1] == '*';
        if (pre) --l;
        if (l == 0) return;
        pat[n] = p; len[n] = static_cast<uint16_t>(l); prefix[n] = pre; ++n;
    }
    bool matches(const char* name) const {
        if (!name || !*name) return false;
        // Compiler clones keep the source name before a '.': GCC/LTO emit
        // zstrdup.constprop.0, foo.isra.0, foo.part.0, foo.lto_priv.0,
        // foo.cold. Match exact patterns against that base name.
        size_t nl = 0;
        while (name[nl] && name[nl] != '.') ++nl;
        for (int i = 0; i < n; ++i) {
            if (pat[i][0] != name[0]) continue;
            if (prefix[i] ? (nl >= len[i] && std::memcmp(name, pat[i], len[i]) == 0)
                          : (nl == len[i] && std::memcmp(name, pat[i], len[i]) == 0))
                return true;
        }
        return false;
    }
};

constinit inline Config g_config{};
constinit inline std::atomic<int> g_config_state{0};   // 0 = unread, 1 = reading, 2 = ready

[[gnu::cold, gnu::noinline]] inline const Config& configSlow() {
    int s = 0;
    if (g_config_state.compare_exchange_strong(s, 1, std::memory_order_acq_rel)) {
        Config& c = g_config;
        const char* k = std::getenv("SMASH_WRAPPER_ROUTING");
        c.enabled = k && k[0] == '1';   // opt-in: see the Env note above
        const char* extra = std::getenv("SMASH_WRAPPER_SYMS");
        bool replace = extra && extra[0] == '=';
        if (!replace)
            for (const char* p : kDefaultPatterns) c.add(p, std::strlen(p));
        if (extra) {
            if (replace) ++extra;
            size_t l = std::strlen(extra);
            if (l >= sizeof(c.buf)) l = sizeof(c.buf) - 1;
            std::memcpy(c.buf, extra, l);
            c.buf[l] = 0;
            char* p = c.buf;
            while (*p) {
                char* e = p;
                while (*e && *e != ',') ++e;
                const bool last = (*e == 0);
                *e = 0;
                c.add(p, static_cast<size_t>(e - p));
                if (last) break;
                p = e + 1;
            }
        }
        g_config_state.store(2, std::memory_order_release);
    } else {
        while (g_config_state.load(std::memory_order_acquire) != 2) {}
    }
    return g_config;
}

[[gnu::always_inline]] inline const Config& config() {
    if (g_config_state.load(std::memory_order_acquire) == 2) [[likely]] return g_config;
    return configSlow();
}

// Reentrancy guard for learning / symbol scanning (both may allocate in libc
// or the unwinder on some platforms).
constinit inline thread_local bool t_busy = false;
struct BusyGuard {
    bool ok;
    BusyGuard() : ok(!t_busy) { if (ok) t_busy = true; }
    ~BusyGuard() { if (ok) t_busy = false; }
};

// ── Code ranges (for validating recovered return addresses) ─────────────────
struct CodeRange { uintptr_t lo, hi, bias; const char* name; };
struct CodeSnapshot { size_t n; uint64_t gen; CodeRange r[1]; };

constinit inline std::atomic<CodeSnapshot*> g_code{nullptr};
constinit inline Spinlock g_code_lock;

#if defined(__linux__)
inline uint64_t loaderGeneration() {
    uint64_t gen = 0;
    dl_iterate_phdr([](struct dl_phdr_info* info, size_t sz, void* arg) {
        if (sz >= offsetof(struct dl_phdr_info, dlpi_subs) + sizeof(info->dlpi_subs))
            *static_cast<uint64_t*>(arg) = info->dlpi_adds * 1000003ull + info->dlpi_subs;
        return 1;   // the counters are global; one callback suffices
    }, &gen);
    return gen;
}
#else
inline uint64_t loaderGeneration() { return _dyld_image_count(); }
#endif

inline void sortRanges(CodeRange* r, size_t n) {
    for (size_t i = 1; i < n; ++i) {
        CodeRange v = r[i];
        size_t j = i;
        while (j > 0 && r[j - 1].lo > v.lo) { r[j] = r[j - 1]; --j; }
        r[j] = v;
    }
}

[[gnu::noinline]] inline CodeSnapshot* rebuildCode() {
    uint64_t gen = loaderGeneration();
    CodeSnapshot* cur = g_code.load(std::memory_order_acquire);
    if (cur && cur->gen == gen) return cur;   // nothing (un)loaded: no rebuild
    LockGuard g(g_code_lock);
    gen = loaderGeneration();
    cur = g_code.load(std::memory_order_acquire);
    if (cur && cur->gen == gen) return cur;
#if defined(__linux__)
    size_t cap = 0;
    dl_iterate_phdr([](struct dl_phdr_info* info, size_t, void* arg) {
        for (int i = 0; i < info->dlpi_phnum; ++i)
            if (info->dlpi_phdr[i].p_type == PT_LOAD) ++*static_cast<size_t*>(arg);
        return 0;
    }, &cap);
#else
    size_t cap = _dyld_image_count();
#endif
    cap += 16;
    auto* s = static_cast<CodeSnapshot*>(BootstrapAlloc::instance().allocate(
        sizeof(CodeSnapshot) + cap * sizeof(CodeRange), alignof(CodeSnapshot)));
    if (!s) return cur;
    s->n = 0;
    s->gen = gen;
#if defined(__linux__)
    struct Ctx { CodeSnapshot* s; size_t cap; } ctx{s, cap};
    dl_iterate_phdr([](struct dl_phdr_info* info, size_t, void* arg) {
        auto* c = static_cast<Ctx*>(arg);
        for (int i = 0; i < info->dlpi_phnum; ++i) {
            const auto& ph = info->dlpi_phdr[i];
            if (ph.p_type != PT_LOAD || !(ph.p_flags & PF_X)) continue;
            if (c->s->n >= c->cap) break;
            c->s->r[c->s->n++] = {info->dlpi_addr + ph.p_vaddr,
                                  info->dlpi_addr + ph.p_vaddr + ph.p_memsz,
                                  info->dlpi_addr, info->dlpi_name};
        }
        return 0;
    }, &ctx);
#else
    const uint32_t count = _dyld_image_count();
    for (uint32_t i = 0; i < count && s->n < cap; ++i) {
        auto* hdr = reinterpret_cast<const struct mach_header_64*>(_dyld_get_image_header(i));
        if (!hdr) continue;
        unsigned long size = 0;
        uint8_t* text = getsegmentdata(hdr, "__TEXT", &size);
        if (!text || !size) continue;
        uintptr_t lo = reinterpret_cast<uintptr_t>(text);
        s->r[s->n++] = {lo, lo + size, static_cast<uintptr_t>(_dyld_get_image_vmaddr_slide(i)),
                        _dyld_get_image_name(i)};
    }
#endif
    sortRanges(s->r, s->n);
    g_code.store(s, std::memory_order_release);
    return s;
}

[[gnu::always_inline]] inline const CodeRange* findCode(const CodeSnapshot* s, uintptr_t a) {
    if (!s) return nullptr;
    size_t lo = 0, hi = s->n;
    while (lo < hi) {
        size_t mid = (lo + hi) >> 1;
        if (s->r[mid].lo <= a) lo = mid + 1; else hi = mid;
    }
    if (lo == 0) return nullptr;
    const CodeRange& r = s->r[lo - 1];
    return a < r.hi ? &r : nullptr;
}

// Slow-path variant that refreshes the snapshot after dlopen. Never
// re-entered on one thread (a malloc from a signal handler that interrupted
// the rebuild must not take g_code_lock again).
inline const CodeRange* findCodeSlow(uintptr_t a) {
    CodeSnapshot* s = g_code.load(std::memory_order_acquire);
    if (const CodeRange* r = findCode(s, a)) return r;
    static constinit thread_local bool t_rebuilding = false;
    if (t_rebuilding) return nullptr;
    t_rebuilding = true;
    const CodeRange* r = findCode(rebuildCode(), a);
    t_rebuilding = false;
    return r;
}

// ── Wrapper-function ranges per image (Linux: ELF .symtab / .dynsym) ────────
struct FnRange { uintptr_t lo, hi; };
struct ImageSyms {
    uintptr_t key;            // image code range lo (identifies the image)
    std::atomic<int> state;   // 0 = unscanned, 1 = scanning, 2 = done
    FnRange* r;
    size_t n;
};
inline constexpr size_t kMaxImages = 512;
constinit inline ImageSyms g_images[kMaxImages]{};
constinit inline std::atomic<size_t> g_num_images{0};
constinit inline Spinlock g_images_lock;

#if defined(__linux__)
// Collect STT_FUNC symbols whose names match the wrapper patterns. Reads the
// file with mmap (no malloc). Prefers .symtab (has static functions); falls
// back to .dynsym for stripped objects.
inline void scanElf(const char* path, uintptr_t bias, ImageSyms& img) {
    img.r = nullptr; img.n = 0;
    int fd = ::open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return;
    struct stat st;
    if (fstat(fd, &st) != 0 || st.st_size < static_cast<off_t>(sizeof(Elf64_Ehdr))) { ::close(fd); return; }
    const size_t fsz = static_cast<size_t>(st.st_size);
    void* map = mmap(nullptr, fsz, PROT_READ, MAP_PRIVATE, fd, 0);
    ::close(fd);
    if (map == MAP_FAILED) return;
    const auto* base = static_cast<const uint8_t*>(map);
    const auto* eh = reinterpret_cast<const Elf64_Ehdr*>(base);
    auto inFile = [&](uint64_t off, uint64_t len) { return off <= fsz && len <= fsz - off; };
    if (std::memcmp(eh->e_ident, ELFMAG, SELFMAG) != 0 || eh->e_ident[EI_CLASS] != ELFCLASS64 ||
        eh->e_shentsize != sizeof(Elf64_Shdr) ||
        !inFile(eh->e_shoff, static_cast<uint64_t>(eh->e_shnum) * sizeof(Elf64_Shdr))) {
        munmap(map, fsz);
        return;
    }
    const auto* sh = reinterpret_cast<const Elf64_Shdr*>(base + eh->e_shoff);
    const Elf64_Shdr* symsec = nullptr;
    for (int want : {SHT_SYMTAB, SHT_DYNSYM}) {
        for (unsigned i = 0; i < eh->e_shnum && !symsec; ++i)
            if (sh[i].sh_type == static_cast<Elf64_Word>(want)) symsec = &sh[i];
        if (symsec) break;
    }
    const Config& cfg = config();
    if (symsec && symsec->sh_link < eh->e_shnum && symsec->sh_entsize == sizeof(Elf64_Sym) &&
        inFile(symsec->sh_offset, symsec->sh_size)) {
        const Elf64_Shdr& strsec = sh[symsec->sh_link];
        if (inFile(strsec.sh_offset, strsec.sh_size)) {
            const auto* syms = reinterpret_cast<const Elf64_Sym*>(base + symsec->sh_offset);
            const size_t nsyms = symsec->sh_size / sizeof(Elf64_Sym);
            const char* strs = reinterpret_cast<const char*>(base + strsec.sh_offset);
            const size_t strsz = strsec.sh_size;
            auto match = [&](const Elf64_Sym& s) {
                if (ELF64_ST_TYPE(s.st_info) != STT_FUNC || s.st_size == 0 ||
                    s.st_shndx == SHN_UNDEF || s.st_name >= strsz)
                    return false;
                const char* nm = strs + s.st_name;
                if (!memchr(nm, 0, strsz - s.st_name)) return false;
                return cfg.matches(nm);
            };
            size_t cnt = 0;
            for (size_t i = 0; i < nsyms; ++i) if (match(syms[i])) ++cnt;
            if (cnt) {
                auto* r = static_cast<FnRange*>(BootstrapAlloc::instance().allocate(
                    cnt * sizeof(FnRange), alignof(FnRange)));
                if (r) {
                    size_t k = 0;
                    for (size_t i = 0; i < nsyms && k < cnt; ++i)
                        if (match(syms[i]))
                            r[k++] = {bias + syms[i].st_value, bias + syms[i].st_value + syms[i].st_size};
                    for (size_t i = 1; i < k; ++i) {           // sort by lo
                        FnRange v = r[i]; size_t j = i;
                        while (j > 0 && r[j - 1].lo > v.lo) { r[j] = r[j - 1]; --j; }
                        r[j] = v;
                    }
                    img.r = r; img.n = k;
                }
            }
        }
    }
    munmap(map, fsz);
}
#endif

inline bool inFnRanges(const ImageSyms& img, uintptr_t a) {
    size_t lo = 0, hi = img.n;
    while (lo < hi) {
        size_t mid = (lo + hi) >> 1;
        if (img.r[mid].lo <= a) lo = mid + 1; else hi = mid;
    }
    // Ranges may nest (aliases); check the few candidates at or below a.
    for (size_t i = lo; i > 0 && lo - i < 4; --i)
        if (a >= img.r[i - 1].lo && a < img.r[i - 1].hi) return true;
    return false;
}

// Is `ra` inside a wrapper function? Slow path (once per distinct RA).
// 1 = yes, 0 = no, -1 = cannot tell right now (do not cache).
inline int symbolIsWrapper(uintptr_t ra) {
    const Config& cfg = config();
    if (cfg.n == 0) return 0;
#if defined(__linux__)
    const CodeRange* cr = findCodeSlow(ra);
    if (!cr) return 0;
    ImageSyms* img = nullptr;
    size_t n = g_num_images.load(std::memory_order_acquire);
    for (size_t i = 0; i < n; ++i)
        if (g_images[i].key == cr->lo) { img = &g_images[i]; break; }
    if (!img) {
        LockGuard g(g_images_lock);
        n = g_num_images.load(std::memory_order_relaxed);
        for (size_t i = 0; i < n; ++i)
            if (g_images[i].key == cr->lo) { img = &g_images[i]; break; }
        if (!img) {
            if (n >= kMaxImages) return 0;
            img = &g_images[n];
            img->key = cr->lo;
            img->state.store(0, std::memory_order_relaxed);
            g_num_images.store(n + 1, std::memory_order_release);
        }
    }
    int s = img->state.load(std::memory_order_acquire);
    if (s != 2) {
        int z = 0;
        if (img->state.compare_exchange_strong(z, 1, std::memory_order_acq_rel)) {
            const char* path = (cr->name && cr->name[0]) ? cr->name : "/proc/self/exe";
            scanElf(path, cr->bias, *img);
            img->state.store(2, std::memory_order_release);
        } else {
            return -1;   // another thread is scanning this image
        }
    }
    return (img->n && inFnRanges(*img, ra)) ? 1 : 0;
#else
    Dl_info info{};
    if (!dladdr(reinterpret_cast<void*>(ra), &info) || !info.dli_sname) return 0;
    return cfg.matches(info.dli_sname) ? 1 : 0;
#endif
}

// ── Per-RA classification table ─────────────────────────────────────────────
enum : uint8_t { kUnknown = 0, kPlain = 1, kWrapper = 2, kWrapperDelta = 3, kWrapperFail = 4 };
struct RAEntry {          // 16 bytes
    std::atomic<uintptr_t> ra;
    std::atomic<int32_t> delta;
    std::atomic<uint8_t> state;
};
static_assert(sizeof(RAEntry) == 16, "RAEntry should pack into 16 bytes");
// 64 KiB, touched only where entries land. A full table only costs a symbol
// lookup per memo miss for the overflowing RAs (see classify()).
inline constexpr size_t kRATableSize = 4096;   // power of 2
constinit inline RAEntry* g_ra_table = nullptr;
constinit inline std::atomic<int> g_ra_table_state{0};

inline RAEntry* raTable() {
    int s = g_ra_table_state.load(std::memory_order_acquire);
    if (s == 2) [[likely]] return g_ra_table;
    if (s == 0 && g_ra_table_state.compare_exchange_strong(s, 1, std::memory_order_acq_rel)) {
        g_ra_table = static_cast<RAEntry*>(BootstrapAlloc::instance().allocateZeroed(
            kRATableSize * sizeof(RAEntry), alignof(RAEntry)));
        g_ra_table_state.store(2, std::memory_order_release);
        return g_ra_table;
    }
    while (g_ra_table_state.load(std::memory_order_acquire) != 2) {}
    return g_ra_table;
}

// Find or insert the entry for `ra` (nullptr if the table is full).
inline RAEntry* raEntry(uintptr_t ra) {
    RAEntry* t = raTable();
    if (!t || ra == 0) return nullptr;
    size_t i = (ra * 0x9E3779B97F4A7C15ULL) >> 52;   // 12 bits
    for (int probe = 0; probe < 32; ++probe, i = (i + 1) & (kRATableSize - 1)) {
        uintptr_t k = t[i].ra.load(std::memory_order_acquire);
        if (k == ra) return &t[i];
        if (k == 0) {
            uintptr_t z = 0;
            if (t[i].ra.compare_exchange_strong(z, ra, std::memory_order_acq_rel)) return &t[i];
            if (z == ra) return &t[i];
        }
    }
    return nullptr;
}

// Classify (cached). Returns kPlain / kWrapper / kWrapperDelta / kWrapperFail,
// or kUnknown when it cannot tell right now (reentrant call, image being
// scanned by another thread): treat as plain, but do not memoize.
inline uint8_t classify(uintptr_t ra, RAEntry** out = nullptr) {
    RAEntry* e = raEntry(ra);
    if (out) *out = e;
    if (e) {
        uint8_t s = e->state.load(std::memory_order_acquire);
        if (s != kUnknown) return s;
    }
    BusyGuard busy;
    if (!busy.ok) return kUnknown;
    const int w = symbolIsWrapper(ra);
    if (w < 0) return kUnknown;
    uint8_t s = w ? kWrapper : kPlain;
    if (e) {
        uint8_t z = kUnknown;
        if (!e->state.compare_exchange_strong(z, s, std::memory_order_acq_rel)) s = z;
    }
    return s;
}

// ── Learning (unwinder) ─────────────────────────────────────────────────────
struct UFrame { uintptr_t ip, cfa; };
struct UCollect { UFrame* f; int n; int cap; };

inline _Unwind_Reason_Code collectFrame(struct _Unwind_Context* ctx, void* arg) {
    auto* c = static_cast<UCollect*>(arg);
    if (c->n >= c->cap) return _URC_END_OF_STACK;
    c->f[c->n].ip = stripRA(static_cast<uintptr_t>(_Unwind_GetIP(ctx)));
    c->f[c->n].cfa = static_cast<uintptr_t>(_Unwind_GetCFA(ctx));
    ++c->n;
    return _URC_NO_REASON;
}

constinit inline std::atomic<uint32_t> g_learn_attempts{0};
constinit inline std::atomic<uint32_t> g_learn_ok{0};

// SMASH_ARENA_TRACE=1 also logs every learning attempt ([wrap-learn]).
inline bool learnTrace() {
    static const bool v = [] {
        const char* e = std::getenv("SMASH_ARENA_TRACE");
        return e && e[0] == '1';
    }();
    return v;
}

inline void logLearn(const char* what, uintptr_t ra, uintptr_t sp, int32_t result,
                     const UFrame* f, int n) {
    if (!learnTrace()) return;
    char buf[256];
    int len = smash::safe_snprintf(buf, sizeof(buf),
        "[wrap-learn] %s ra=%p sp=%p result=%d frames=%d\n", what, (void*)ra, (void*)sp,
        (int)result, n);
    if (len > 0) (void)!::write(2, buf, (size_t)len);
    if (result >= 0) return;
    for (int i = 0; i < n && i < 16; ++i) {
        len = smash::safe_snprintf(buf, sizeof(buf), "[wrap-learn]   #%d ip=%p cfa=%p\n", i,
                                   (void*)f[i].ip, (void*)f[i].cfa);
        if (len > 0) (void)!::write(2, buf, (size_t)len);
    }
}

// Collect (ip, top) for up to `cap` frames, where top is the UPPER bound of
// the frame's stack region: frame j occupies [top_{j-1}, top_j), and the slot
// holding its return address (ip_{j+1}) lies inside that region. Unwinders
// disagree on _Unwind_GetCFA: libgcc returns the true CFA (= top), LLVM
// libunwind (macOS) returns the frame's SP (= bottom, i.e. top of the
// callee). Detect which from frame 0 -- this function -- whose region must
// contain the local `c`, and shift bottoms to tops.
[[gnu::noinline]] inline int collectFrames(UFrame* f, int cap) {
    if (g_learn_attempts.fetch_add(1, std::memory_order_relaxed) >= kMaxLearnAttempts) return 0;
    UCollect c{f, 0, cap};
    _Unwind_Backtrace(collectFrame, &c);
    int n = c.n;
    if (n > 0 && f[0].cfa <= reinterpret_cast<uintptr_t>(&c)) {
        for (int i = 0; i + 1 < n; ++i) f[i].cfa = f[i + 1].cfa;
        --n;   // the outermost frame's top is unknown
    }
    return n;
}

// d_slot candidates: offsets from the measured stack pointer to the slot
// holding the wrapper RA, one per smash entry path (malloc, calloc, realloc,
// large path, ...). Path-specific but RA-independent.
inline constexpr int kMaxSlotCands = 16;
constinit inline std::atomic<int32_t> g_slot_cands[kMaxSlotCands]{};
constinit inline std::atomic<int> g_num_slot_cands{0};

inline void addSlotCand(int32_t d) {
    int n = g_num_slot_cands.load(std::memory_order_acquire);
    for (int i = 0; i < n; ++i)
        if (g_slot_cands[i].load(std::memory_order_relaxed) == d) return;
    if (n >= kMaxSlotCands) return;
    // Racy append is fine: a duplicate or a lost candidate only costs a relearn.
    g_slot_cands[n].store(d, std::memory_order_relaxed);
    g_num_slot_cands.store(n + 1, std::memory_order_release);
}

// Learn where the wrapper RA `ra` is stored relative to `sp`. Returns the
// offset, -1 if the unwinder cannot place it (or the budget is spent), or -2
// if this thread is already inside the unwinder / a symbol scan.
inline int32_t learnSlot(uintptr_t ra, uintptr_t sp, uintptr_t stack_hi) {
    BusyGuard busy;
    if (!busy.ok) return -2;
    UFrame f[kUnwindFrames];
    const int n = collectFrames(f, kUnwindFrames);
    int32_t result = -1;
    for (int j = 1; j < n; ++j) {
        if (f[j - 1].cfa <= sp) continue;
        if (f[j].ip != ra) continue;
        uintptr_t hi = f[j - 1].cfa;
        if (hi > stack_hi) hi = stack_hi;
        for (uintptr_t a = (hi - 8) & ~uintptr_t(7); a >= sp && a + 8 <= hi; a -= 8) {
            if (stripRA(loadWord(a)) == ra) {
                const uintptr_t d = a - sp;
                if (d < 0xFFFF) result = static_cast<int32_t>(d);   // 0xFFFF = kArenaMemoNoSlot
                break;
            }
        }
        break;
    }
    if (result >= 0) g_learn_ok.fetch_add(1, std::memory_order_relaxed);
    logLearn("slot", ra, sp, result, f, n);
    return result;
}

// Learn the offset from the slot holding wrapper RA `x` (at `slot_x`) to the
// slot holding the return address of the wrapper function `x` points into.
inline int32_t learnDelta(uintptr_t x, uintptr_t slot_x, uintptr_t stack_hi) {
    BusyGuard busy;
    if (!busy.ok) return -1;
    UFrame f[kUnwindFrames];
    const int n = collectFrames(f, kUnwindFrames);
    int32_t result = -1;
    for (int j = 1; j + 1 < n; ++j) {
        if (f[j - 1].cfa <= slot_x) continue;   // first frame whose region holds slot_x
        if (f[j].ip != x) break;
        const uintptr_t caller = f[j + 1].ip;
        const uintptr_t lo = f[j - 1].cfa;
        uintptr_t hi = f[j].cfa;
        if (hi > stack_hi) hi = stack_hi;
        if (caller == 0 || hi <= lo + 8) break;
        // Highest match first: x86-64 keeps the RA at top - 8 (pushed by the
        // call); arm64 frame records sit at the top of the frame as well.
        uintptr_t found = 0;
        for (uintptr_t a = (hi - 8) & ~uintptr_t(7); a >= lo; a -= 8)
            if (stripRA(loadWord(a)) == caller) { found = a; break; }
        if (found && found > slot_x && found - slot_x < kMaxFrameSpan)
            result = static_cast<int32_t>(found - slot_x);
        break;
    }
    if (result > 0) g_learn_ok.fetch_add(1, std::memory_order_relaxed);
    logLearn("delta", x, slot_x, result, f, n);
    return result;
}

// ── Slow-path resolution ────────────────────────────────────────────────────
struct Chain {
    uintptr_t final_ra = 0;
    int levels = 0;                    // wrappers peeled
    int32_t d_slot = -1;               // level-0 slot offset (if levels > 0)
    uintptr_t ra[kMaxLevels + 1] = {};  // ra[0] = input, ra[i] = after i peels
    int32_t delta[kMaxLevels + 1] = {};  // delta[i] for wrapper ra[i]
    bool wrapper = false;              // ra[0] classified as a wrapper RA
    bool stable = true;                // result may be memoized
};

// Resolve `ra` (captured at the alloc8 entry) given the stack pointer `sp`
// smash measured on this path and the current thread's stack [lo, hi).
inline void resolve(uintptr_t ra, uintptr_t sp, uintptr_t stack_lo, uintptr_t stack_hi,
                    Chain& c) {
    c.ra[0] = ra;
    c.final_ra = ra;
    RAEntry* e0 = nullptr;
    uint8_t s0 = classify(ra, &e0);
    if (s0 == kUnknown) { c.stable = false; return; }
    if (s0 == kPlain) return;
    c.wrapper = true;
    if (s0 == kWrapperFail) return;                  // learned: cannot peel
    if (!(stack_lo && sp >= stack_lo && sp < stack_hi)) { c.stable = false; return; }
    // Locate the level-0 slot: known candidates first, then the unwinder.
    int32_t d = -1;
    const int nc = g_num_slot_cands.load(std::memory_order_acquire);
    for (int i = 0; i < nc; ++i) {
        int32_t cd = g_slot_cands[i].load(std::memory_order_relaxed);
        if (cd >= 0 && sp + cd + 8 <= stack_hi && stripRA(loadWord(sp + cd)) == ra) { d = cd; break; }
    }
    if (d < 0) {
        d = learnSlot(ra, sp, stack_hi);
        if (d == -2) { c.stable = false; return; }   // reentrant: retry later
        if (d < 0) return;                            // route on the wrapper RA
        addSlotCand(d);
    }
    c.d_slot = d;
    uintptr_t slot = sp + static_cast<uintptr_t>(d);
    uintptr_t cur = ra;
    RAEntry* e = e0;
    uint8_t s = s0;
    for (int lvl = 0; lvl < kMaxLevels; ++lvl) {
        if (s == kUnknown) { c.stable = false; break; }
        if (s == kPlain) break;
        if (s == kWrapperFail) break;
        int32_t delta;
        if (s == kWrapperDelta && e) {
            delta = e->delta.load(std::memory_order_relaxed);
        } else {
            delta = learnDelta(cur, slot, stack_hi);
            if (e) {
                if (delta > 0) {
                    e->delta.store(delta, std::memory_order_relaxed);
                    e->state.store(kWrapperDelta, std::memory_order_release);
                } else if (g_learn_attempts.load(std::memory_order_relaxed) < kMaxLearnAttempts) {
                    e->state.store(kWrapperFail, std::memory_order_release);
                }
            }
            if (delta <= 0) break;
        }
        const uintptr_t nslot = slot + static_cast<uintptr_t>(delta);
        if (nslot + 8 > stack_hi) { c.stable = false; break; }
        const uintptr_t nra = stripRA(loadWord(nslot));
        if (!findCodeSlow(nra)) { c.stable = false; break; }
        c.delta[lvl] = delta;
        c.ra[lvl + 1] = nra;
        c.levels = lvl + 1;
        c.final_ra = nra;
        slot = nslot;
        cur = nra;
        s = classify(cur, &e);
    }
}

inline bool enabled() { return config().enabled; }

// fork(): taken in SmashHeap::lock() and released in unlock() (parent and
// child alike), so a child never inherits one held by a vanished thread.
inline void lockForFork() SMASH_NO_TS_ANALYSIS {
    g_code_lock.lock();
    g_images_lock.lock();
}
inline void unlockForFork() SMASH_NO_TS_ANALYSIS {
    g_images_lock.unlock();
    g_code_lock.unlock();
}

}  // namespace smash::wraproute
