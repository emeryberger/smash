// CI diagnostic only (ci/diag-large-efault): log large-block events with the
// number of non-present pages (pagemap bit 63). LDIAG=1 turns it on.
#pragma once
#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <fcntl.h>
#include <unistd.h>
#include <sys/syscall.h>
#include "safe_printf.h"

namespace smash { namespace ldiag {
inline thread_local int g_src = -1;  // allocatePages: 0 own shard, 1 other shard, 2 bump
inline bool on() { static const bool v = std::getenv("LDIAG") != nullptr; return v; }
inline int pmfd() {
    static std::atomic<int> fd{-2};
    int f = fd.load(std::memory_order_relaxed);
    if (f == -2) { f = (int)syscall(SYS_openat, AT_FDCWD, "/proc/self/pagemap", O_RDONLY | O_CLOEXEC); fd.store(f); }
    return f;
}
// Non-present pages of [mem, mem + pages*4096); *first = first such page.
inline long missing(const void* mem, size_t pages, long* first) {
    long miss = 0; *first = -1;
    const int fd = pmfd();
    for (size_t k = 0; k < pages && fd >= 0; ++k) {
        uint64_t e = 0;
        const off_t off = (off_t)(((uintptr_t)mem / 4096 + k) * 8);
        if (pread(fd, &e, 8, off) == 8 && !((e >> 63) & 1)) { if (*first < 0) *first = (long)k; ++miss; }
    }
    return miss;
}
inline void log(const char* what, const void* mem, size_t pages, unsigned tick, int st_first, long miss, long first) {
    char b[220];
    int n = safe_snprintf(b, sizeof(b), "[ldiag] %s %p pages=%zu tick=%u src=%d missing=%ld first=%ld st=%d\n",
                          what, mem, pages, tick, g_src, miss, first, st_first);
    if (n > 0) (void)!::write(2, b, (size_t)n);
}
}}
