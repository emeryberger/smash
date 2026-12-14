// SMASH_KEEP_BLOB: a read refault keeps the page's blob aside; when the page
// goes cold again compressPage installs it instead of running the codec iff
// it decodes to exactly the new snapshot (compressor_thread.h, "Kept blobs").
// One executable, run per scenario, in full and large-only mode
// (tests/CMakeLists.txt), with SMASH_KEEP_BLOB=1 SMASH_COLD_TIMEOUT_SEC=1
// SMASH_DEFER_PHASES_MS=0 SMASH_STATS_SIGNAL=1 SMASH_PREFETCH=off.
//
//   1. Fill a 4 MiB block (one large allocation: compressible in both modes)
//      with a per-page pattern and wait until it is compressed.
//   2. Read one byte of every page of the first half: read refaults, the
//      blobs are kept (SIGUSR2 stats keep=K/...).
//   3. Change some of those pages in the scenario's way, wait until the
//      half is compressed again, then read every byte back:
//        saving  nothing changes: most recompressions must be served by the
//                kept blobs (keep=/R/ grows) and every byte must read back.
//        write   ordinary stores: the new bytes must read back.
//        kernel  writes smash sees no fault for: read() from a pipe into
//                the page, process_vm_writev to ourselves, madvise
//                (MADV_DONTNEED: the page reads back as zeros).
//        fork    the child changes pages (stores and read()) and checks its
//                copy after a compress cycle; the parent, unchanged, checks
//                its own copy and that its kept blobs were reused.
//      A kept blob reused over changed contents would restore the old bytes
//      here (the model's counterexample, model/SmashKeepBlob.tla).
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <signal.h>
#include <string>
#include <sys/mman.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>

namespace {

constexpr size_t kBlock = 4 * 1024 * 1024;
size_t g_page = 4096;

std::string captureSigusr2Stats() {
    char path[] = "/tmp/smash-keepblob-stats-XXXXXX";
    int fd = mkstemp(path);
    if (fd < 0) return {};
    unlink(path);
    int saved = dup(2);
    if (saved < 0) { close(fd); return {}; }
    fflush(stderr);
    if (dup2(fd, 2) < 0) { close(saved); close(fd); return {}; }
    kill(getpid(), SIGUSR2);  // handler runs synchronously inside kill()
    fsync(fd);
    fflush(stderr);
    dup2(saved, 2);
    close(saved);
    lseek(fd, 0, SEEK_SET);
    std::string out;
    char buf[4096];
    for (;;) {
        ssize_t n = read(fd, buf, sizeof(buf));
        if (n <= 0) break;
        out.append(buf, static_cast<size_t>(n));
    }
    close(fd);
    return out;
}

long field(const std::string& s, const char* needle) {
    auto pos = s.find(needle);
    if (pos == std::string::npos) return -1;
    return std::strtol(s.c_str() + pos + std::strlen(needle), nullptr, 10);
}

struct Stats { long compressed = -1, kept = -1, reused = -1, mismatch = -1, written = -1; };

Stats stats() {
    Stats st;
    const std::string s = captureSigusr2Stats();
    st.compressed = field(s, "  compressed=");
    auto pos = s.find("keep=");
    if (pos == std::string::npos) return st;
    long v[4] = {-1, -1, -1, -1};
    const char* p = s.c_str() + pos + 5;
    for (int k = 0; k < 4; ++k) {
        char* end = nullptr;
        v[k] = std::strtol(p, &end, 10);
        if (end == p) break;
        p = end + 1;  // skip '/'
    }
    st.kept = v[0]; st.reused = v[1]; st.mismatch = v[2]; st.written = v[3];
    return st;
}

void sleepMs(int ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }

uint8_t pat(size_t pg, size_t off, uint8_t gen) {
    return static_cast<uint8_t>((off < 64 ? off * 7 + pg : pg) + gen * 101);
}
void fillPage(unsigned char* p, size_t pg, uint8_t gen) {
    for (size_t o = 0; o < g_page; ++o) p[o] = pat(pg, o, gen);
}

// Wait until at least `want` pages are compressed.
bool waitCompressed(long want, const char* what, const char* mode) {
    Stats st;
    for (int i = 0; i < 600; ++i) {  // <= 60 s
        st = stats();
        if (st.compressed < 0 || st.kept < 0) {
            fprintf(stderr, "FAIL: SIGUSR2 stats missing compressed=/keep= (%s)\n", mode);
            return false;
        }
        if (st.compressed >= want) return true;
        sleepMs(100);
    }
    fprintf(stderr, "FAIL: %s: compressed=%ld never reached %ld (%s)\n", what, st.compressed, want, mode);
    return false;
}

// Expected generation of page pg after the scenario's changes (-1 = zeros).
int g_gen[4096];

int check(const unsigned char* b, size_t pages, const char* who, const char* mode) {
    for (size_t pg = 0; pg < pages; ++pg) {
        for (size_t o = 0; o < g_page; ++o) {
            const uint8_t want = g_gen[pg] < 0 ? 0 : pat(pg, o, static_cast<uint8_t>(g_gen[pg]));
            if (b[pg * g_page + o] != want) {
                fprintf(stderr, "FAIL: %s: page %zu byte %zu = %u, want %u (generation %d) — stale data (%s)\n",
                        who, pg, o, b[pg * g_page + o], want, g_gen[pg], mode);
                return 1;
            }
        }
    }
    return 0;
}

// Write one page through the kernel: read() from a pipe.
bool kernelWritePipe(unsigned char* dst, size_t pg, uint8_t gen) {
    int fds[2];
    if (pipe(fds) != 0) return false;
    unsigned char tmp[65536];
    for (size_t o = 0; o < g_page; ++o) tmp[o] = pat(pg, o, gen);
    size_t done = 0;
    bool ok = true;
    while (done < g_page && ok) {
        const size_t chunk = g_page - done < 4096 ? g_page - done : 4096;
        ok = write(fds[1], tmp + done, chunk) == static_cast<ssize_t>(chunk) &&
             read(fds[0], dst + done, chunk) == static_cast<ssize_t>(chunk);
        done += chunk;
    }
    close(fds[0]);
    close(fds[1]);
    return ok;
}

#ifdef __linux__
bool kernelWriteVm(unsigned char* dst, size_t pg, uint8_t gen) {
    unsigned char tmp[65536];
    for (size_t o = 0; o < g_page; ++o) tmp[o] = pat(pg, o, gen);
    struct iovec l{tmp, g_page}, r{dst, g_page};
    return process_vm_writev(getpid(), &l, 1, &r, 1, 0) == static_cast<ssize_t>(g_page);
}
#endif

}  // namespace

int main(int argc, char** argv) {
    const char* scenario = argc > 1 ? argv[1] : "saving";
    const char* lo = getenv("SMASH_LARGE_ONLY");
    const char* mode = (lo && lo[0] == '1') ? "large-only" : "full";
    g_page = static_cast<size_t>(sysconf(_SC_PAGESIZE));
    const size_t pages = kBlock / g_page;
    const size_t half = pages / 2;

    auto* b = static_cast<unsigned char*>(std::malloc(kBlock));
    if (!b) { fprintf(stderr, "FAIL: malloc\n"); return 1; }
    for (size_t pg = 0; pg < pages; ++pg) { fillPage(b + pg * g_page, pg, 0); g_gen[pg] = 0; }

    Stats s0 = stats();
    const long target = s0.compressed + static_cast<long>(pages * 9 / 10);
    if (!waitCompressed(target, "fill", mode)) return 1;
    // Non-deferred reclaim batches the PROT_NONE of just-compressed pages to
    // the end of the phase (P2 chunking): until then reads do not fault.
    sleepMs(1500);

    // 2. Read refaults on the first half.
    volatile unsigned sink = 0;
    Stats s1 = stats();
    for (size_t pg = 0; pg < half; ++pg) sink = sink + b[pg * g_page + 100];
    Stats s2 = stats();
    const long kept = s2.kept - s1.kept;
    if (kept < static_cast<long>(half * 8 / 10)) {
        fprintf(stderr, "FAIL: %zu read refaults kept only %ld blobs (keep %ld -> %ld, %s)\n",
                half, kept, s1.kept, s2.kept, mode);
        return 1;
    }

    // 3. The scenario's changes: every 3rd page of the first half.
    pid_t child = -1;
    bool in_child = false;
    if (std::strcmp(scenario, "write") == 0) {
        for (size_t pg = 0; pg < half; pg += 3) { fillPage(b + pg * g_page, pg, 1); g_gen[pg] = 1; }
    } else if (std::strcmp(scenario, "kernel") == 0) {
        for (size_t pg = 0, k = 0; pg < half; pg += 3, ++k) {
            bool ok = true;
            int gen = 2;
#ifdef __linux__
            if (k % 3 == 1) ok = kernelWriteVm(b + pg * g_page, pg, 2);
            else if (k % 3 == 2) {
                ok = madvise(b + pg * g_page, g_page, MADV_DONTNEED) == 0;
                gen = -1;
            } else
#endif
                ok = kernelWritePipe(b + pg * g_page, pg, 2);
            if (!ok) { fprintf(stderr, "FAIL: kernel write of page %zu: %s (%s)\n", pg, strerror(errno), mode); return 1; }
            g_gen[pg] = gen;
        }
    } else if (std::strcmp(scenario, "fork") == 0) {
        fflush(stderr);
        child = fork();
        if (child < 0) { fprintf(stderr, "FAIL: fork\n"); return 1; }
        if (child == 0) {
            in_child = true;
            for (size_t pg = 0, k = 0; pg < half; pg += 3, ++k) {
                if (k % 2) { fillPage(b + pg * g_page, pg, 3); }
                else if (!kernelWritePipe(b + pg * g_page, pg, 3)) { fprintf(stderr, "FAIL: child pipe write\n"); _exit(1); }
                g_gen[pg] = 3;
            }
        }
    } else if (std::strcmp(scenario, "saving") != 0) {
        fprintf(stderr, "FAIL: unknown scenario %s\n", scenario);
        return 1;
    }

    // Wait for the first half to be compressed again (the child restarts its
    // compressor after the fork: allow it the same wait).
    const char* who = in_child ? "child" : "parent";
    Stats s3 = stats();
    if (s3.compressed < 0 || s3.kept < 0) {
        fprintf(stderr, "FAIL: %s: stats missing after %s (%s)\n", who, scenario, mode);
        if (in_child) _exit(1);
        return 1;
    }
    bool recompressed = false;
    for (int i = 0; i < 600 && !recompressed; ++i) {
        Stats s = stats();
        if (s.compressed >= target) recompressed = true;
        else sleepMs(100);
    }
    Stats s4 = stats();
    if (!recompressed) {
        fprintf(stderr, "FAIL: %s: block not compressed again (compressed=%ld, %s)\n", who, s4.compressed, mode);
        if (in_child) _exit(1);
        return 1;
    }
    // Let the frames go (Phase B / the deferred-madvise sweeper), so the check
    // below reads every page back through a refault: a stale kept blob would
    // be restored here.
    sleepMs(3000);
    if (check(b, pages, who, mode)) { if (in_child) _exit(1); return 1; }

    if (in_child) {
        fprintf(stderr, "keep_blob_test: child OK (%s): keep=%ld/%ld/%ld/%ld\n",
                mode, s4.kept, s4.reused, s4.mismatch, s4.written);
        _exit(0);
    }
    const long reused = s4.reused - s2.reused;
    if (std::strcmp(scenario, "saving") == 0 || std::strcmp(scenario, "fork") == 0) {
        // Unchanged pages: most recompressions are served by the kept blobs.
        if (reused < static_cast<long>(half / 2)) {
            fprintf(stderr, "FAIL: %s: only %ld of %zu unchanged pages reused their kept blob "
                            "(keep=%ld/%ld/%ld/%ld, %s)\n",
                    scenario, reused, half, s4.kept, s4.reused, s4.mismatch, s4.written, mode);
            return 1;
        }
    }
    if (child > 0) {
        int status = 0;
        if (waitpid(child, &status, 0) != child || !WIFEXITED(status) || WEXITSTATUS(status) != 0) {
            fprintf(stderr, "FAIL: fork child failed (status 0x%x, %s)\n", status, mode);
            return 1;
        }
    }
    // A second refault cycle over everything: every byte still right.
    for (size_t pg = 0; pg < pages; ++pg) sink = sink + b[pg * g_page];
    if (check(b, pages, "parent, final", mode)) return 1;
    fprintf(stderr, "keep_blob_test: %s OK (%s): kept %ld, reused %ld; keep=%ld/%ld/%ld/%ld\n",
            scenario, mode, kept, reused, s4.kept, s4.reused, s4.mismatch, s4.written);
    std::free(b);
    (void)sink;
    return 0;
}
