# Smash TLA+ Models (+ Lean proofs)

> Re-run everything: `bash model/run_all.sh /path/to/tla2tools.jar`. Current status, the code↔model mapping and what is and isn't covered: **"2026-12 audit"** below.

This directory contains TLA+/PlusCal models of Smash's core state machine, plus
machine-checked Lean 4 formalizations of the corresponding safety properties.

## Files

### TLA+ / PlusCal
- `SmashCore.tla` / `.cfg` — the allocator↔compressor PROT/state model. A single
  `BuggyMode` constant selects fixed (`FALSE`) vs. pre-fix (`TRUE`) behaviour;
  there is no separate `*Buggy.tla` file. Run the buggy demonstration with
  `SmashCore_buggy.cfg` (`BuggyMode = TRUE`). Phase 2's compress-finish models
  all three outcomes: immediate reclaim (`COMPRESSED`), deferred reclaim
  (`COMPRESSED_SHADOW`), and the ratio-gate failure (`kMinCompressRatio` not
  met → no blob stored, `PROT_RW` restored, back to `ACTIVE`, cold streak
  consumed via `coldCount := 0` — compressPage's gate-failure path with the
  per-page fail-count backoff). The failure branch also exists in
  `SmashCoreSym.tla`'s `CompCompress` and as `compressFail` / `p2Fail` in the
  Lean modules.
- `SmashCoreSym.tla` / `.cfg` / `_buggy.cfg` — **symmetry-reduced** companion to
  `SmashCore.tla`. `Pages` / `AppThreads` / `Compressors` are model-valued
  constants and the compressor's integer cursor is replaced by a
  non-deterministic page pick, so `SYMMETRY AllSymmetry` applies. This is the
  scalable way to model-check `SmashCore` at 3+ pages (`SmashCore.tla` itself,
  with integer pages, cannot use SYMMETRY and blows up).
- `SmashRestoreRace.tla` + `_atomic.cfg` / `_split_buggy.cfg` /
  `_procmem_fixed.cfg` — the decompress-on-fault TOCTOU model (see below).

  **Zero-page sentinel note.** The all-zero-page fast path (no blob stored;
  `algo=NONE`, restore via `memset(0)`) sits *below* this model's abstraction
  and needs no model change: `snapshot` is the page's logical value at
  compress time (here: zero), and restore is `backing := snapshot` regardless
  of the mechanism (codec vs. memset). The zero path funnels through the same
  `restorePageContents()` populate-before-readable ordering, so the verified
  `procmem` variant covers it. Likewise `SmashCore`'s `hasBlob` maps to
  "`compressed_[]` entry recorded" — the sentinel *is* a recorded entry, so
  `BlobIntegrity` is unaffected.
- `SmashThreadCreate.tla` / `.cfg` / `_fixed.cfg` — the pthread_create-time
  TLS-fault model.
- `SmashForkPause.tla` + `_checkthenset_buggy.cfg` / `_setthencheck_fixed.cfg`
  — the compressor fork-pause handshake (coordEntry / pauseForFork).
  `tick()` holds per-page and CompressStore shard spinlocks, so fork() must
  never fire mid-tick (the child inherits the locks locked, no owner). The
  pre-fix coordinator order — check `paused` THEN set `inTick` — is a TOCTOU:
  prepare can set `paused` and observe `inTick = 0` inside the gap, and
  fork() proceeds concurrently with tick() (`NoForkDuringTick` violated).
  The fixed Dekker-style order — publish `inTick` FIRST, then check `paused`,
  backing off if set — passes. Both sides use seq_cst in the code; the model
  assumes SC. The 50 ms cap on the prepare wait is intentionally not modeled
  (deliberate best-effort deadlock-avoidance tradeoff).
- `SmashDeferredProtNone.tla` + `_guarded_buggy.cfg` / `_unconditional_fixed.cfg`
  — the deferred-reclaim compress-snapshot PROT_NONE crash (root-caused
  2026-07-08, full-mode rocksdb SIGSEGV/livelock; fixed in PR #55). A monitoring
  ESCALATOR arms `PROT_NONE` on a page whose state reads `ACTIVE`
  (escalateToDeepMonitoring), and the compressor's deferred-branch snapshot read
  restored `PROT_RW` only for a captured state of `ACTIVE_MONITORING` — so it read
  a `PROT_NONE` page directly and faulted. `guarded` (pre-fix) violates
  `NoProtNoneRead`; `unconditional` (the fix — restore `PROT_RW` before every
  snapshot) satisfies it. `NoStaleRead` holds in BOTH variants (the page is still
  backed, so the fix recovers live data — the crash was a fault, not corruption).
  This is precisely `SmashCore`'s `ActiveImpliesRW` broken by a transition
  `SmashCore` never modeled (the escalation arm); this model adds the arm AND the
  consumer read, and checks safety AT THE READ. TLC (run with `-deadlock`):
  `_guarded_buggy` → `NoProtNoneRead is violated`; `_unconditional_fixed` → No
  error.

### Lean 4 (machine-checked, `lean <file>.lean`)
- `SmashThreadCreate.lean` — pre-create-workers safety.
- `SmashForkPause.lean` — companion to `SmashForkPause.tla`. Inductive
  invariant `WFP` ⇒ `reachable_safe` (fixed ordering: fork never fires
  mid-tick, every reachable state); `buggy_reachable_violates` exhibits the
  check-then-set TOCTOU trace concretely.
- `SmashRestoreRace.lean` — coherence invariant ⇒ `NoStaleRead` for the atomic
  and procmem restores; concrete counterexample for the split restore.
- `SmashCore.lean` — inductive invariant `WF ⇒ SafetyInv` (fixed mode preserved
  by every transition); buggy mode reaches `state = ACTIVE ∧ pageProt = PROT_NONE`,
  violating `ActiveImpliesRW`. Single page, atomic whole-operation transitions.
- `SmashCoreConc.lean` — the **concurrent** strengthening of `SmashCore.lean`.
  Removes the single-page / atomic-operation abstraction: the state is
  `Sys ι := ι → Page` for an *arbitrary* index type `ι` (unbounded pages), and
  `Step` is a nondeterministic relation ("some thread fires some enabled
  transition on some page; all other pages unchanged") whose reachable closure
  is *every* interleaving of *any* number of threads — the thing bounded model
  checking can only sample. Multi-step compressor operations are modeled as
  separate steps, so intermediate states are observable to concurrent threads.
  Proves `reachable_safe`: `SafetyInv` holds for every page in every reachable
  state of the fixed system, for all interleavings, unbounded in both pages and
  threads. `buggy_reachable_violates` exhibits the pre-fix decommit trace.
  Machine-checked; both headline theorems depend only on `propext` (no `sorry`,
  no `Classical.choice`, no `native_decide`).
- `SmashDeferredProtNone.lean` — companion to `SmashDeferredProtNone.tla`. The
  deferred-reclaim compress-snapshot `PROT_NONE` crash (PR #55). `FixedInv`
  (`badRead = false ∧ backed`) is an inductive invariant of the `unconditional`
  variant (init + escalate/capture/snapshot preservation) ⇒ `fixed_inv_implies_safe`
  (`NoProtNoneRead`). `BackedInv` is a variant-generic invariant ⇒
  `backed_inv_implies_safe` (`NoStaleRead` in BOTH variants — the fix recovers
  live data, not decommitted zeros). `guarded_violates_safe` exhibits the exact
  crash trace (escalate arms PROT_NONE → worker captures ACTIVE → snapshot reads
  under PROT_NONE), and `guarded_crash_is_fault_not_corruption` shows that crash
  is a fault (`NoStaleRead` still holds). All five headline theorems depend on
  **zero axioms** (no `sorry`, `Classical.choice`, or `native_decide`).

### Page pins vs. the compressor (PR #175)
Both model the pin protocol (pinWaitIndex: atomic { pins++;
settlePinnedLocked }, the compressor's pin checks, the page lock), not the
per-syscall wrappers, so they apply to any caller that pins the pages a
syscall will write. A step that holds a page lock is one atomic step; the
places where the code drops the lock are explicit program counters.
Invariants: `InFlightWritable` (between "kernel consumed" and "kernel wrote"
every pinned page is PROT_RW and resident) and `NoLostMessage`.
- `SmashPhase3Pin` — a pin racing Phase 3's PROT_READ arm (flushPhase3Run).
  `_unlocked_buggy` (pre-#175: checks under the lock, unlock, mprotect):
  CAS, flush drops the lock, the pin settles the page to RW/ACTIVE, the
  PROT_READ lands on the pinned page, the kernel write fails.
  `_locked_fixed` (#175: mprotect under the lock): no error, 13 states.
  Lean: `reachable_safe`, `buggy_lost`.
- `SmashBlockedFault` — glibc frees cached thread stacks with every signal
  blocked (start_thread -> __nptl_deallocate_stack -> __nptl_free_stacks ->
  _dl_deallocate_tls) and reads each one's DTV, an ld.so allocation; a
  fault there cannot be handled (the kernel forces the default action).
  Found with clangd (SIGBUS after closing files: its worker threads exit)
  and rust-analyzer / cargo at shutdown. Threads `old` (stack cached) and
  `ex` (its exit frees old's stack, then its own); the compressor reclaims
  any untouched DTV in smash memory. `_smash_buggy` (DTVs in smash's heap)
  and `_warm_buggy` (touch only the exiting thread's own DTV before the
  signals are blocked): Alive violated. `_system_fixed` (ld.so's
  allocations come from the system allocator): no error.
  Lean (`SmashBlockedFault.lean`, any number of threads, any set of cached
  stacks freed): `reachable_safe` (no axioms), `smash_dies`, `warm_dies`.
- `SmashKernelPin` — a pin held across a blocking syscall racing every path
  that makes a page inaccessible: Phase 3, armReadCheck,
  escalateToDeepMonitoring, compressPage (deferred; non-deferred with
  SMASH_P2_CHUNK on and off), Phase B shadow reclaim, the deferred sweeper,
  plus faults from other threads. t1 pins {p1, p2}, t2 pins {p1} (pin counts,
  `PinCount`); settle may fail (VMA cap).
  Buggy cfgs, one per hole: `_nopin` (pre-#175 retry path), `_p3unlocked`,
  `_ndgap` (non-deferred compressPage dropped the lock around its snapshot
  mprotect(PROT_READ) and never re-checked the pin), `_defermadvise`
  (unlocked state check, mprotect(PROT_NONE), repair afterwards),
  `_settlefail_notouch` (the guard did not touch a pinned page, so a failed
  settle left it protected). The last three were found by this model in #175
  as first pushed and are fixed in the code.
  Fixed cfgs (2 compressor actors, 2 syscalls per thread): `_deferred`,
  `_nondeferred`, `_nondeferred_defermadvise`.
  Lean (`SmashKernelPin.lean`): arbitrary page type, arbitrary guard page
  list, any number of other pin holders (an environment that pins/unpins any
  page), every compressor transition; `reachable_safe` (propext only),
  `buggy_lost`.
  Assumption: uffd write-protect tracking is WP_ASYNC (the kernel resolves
  it itself), so it never blocks a kernel write and is not modeled.
- `SmashStdioPin` — a stdio call (fgets / fread / getline / fgetc) whose
  glibc-internal read() blocks in the kernel while the compressor may
  reclaim the FILE buffer; the kernel copies the data in whenever it
  arrives. Found with clangd under smash: fgets(stdin) waiting for the next
  LSP request, the FILE buffer reclaimed under it after the cold timeout,
  the request's copy failed with EFAULT ("Transport error: Bad address").
  The compressor is one abstract step that reclaims any unpinned page (the
  pin itself vs every compressor path is `SmashKernelPin`); a lazily
  allocated buffer may land on an already-reclaimed page.
  `_warm_buggy` (the wrappers before the fix: touch on entry, no pin):
  block, reclaim, copy fails. `_pinlazy_buggy` (pin only a buffer that
  already exists): the first call's buffer is allocated inside glibc and
  never pinned. `_pinalloc_fixed` (`_IO_doallocbuf` first, pin for the
  whole call): no error. Invariants `BlockedWritable`, `NoEFault`.
  Lean (`SmashStdioPin.lean`, unbounded calls): `reachable_safe` (propext
  only), `warm_efault`, `pinlazy_efault`.
  Since then the FILE and its buffer are system memory (`fromStdioAllocSite`),
  so this protocol now covers the caller's buffer that glibc hands the kernel
  directly (`CallerPin`: fread / fwrite / fputs / puts).
  macOS (#186): `_pinsys_fixed` (Mode "pinsys", Rounds = 3): nothing at the
  stdio entry point; the syscall guard's wrapper of read$NOCANCEL /
  write$NOCANCEL, which libsystem_c's `__sread` / `__swrite` call, pins the
  buffer before the kernel call: no error. macOS master was `_warm_buggy`
  (its stdio wrappers and the per-tick warm of the std streams only touched
  the buffer). Lean: `reachable_safe_sys` (propext only).
- `SmashStdioBufPin` — the pin on an application buffer given to setvbuf /
  setbuf / setbuffer, released by the fclose / freopen wrapper, racing the
  compressor and a new stream that reuses the FILE address and pins its own
  buffer under the same key. `_early_buggy` (release, then fclose: its final
  flush reads a reclaimed buffer), `_lookup_buggy` (fclose, then release "the
  pin of this address": by then it is the new stream's), `_detach_fixed`
  (take the slot out of the table first, release it after fclose): no error.
  Lean (`SmashStdioBufPin.lean`): `reachable_safe` (no axioms),
  `early_lost`, `lookup_lost`.
- `SmashStdioFallback` — fail closed when the startup probe of glibc's stream
  allocation sites finds nothing: the stdio wrappers pin the stream buffer
  per call (`StreamPin`), under a flag decided at the constructors before the
  compressor starts. Both probe outcomes are explored; an allocation before
  the decision is smash memory. `_nofallback_buggy` (master: probe missed, no
  pins): EFAULT. `_probeonly_buggy` (flag := probe missed, ignoring a buffer
  allocated before the probe): EFAULT. `_lateflag_buggy` (the flag starts
  off: a call entered before the decision is unpinned when the compressor
  starts): EFAULT. `_decide_fixed` (flag starts on; decided as probe missed or
  an existing stream in smash memory, Rounds = 4): no error. Lean
  (`SmashStdioFallback.lean`, unbounded calls): `reachable_safe` (propext
  only), `nofallback_efault`, `probeonly_efault`, `lateflag_efault`.

### Chunked trim with lock handoff (SmashTrimHandoff)
`CompressStore::trim()` (src/compress/compress_store.h: `trimShardChunked`,
`trimBinChunked`, `trimHandOff`) takes each shard lock in short holds
(128 free-list nodes, or 16 madvise runs) and, before each hold, lets a
store/release that is waiting for the lock go first (tickets:
`Shard::arrivals` / `served`; the trimmer spins, then yields, then sleeps
until every ticket it saw is served). Between
two holds a store can take any node, split a slot and push the remainder, or
release a blob. The pass is correct because of three things:
- a candidate page (dead at the snapshot) stops being one as soon as a slot
  on it becomes live (`clearDead`) or a free-list header is written on it
  (`pushFree`), so only pages that stayed dead with no header on them are
  decommitted;
- the walk resumes from the node it kept last only if the bin's `bin_gen`
  (bumped on every unlink) is unchanged; otherwise it restarts the bin, and
  after 8 restarts it gives up the region for this pass;
- the trimmer acquires only when every waiting store/release has been
  served, whether or not the waiter is on a CPU. (The first version waited
  only while it spun, 2^14 spin hints; a waiter that had yielded in
  `Spinlock::lockSlow` or was preempted was not waited for. On a 3-core
  macOS CI runner, and on a 12-core Mac with 24 busy processes, one release
  spanned up to 2342 trim lock holds.)

`SmashTrimHandoff.tla`: one region, three pages, two bins, the slots of the
regression scenarios in `tests/test_trim_stress.cpp` (a slot whose split
remainder's header lands exactly at the start of a dead page; free slots on a
dead page; a kept node a store can take). One node per hold, so it has every
interleaving of the code's chunk sizes. Invariants: `NoLiveOnGone`,
`NoHeaderOnGone`, `NoStaleResume`, `WaitBound` (a waiting store/release waits
for at most one trim hold), `FreeListed`, `TypeOK`.
The client can be off a CPU while it waits (`OffCpu` / `OnCpu`).
- `_fixed` (the code): no error, 7,768,927 distinct states, depth 50.
- `_nocleardead_buggy`: `NoLiveOnGone` violated (a store takes a slot on a
  candidate page after the snapshot; the page is decommitted under it).
- `_nopushclear_buggy`: `NoHeaderOnGone` violated (the split remainder is
  pushed on a bin the walk has finished; its header page is decommitted).
- `_nogen_buggy`: `NoStaleResume` violated (a store takes the walk's cursor
  node; the walk follows its `next_offset`, which is now blob bytes).
- `_nohandoff_buggy`: `WaitBound` violated.
- `_spinonly_buggy` (the first handoff): `WaitBound` violated (the waiter
  goes off its CPU during a hold; the trimmer re-acquires).

`SmashTrimHandoff.lean`, for any slot type, page type, header map, coverage
relation and number of bins, with the trimmer's steps (snapshot, keep/drop a
node of any bin in any order, restart, abandon, decommit) interleaved
arbitrarily with stores, releases, unlinks and pushes: `reachable_safe` (no
live slot and no free-list header on a decommitted page; propext only),
`nocleardead_lost`, `nopushclear_lost` (concrete traces, no axioms);
`resume_sound` (bin_gen unchanged implies the cursor node is still on the
bin) and `nogen_stale`; `handoff_wait_bound` (ticket handoff, the waiter
on or off a CPU), `nohandoff_waits_two`, `spinonly_waits_two`.

Not modeled: `resetRegion` during a pass (it clears the candidates and bumps
every `bin_gen`), several regions, and the handoff's time cap
(`kTrimHandoffMaxNs` = 20 ms): after it the trimmer takes the lock anyway
(and only spins for that ticket until it is served), so `WaitBound` holds
only for waiters that get a CPU within 20 ms.
Whether `dead_bits` matches "no live slot on the page" is the page_live
accounting, assumed here (the model's snapshot takes any subset of the pages
with no live slot).

### Added by the 2026-12 audit (see "2026-12 audit" below)
TLA+ module + `_buggy` / `_fixed` cfgs + Lean companion for each:
- `SmashShadowReclaim` — the DEFAULT deferred-reclaim lifecycle with data
  values (unprotected snapshot, unlocked `zeroFreeSlots`, allocation on
  COMPRESSING/SHADOW pages, Phase B uffd MOVE+compare / classic
  PROT_READ+compare, uffd-wp vs soft-dirty tracking).
- `SmashRestoreThirdParty` — a restore by a third party (prefetch,
  `makeInert`, shutdown drain, waiter scan, another thread's fault) while the
  owner runs unlocked: split (macOS pre-#156 / Linux fallback) vs procmem vs
  PR #156 alias-write vs atomic swap.
- `SmashNonDeferredFail` — `SMASH_DEFERRED_RECLAIM=0` give-up exits that
  write the snapshot back over a writable page.
- `SmashForkRestore` — fork() vs an in-flight fault restore (child inherits
  an RW page still marked COMPRESSED); fix options.
- `SmashUffdMoveBack` — uffd Phase B mismatch path when MOVE-back and COPY
  both fail (scratch frame dropped).
- `SmashLockToken` — PR #153's one-word page lock across fork on macOS
  (Mach port tokens reassigned in the child).
- `run_all.sh` — re-runs every cfg (with `-deadlock` for the terminating
  models) and every `.lean` (`#print axioms`).

## The Bug (Found May 2024)

> **2026-12 note:** the `slotPageCompressed` fix described here no longer
> exists. `Span::classifySlotPage` (span.h:282-312) treats page state only as
> a placement preference and the slab allocates on COMPRESSING and
> COMPRESSED_SHADOW pages. In the default deferred mode the zeroed-live-slot
> hazard is closed by Phase B's content compare instead (`SmashShadowReclaim`);
> in non-deferred mode the snapshot is taken under PROT_READ (writes fault),
> but the give-up write-back is the `SmashNonDeferredFail` bug.

The original model only included `AppThread` (read/write) and `Compressor` processes,
but **did not model the Allocator**. This missed a critical race condition:

### Race Condition: Allocation During Compression

```
Allocator                          Compressor
─────────                          ──────────
                                   lock(page)
                                   state = COMPRESSING
                                   bufferData = pageData  [copy]
                                   
check: state != COMPRESSED?
  → TRUE (it's COMPRESSING)
slotFree[slot] = FALSE
pageData[slot] = "valid"  [write vtable]
                                   
                                   bufferData[slot] = "zero"  [zeroFreeSlots]
                                   state = COMPRESSED
                                   prot = PROT_NONE
                                   unlock(page)

...later, app reads slot...
  → fault (PROT_NONE)
  → decompress: pageData = bufferData
  → pageData[slot] = "zero"  ← CORRUPTION!
  → "pure virtual method called"
```

### The Fix

In `span.h`, `slotPageCompressed()` must return true for **all** compression-related
states, not just `COMPRESSED`:

```cpp
// OLD (buggy):
return page_states->get(page_idx) == PageState::COMPRESSED;

// NEW (fixed):
PageState st = page_states->get(page_idx);
return st != PageState::ACTIVE && st != PageState::EMPTY;
```

## Running the Models

Use the command-line tools (`tla2tools.jar` + a JDK on the PATH):

```bash
# SmashCore — fixed (expect: No error). Large state space; bounded constants.
java -jar tla2tools.jar -config SmashCore.cfg       SmashCore.tla

# SmashCore — buggy (expect: SafetyInv violated) via the BuggyMode=TRUE cfg.
java -jar tla2tools.jar -config SmashCore_buggy.cfg SmashCore.tla

# SmashCoreSym — symmetry-reduced; the practical way to model-check at 3+ pages.
java -jar tla2tools.jar -config SmashCoreSym.cfg        SmashCoreSym.tla   # fixed → No error
java -jar tla2tools.jar -config SmashCoreSym_buggy.cfg  SmashCoreSym.tla   # buggy → SafetyInv violated
```

The buggy run reports `Invariant SafetyInv is violated`, with a trace ending in
the **freelist-PROT_NONE** state: a page is freed while non-RW (COMPRESSED →
PROT_NONE, or MONITORING → PROT_READ), the buggy `processDecommitEntry` skips
`commitPages`, and the allocator pops it `EMPTY → ACTIVE` with the kernel bits
still non-RW — so `state = ACTIVE` coexists with `pageProt ≠ PROT_RW`, violating
`ActiveImpliesRW`. (The fixed `DecProcess` restores `PROT_RW` before the run is
pushed to the freelist.)

> Note: an earlier revision of this model used the `state = "ACTIVE"`-only free
> guard, under which the buggy violation was **not reachable** (an ACTIVE page is
> always PROT_RW). The free guard now fires on any non-EMPTY page, faithfully to
> the real free path (which does not decompress), so the bug is reachable.

## Key Invariants

- **BlobIntegrity**: Compressed pages have blobs, active pages don't
- **ProtectionSafety**: Protection bits match state
- **NoCorruptedAllocation**: Allocated slots never contain corrupted (zeroed) data

## Model Parameters

- `NumPages = 2` — Number of pages to model
- `NumSlots = 2` — Slots per page (for allocation granularity)  
- `ColdThreshold = 1` — Ticks before a page is eligible for compression

---

# SmashRestoreRace — decompress-on-fault TOCTOU (Found June 2026)

`SmashSnapshotRace1-4` all model the COMPRESS side (snapshot → madvise → mprotect)
and the writer/reader races around it. Crucially, every one of them models the
*decompress-restore* in the fault handler as a **single atomic step**
(`pageVal := snapshot; backing := BACKED; prot := RW` all at once). The real
C++ code did not: `handleFault()` / `prefetchAdjacent()` did

```cpp
decompress(blob -> scratch);
commitPages(page_addr);              // mprotect(PROT_RW): page READABLE
memcpy(page_addr, scratch, 4096);    // decompressed data lands HERE
```

Between the `mprotect` and the `memcpy` the page is **readable but still holds
the stale/zero backing** that madvise dropped. A concurrent application reader
doing an ordinary load does not fault and does not take the per-page lock, so it
reads zeros where structured data should be → the ~67% nondeterministic
full-mode failure on neuron-cc.

`SmashRestoreRace.tla` models exactly this. The fault handler's restore is
parameterized by `RestoreVariant`:

- `"atomic"` — the OLD models' single-step restore. `NoStaleRead` **holds** —
  this is *why* the previous models never caught the bug.
- `"split"` — the real pre-fix code (mprotect-RW then memcpy, two steps).
  `NoStaleRead` is **violated**; TLC produces the reader-in-the-window trace.
- `"procmem"` — the fix (`restorePageContents`): write the decompressed bytes
  through `/proc/self/mem` while the page is still PROT_NONE, *then* flip to
  PROT_RW. `NoStaleRead` **holds**.

### Running

```bash
# Buggy (real pre-fix code) — expect: Invariant NoStaleRead is violated
java -jar tla2tools.jar -config SmashRestoreRace_split_buggy.cfg   SmashRestoreRace.tla

# Old models' assumption — expect: No error (shows why they missed it)
java -jar tla2tools.jar -config SmashRestoreRace_atomic.cfg        SmashRestoreRace.tla

# The fix — expect: No error
java -jar tla2tools.jar -config SmashRestoreRace_procmem_fixed.cfg SmashRestoreRace.tla
```

### Key invariant

- **NoStaleRead**: no reader ever observes physical backing that disagrees with
  the page's current logical value. Violated only by the `"split"` restore.

The corresponding fix lives in `src/compress/compressor_thread.h`
(`CompressorThread::restorePageContents()`).

---

---

# 2026-12 audit: models vs. the code (re-anchored to master 1fe4dbe)

Re-audit of every model against the code after PRs #61–#156. Re-anchored after
the merge train **#159, #167, #165, #166, #164, #153, #158, #163, #160**:
file:line references below are to master **1fe4dbe** (`src/compress/
compressor_thread.h` unless noted). This section supersedes the 2026-06-18
status table at the end of this file.

Three kinds of claim appear here, kept distinct:
- **proven**: a Lean theorem, unbounded in the stated parameters. Checked with
  `lean` 4.36; no `sorry`; `#print axioms` shows only `propext`, or nothing.
- **model-checked**: TLC exhausted the state space at the stated bounds.
- **argued**: informal reasoning from the code. Not checked.

No refinement proof connects any model to the C++. The models are
hand-written abstractions of the orderings cited. All models assume
sequentially consistent memory.

## Merged fixes for the races this audit found

| Race | Merged fix | Model (buggy → fixed) |
|---|---|---|
| macOS split restore by a third party (lost writes) | #156 (c4cf368): `writeViaAlias` | `SmashRestoreThirdParty` `_split_*_buggy` → `_alias_*_fixed` |
| Linux / macOS commit-then-copy restore fallbacks | #167 (44f55add): removed. Linux falls back to `vm::swapInPage` (mremap of a filled page); otherwise the page stays COMPRESSED and re-faults | `_split_dropped_buggy`, `_alias_fallback_buggy` → `_swap_*_fixed` |
| fork() lands inside a restore | #165 (038f1049): fork gate (`util/fork_gate.h`), uncapped `pauseForFork` tick wait, `tryEnter` for makeInert / waiter pin | `SmashForkRestore` `_master_*_buggy` → `_gate_*_fixed` |
| Non-deferred give-up write-back | #167: `handBackSnapshotPage` (2133) | `SmashNonDeferredFail` `_writeback_*_buggy` → `_handback167_fixed` |
| uffd MOVE-back + COPY double failure | #159 (36e52015): `restoreScratchLocked` (1013) | `SmashUffdMoveBack` `_master_*_buggy` → `_retry_fixed`. The merged chain itself has a residual window, see gap 5 |
| #153 macOS fork lock token | #153 (c2b2f862): `releaseForeignForFork` with `fork_token_` (vm/page_state.h:147-191) | `SmashLockToken` `_macos_*_buggy` → `_record_forker_fixed` |
| `makeResidentPageWritable` destructive `remapPages` fallback | #167: removed; on failure the page stays inaccessible and re-faults (6324) | argued |

## How a COMPRESSED page is restored, per platform

`restorePageContents` (5765). Every failure leaves the page COMPRESSED with its
blob, and the access re-faults.

| Platform / path | Mechanism | Atomic w.r.t. unlocked app threads? | Model |
|---|---|---|---|
| Linux, uffd arena page (6.8+, default) | `UFFDIO_COPY` into the MISSING page | yes: atomic install | `SmashRestoreThirdParty` "swap" (proven, checked) |
| Linux, uffd page PROT_NONE'd for fork | `UFFDIO_COPY` (exist_ok) **then** `mprotect(RW)` (#138) | yes | "procmem" (proven, checked) |
| Linux classic | `pwrite(/proc/self/mem)` while PROT_NONE, **then** `mprotect(RW)`. If that mprotect fails: return false, the page stays COMPRESSED | yes | `SmashRestoreRace` / `SmashRestoreThirdParty` "procmem" (proven, checked) |
| Linux, no `/proc/self/mem` or pwrite failed | `vm::swapInPage` (vm/platform_mem.h:290): `mremap(MREMAP_FIXED)` of a filled private page over the target. Failure: stays COMPRESSED | yes: atomic mapping replacement | "swap" (proven, checked) |
| macOS (#156) | write through a `mach_vm_remap` alias while PROT_NONE (vm/platform_mem.h:314), **then** `mprotect(RW)`. Alias or mprotect failure: stays COMPRESSED (#167 removed the fallback) | yes | "alias" (checked; proven as "procmem") |
| **Historical, no longer shipped**: macOS before #156, and the commit-then-copy fallbacks removed by #167 | `commitPages`/`remapPages` **then** `memcpy` | no | `_split_kept_buggy`, `_split_dropped_buggy`, `_alias_fallback_buggy`: kept as counterexamples of the removed orderings |

Measured on macOS 26 / arm64, 16 KiB pages (`tmp/formal/macos/madv_probe.c`):
`MADV_FREE_REUSABLE` fails with EPERM on PROT_NONE **and** on PROT_READ pages,
and the bytes stay. Phase B (`reclaimShadowRange` 5224: PROT_NONE at 5380, then
decommit) and the deferred-madvise sweeper (`sweepDeferredMadvise` 7161)
mprotect PROT_NONE before `decommitPages`. So in deferred mode macOS never
frees a compressed page's frame. That is an RSS issue, not a data issue.

## Code ↔ model mapping (master 1fe4dbe)

✔ = the abstraction still matches the code. △ = it diverged; the effect is
stated.

| Model element | Code | Status |
|---|---|---|
| SmashCore page states EMPTY…COMPRESSED_SHADOW | `PageState`, vm/page_state.h | ✔ |
| SmashCore Phase 2 = lock, PROT_READ, snapshot, PROT_NONE | default is the **deferred** branch of `compressPage` (3522): no PROT_READ, snapshot of a **writable** page, then SHADOW. The PROT_READ path is `SMASH_DEFERRED_RECLAIM=0` only | △ SmashCore has no data values; covered by `SmashShadowReclaim` |
| SmashCore Phase B = PROT_READ → verify → reclaim | classic: `reclaimShadowRange` (5224; PROT_READ, `shadowMatches` 5355, PROT_NONE 5380). uffd (default on 6.8+): `uffdReclaim` (4924) / `reclaimBatch` (4978): **UFFDIO_MOVE out → `reclaimVerify` (952, a test-hook wrapper of `shadowMatches` 2543) → drop, or restore via `restoreScratchLocked`** | △ new path; `SmashShadowReclaim` "uffd" |
| Allocator excludes compression states (README "The Bug") | `Span::classifySlotPage` (core/span.h:316): page state is a **preference only**; `takeSlot` (427) has no page lock | △ the May-2024 fix is gone; safety rests on the Phase B compare (`SmashShadowReclaim`, proven) |
| SmashCore fault handler = blocking page lock | `handleFault` (11457) → `handleFaultImpl` (11480) | ✔ (plus uffd SIGBUS cases and the fork gate) |
| `accessed_` / soft-dirty as "written since snapshot" | used **only** to discard (5302). The comment at 4132 ("writes after the snapshot reach accessed_ via the next write scan") is **false** in soft-dirty mode: `clearSoftDirty()` (6756) runs at tick end (8055), after Phase 2 | △ safe today; `_track_only_*_buggy` shows tracking alone is unsound in **both** modes |
| SmashRestoreRace: the restorer is the fault handler; readers only | restorers include prefetch (`prefetchPage` 4725), makeInert (7598) → `restoreCompressedLocked` (7568), `drainAllForShutdown` (9535), the waiter pin (`pinWaitIndex` 11236 → `settlePinnedLocked` 11421). Writers matter, not only readers | △ `SmashRestoreThirdParty` |
| SmashForkPause: NoForkDuringTick | `pauseForFork` (2170): **uncapped** `in_tick_` wait (2197) since #165 | ✔, but insufficient: `SmashForkRestore` |
| uffdPrepareFork (MISSING never reaches the child) | `uffdPrepareFork` (830): COMPRESSED and SHADOW checked under the page lock; every MOVE path checks `forkPending()` (605) under the lock | ✔ `SmashForkRestore` `_master_nomissing_fixed` |
| fork gate | `ForkGate` (util/fork_gate.h:47; `tryEnter` 68, `close` 80); closed first in `SmashHeap::lock()` (smash_heap.h:2216) on Linux. Blocking enter: `handleFault` (11464; skipped when the thread already holds the page lock, 11462), `pinWaitPage` (11231), detaches, `drainAllForShutdown` (9544). `tryEnter`: makeInert (7606), `pinWaitIndex` (11242) | ✔ `SmashForkRestore` "gate" (all listed, incl. drain and the skip) |
| deferred madvise sweeper | `sweepDeferredMadvise` (7161): tryLock, recheck COMPRESSED + pending, PROT_NONE, decommit | ✔ (argued; same per-page pattern as SmashCore DecProcess) |
| wait pins | checked under the page lock in `compressPage`, `escalateToDeepMonitoring` (3326), `armReadCheck` (1105), Phase B. `flushPhase3Run` (3418) mprotects after unlocking | ✔ for data (argued); #150 and the Phase 3 gap are EFAULT/hang, not corruption |
| #149 fast recompress of prefetched-untouched pages | `pf_mark_` only lowers floors in `phase2Range` (2931); reclaim still goes through `compressPage` + the Phase B compare | ✔ (argued); safe *because* of the compare |
| non-deferred give-up exits | `handBackSnapshotPage` (2133; called at 4009, 4052, 4184, 4240): protect RW, no copy-back | ✔ fixed by #167: `SmashNonDeferredFail` `_handback167_fixed` |
| uffd verify-mismatch error path | `restoreScratchLocked` (1013): MOVE back; rounds of COPY, `/proc/self/mem`, PROT_NONE + ZEROPAGE + pwrite + PROT_RW; abort | ✔ data never silently dropped; **residual window** in step 3 (gap 5): `SmashUffdMoveBack` "chain159" |
| #153 one-word page lock across fork (macOS Mach port token) | vm/page_state.h:147-191 (`fork_token_`, `noteForkPrepare`) | ✔ fixed: `SmashLockToken` `_record_forker_fixed` |
| large-block free path | `releaseCompressedPages` (12065) from core/large_alloc.h:304 `deallocate` (no lock the fork prepare takes before the store locks) | ✔ `SmashForkRestore` actor F (fork mid-free only leaks the block in the child) |
| SmashExternalRace / SmashFreePoolRace / SmashThreadCreate / SmashDeferredProtNone | unchanged code paths | ✔ |
| SmashAllocSettle: refill settle, alloc hold, stale lanes | `settleRefillBatch` (smash_heap.cpp) from `ThreadCache::refill` → `settleAllocPage`; `ThreadCache::markCachedLanes` → `holdCachedRange` (`scanThreadCaches`, after `scanFutexWaiters` in the tick); the stale bit in `ThreadCache::allocate` / `deallocate` (core/thread_cache.h) and `settleStaleLane` from `refill` / `drain`; `allocHeld` in `phase1Range` (uses the hold), `phase2Range`, `compressPage` (after the CAS, fenced), `armReadCheck`, `escalateToDeepMonitoring`, `flushPhase3Run` (compressor_thread.h) | ✔ refill path proven (Lean, every floor, Phase 3 on or off); cache path TLC only, with the residual windows below |
| SmashAllocScan: the scan against the owner, step by step | `ThreadCache::markCachedLanes` (count load, OR, slot loads) against `allocate` / `deallocate` / `refill` / `drain` / `drainAll` / `reset` (core/thread_cache.h, smash_heap.cpp), every lane access atomic (`putSlot` / `putCount`) | ✔ TLC (2 blocks, weak and sc reads) and Lean (unbounded ticks, one tracked block) with untorn reads; a torn read violates; non-TAP age orders violate (not covered) |

## Ranked gaps, and what covers them now

1. **Split restore by a third party** (lost writes). **Fixed**: #156 (macOS
   alias write), and #167 removed the remaining commit-then-copy fallbacks.
   `SmashRestoreThirdParty`: checked and proven. The `_split_*_buggy` and
   `_alias_fallback_buggy` configs model code that is **no longer shipped**;
   they are kept as historical counterexamples.
2. **Fork-child restore window** (lost child write, or a zero page in the
   child). **Fixed** by the fork gate, #165 (merged as 038f1049). The
   model's "gate" variant follows the merged ordering:
   - The gate closes before any smash lock is taken. On Linux that is
     before `pauseForFork` and the uffd scan; on macOS, `pauseForFork` runs
     first, in the atfork prepare.
   - Blocking enter is used by app-thread restores (fault and prefetch,
     `pinWaitPage`, detach) and by `drainAllForShutdown` (actor D).
   - `handleFault` **skips** the gate when the faulting thread already
     holds that page's lock (actor T's self-fault).
   - Compressor-thread fault restores are exempt and are drained by the
     uncapped tick wait.
   - makeInert and the waiter pin use `tryEnter`.

   Results:
   - **TLC**, fixed configs run WITHOUT `-deadlock`, stuttering allowed only
     after fork:
     - `_gate_{uffd,classic}_linux_fixed` and `_gate_classic_macos_fixed`
       (with D and the self-fault skip), and
       `_gate_classic_exempt_{linux,macos}_fixed`: exhaustive, no error, no
       deadlock.
     - Reachability probes confirm all of these occur: a self-fault while
       the gate is closed, D mid-restore, D waiting at the closed gate
       during the prepare, an exempt compressor restore while the forker
       waits, makeInert/pin bailing (Linux order), fork mid-free, and child
       reuse of a freed block.
   - **Buggy configs**, still violated:
     - `_gateNoSkip_classic_linux_deadlock_buggy`: the self-fault enters the
       gate, giving "Deadlock reached". The skip is **necessary**.
     - `_gateStrictWait_…_deadlock_buggy`: a compressor waits at the gate:
       deadlock.
     - `_gateCapped_…_buggy`: b1ecca3's 50 ms cap.
     - master, `_publishFirst_buggy`, buggyB / buggyScan.
   - **Lean:** `gate_safe` (propext) covers the gated restorer. The tick,
     `tryEnter`, the free path, the drain, the skip and deadlock freedom are
     TLC-only.
   - Nested entries other than the self-fault are argued: the outer section
     is already counted by the drain.
3. **Default deferred lifecycle with data** (unprotected snapshot +
   allocation on SHADOW pages). No bug. `SmashShadowReclaim` proves the
   Phase B compare makes it safe for **any** blob, and shows compare-first /
   tracking-only orderings lose writes.
4. **Non-deferred give-up write-back** (`SMASH_DEFERRED_RECLAIM=0`).
   **Fixed** by #167 (`handBackSnapshotPage`). `SmashNonDeferredFail`
   `_handback167_fixed` encodes the merged code: protect RW only; if the
   mprotect fails the page stays PROT_READ and a store faults and retries.
   Checked, and proven (`handback_safe`).
5. **uffd MOVE-back + COPY double failure.** **Fixed** by #159
   (`restoreScratchLocked`): it never drops the only copy, and aborts
   rather than zero-filling. `SmashUffdMoveBack` "chain159" encodes the
   merged chain exactly: MOVE back; then rounds of (1) `UFFDIO_COPY`,
   (2) `/proc/self/mem` (present pages only), (3) PROT_NONE → ZEROPAGE →
   pwrite → PROT_RW; abort after the last round.

   **Residual (found here):** in step 3 the code makes the page PROT_RW even
   when the ZEROPAGE succeeded and the pwrite failed
   (`if (vm::protectPages(RW)) { if (ok) break; }`, 1039-1042). For the rest
   of that round, unlocked app threads read the **zero page**, and their
   stores are overwritten if a later round succeeds (or the process aborts).
   - `_chain159_buggy`: NoDataLoss violated (13-state trace).
   - `_chain159fix_fixed`, which makes the page RW only once the data is in
     place: exhaustive pass.
   - Lean: `Chain159.fix_safe` and `Chain159.shipped_violates` (no axioms).
   - It needs three failures (MOVE-back, COPY, and the `/proc/self/mem`
     write). **Not fixed.**
6. **#153 macOS lock token in the fork child** (crash/hang). **Fixed** in
   #153 (c2b2f862, record-forker). `SmashLockToken` `_record_forker_fixed`:
   checked and proven.
7. **Not modeled (argued only)**:
   - ARM64 ordering of the unlocked bitmap read in `zeroFreeSlots` (2491)
     against an app store. It can only zero a slot in the blob; deferred
     mode's compare re-reads it one or more ticks later. Non-deferred without
     SYS_membarrier (macOS) has no later compare. Theoretical.
   - The syscall EFAULT retry semantics (agents/syscall-compat.md).
   - #152 routing memo and #154 thrash backoff: audited, they affect policy
     only, never protection, restore or pin ordering.
   - Liveness: no cfg checks a liveness PROPERTY. The gate configs check
     deadlock freedom (a safety property) only.
   - `makeResidentPageWritable`'s destructive remap fallback: **removed** by
     #167.

## Results (TLC 2026.12.03, `-workers 8`; Lean 4.36; re-run on master 1fe4dbe + this branch)

| cfg | expected | result | distinct states | depth | trace (states) |
|---|---|---|---|---|---|
| `SmashCore` | pass | No error (exhaustive) | 951058914 | 162 | - |
| `SmashCoreSym` | pass | No error (exhaustive) | 24804 | 34 | - |
| `SmashCoreSym_buggy` | violated | **SafetyInv is violated.** | 206 (at stop) | 8 | 6 |
| `SmashCore_buggy` | violated | **SafetyInv is violated.** | 1477074 (at stop) | 23 | 23 |
| `SmashDeferredProtNone_guarded_buggy` | violated | **NoProtNoneRead is violated.** | 6 (at stop) | 4 | 4 |
| `SmashDeferredProtNone_unconditional_fixed` | pass | No error (exhaustive) | 6 | 4 | - |
| `SmashExternalRace_locked_fixed` | pass | No error (exhaustive) | 7 | 5 | - |
| `SmashExternalRace_unlocked_buggy` | violated | **NoUnmappedRead is violated.** | 10 (at stop) | 5 | 5 |
| `SmashForkPause_checkthenset_buggy` | violated | **NoForkDuringTick is violated.** | 20 (at stop) | 8 | 7 |
| `SmashForkPause_setthencheck_fixed` | pass | No error (exhaustive) | 16 | 6 | - |
| `SmashForkRestore_buggyB_nomissing_buggy` | violated | **NoMissingLiveInChild is violated.** | 384 (at stop) | 15 | 13 |
| `SmashForkRestore_buggyScan_nomissing_buggy` | violated | **NoMissingLiveInChild is violated.** | 311 (at stop) | 12 | 10 |
| `SmashForkRestore_gateCapped_classic_exempt_buggy` | violated | **ChildCoherent is violated.** | 5349 (at stop) | 22 | 20 |
| `SmashForkRestore_gateNoSkip_classic_linux_deadlock_buggy` | violated | Error: Deadlock reached. | 461 | 17 | 10 |
| `SmashForkRestore_gateStrictWait_classic_linux_deadlock_buggy` | violated | Error: Deadlock reached. | 1931 | 15 | 12 |
| `SmashForkRestore_gate_classic_exempt_linux_fixed` | pass | No error (exhaustive) | 7285 | 36 | - |
| `SmashForkRestore_gate_classic_exempt_macos_fixed` | pass | No error (exhaustive) | 6793 | 36 | - |
| `SmashForkRestore_gate_classic_linux_fixed` | pass | No error (exhaustive) | 41417 | 42 | - |
| `SmashForkRestore_gate_classic_macos_fixed` | pass | No error (exhaustive) | 36303 | 42 | - |
| `SmashForkRestore_gate_uffd_linux_fixed` | pass | No error (exhaustive) | 45441 | 43 | - |
| `SmashForkRestore_master_classic_coherent_buggy` | violated | **ChildCoherent is violated.** | 487 (at stop) | 17 | 15 |
| `SmashForkRestore_master_coherent_buggy` | violated | **ChildCoherent is violated.** | 693 (at stop) | 19 | 17 |
| `SmashForkRestore_master_nomissing_fixed` | pass | No error (exhaustive) | 1137 | 32 | - |
| `SmashForkRestore_master_nozero_buggy` | violated | **ChildNoZero is violated.** | 963 (at stop) | 25 | 18 |
| `SmashForkRestore_publishFirst_buggy` | violated | **ChildCoherent is violated.** | 851 (at stop) | 19 | 17 |
| `SmashForkRestore_reconcile_fixed` | pass | No error (exhaustive) | 1023 | 31 | - |
| `SmashForkRestore_waitRestores_fixed` | pass | No error (exhaustive) | 845 | 31 | - |
| `SmashFreePoolRace_locked_fixed` | pass | No error (exhaustive) | 5 | 4 | - |
| `SmashFreePoolRace_unlocked_buggy` | violated | **NoCorrupt is violated.** | 7 (at stop) | 4 | 3 |
| `SmashLockToken_linux_fixed` | pass | No error (exhaustive) | 864 | 5 | - |
| `SmashLockToken_macos_NoFalseHeld_buggy` | violated | **NoFalseHeld is violated.** | 1303 (at stop) | 4 | 4 |
| `SmashLockToken_macos_NoStaleOwner_buggy` | violated | **NoStaleOwner is violated.** | 1276 (at stop) | 4 | 4 |
| `SmashLockToken_macos_buggy` | violated | **ForkerKeeps is violated.** | 1207 (at stop) | 4 | 4 |
| `SmashLockToken_record_forker_fixed` | pass | No error (exhaustive) | 2304 | 5 | - |
| `SmashLockToken_release_all_fixed` | pass | No error (exhaustive) | 1176 | 4 | - |
| `SmashNonDeferredFail_fixed` | pass | No error (exhaustive) | 1115 | 17 | - |
| `SmashNonDeferredFail_handback167_fixed` | pass | No error (exhaustive) | 909 | 15 | - |
| `SmashNonDeferredFail_writeback_buggy` | violated | **NoLostWrite is violated.** | 391 (at stop) | 10 | 9 |
| `SmashNonDeferredFail_writeback_stale_buggy` | violated | **AccessibleCoherent is violated.** | 301 (at stop) | 9 | 8 |
| `SmashNonDeferredFail_writeback_zeroslot_buggy` | violated | **NoZeroedNewSlot is violated.** | 430 (at stop) | 11 | 9 |
| `SmashRestoreRace_atomic` | pass | No error (exhaustive) | 684 | 22 | - |
| `SmashRestoreRace_procmem_fixed` | pass | No error (exhaustive) | 828 | 24 | - |
| `SmashRestoreRace_split_buggy` | violated | **NoStaleRead is violated.** | 178 (at stop) | 10 | 7 |
| `SmashRestoreThirdParty_alias_dropped_fixed` | pass | No error (exhaustive) | 720 | 16 | - |
| `SmashRestoreThirdParty_alias_fallback_buggy` | violated | **NoLostWrite is violated.** | 362 (at stop) | 10 | 7 |
| `SmashRestoreThirdParty_alias_kept_fixed` | pass | No error (exhaustive) | 555 | 16 | - |
| `SmashRestoreThirdParty_procmem_dropped_fixed` | pass | No error (exhaustive) | 555 | 16 | - |
| `SmashRestoreThirdParty_procmem_kept_fixed` | pass | No error (exhaustive) | 555 | 16 | - |
| `SmashRestoreThirdParty_split_dropped_buggy` | violated | **AccessibleCoherent is violated.** | 69 (at stop) | 6 | 5 |
| `SmashRestoreThirdParty_split_kept_buggy` | violated | **NoLostWrite is violated.** | 212 (at stop) | 9 | 8 |
| `SmashRestoreThirdParty_split_kept_stale_buggy` | violated | **NoStaleRead is violated.** | 305 (at stop) | 9 | 7 |
| `SmashRestoreThirdParty_swap_dropped_fixed` | pass | No error (exhaustive) | 555 | 16 | - |
| `SmashRestoreThirdParty_swap_kept_fixed` | pass | No error (exhaustive) | 555 | 16 | - |
| `SmashShadowReclaim_classic_cmp_first_buggy` | violated | **CoherenceInv is violated.** | 1290216 (at stop) | 22 | 21 |
| `SmashShadowReclaim_classic_cmp_first_lostread_buggy` | violated | **NoLostWrite is violated.** | 2712076 (at stop) | 28 | 26 |
| `SmashShadowReclaim_classic_softdirty` | pass | No error (exhaustive) | 7050053 | 58 | - |
| `SmashShadowReclaim_classic_wpscan` | pass | No error (exhaustive) | 6428433 | 58 | - |
| `SmashShadowReclaim_track_only_softdirty_buggy` | violated | **CoherenceInv is violated.** | 221530 (at stop) | 18 | 17 |
| `SmashShadowReclaim_track_only_softdirty_lostread_buggy` | violated | **NoLostWrite is violated.** | 610634 (at stop) | 24 | 22 |
| `SmashShadowReclaim_track_only_wpscan_buggy` | violated | **CoherenceInv is violated.** | 235105 (at stop) | 18 | 17 |
| `SmashShadowReclaim_track_only_wpscan_lostread_buggy` | violated | **NoLostWrite is violated.** | 546909 (at stop) | 24 | 22 |
| `SmashShadowReclaim_uffd_cmp_first_buggy` | violated | **CoherenceInv is violated.** | 481513 (at stop) | 23 | 21 |
| `SmashShadowReclaim_uffd_cmp_first_lostread_buggy` | violated | **NoLostWrite is violated.** | 1029608 (at stop) | 27 | 26 |
| `SmashShadowReclaim_uffd_softdirty` | pass | No error (exhaustive) | 5057238 | 57 | - |
| `SmashShadowReclaim_uffd_wpscan` | pass | No error (exhaustive) | 4899645 | 57 | - |
| `SmashThreadCreate` | violated | **SafetyInv is violated.** | 2581 (at stop) | 21 | 20 |
| `SmashThreadCreate_fixed` | pass | No error (exhaustive) | 36306 | 40 | - |
| `SmashUffdMoveBack_chain159_buggy` | violated | **NoDataLoss is violated.** | 381 (at stop) | 20 | 14 |
| `SmashUffdMoveBack_chain159fix_fixed` | pass | No error (exhaustive) | 524 | 25 | - |
| `SmashUffdMoveBack_master_buggy` | violated | **DataExists is violated.** | 93 (at stop) | 15 | 7 |
| `SmashUffdMoveBack_master_read_buggy` | violated | **NoDataLoss is violated.** | 114 (at stop) | 17 | 12 |
| `SmashUffdMoveBack_park_fixed` | pass | No error (exhaustive) | 115 | 15 | - |
| `SmashUffdMoveBack_retry_fixed` | pass | No error (exhaustive) | 111 | 15 | - |

With 8 TLC workers the violated runs' stop counts and counterexample lengths vary slightly from run to run; the passes are exhaustive and deterministic.

Lean (`lean` 4.36; each file ends with `#print axioms` for its headline theorems):

| file | headline theorems | axioms |
|---|---|---|
| `SmashShadowReclaim.lean` | `uffd_safe`, `classic_safe` (any slot type σ, any values, any blob); `classicCmpFirst_violates`, `uffdCmpFirst_violates` | propext |
| `SmashRestoreThirdParty.lean` | `procmem_safe` (= #156 alias, Linux procmem), `swap_safe`; `split_violates` | propext / none |
| `SmashNonDeferredFail.lean` | `handback_safe` (the merged #167 `handBackSnapshotPage`), `fixed_safe` (any σ); `writeback_violates` | propext / none |
| `SmashForkRestore.lean` | `gate_safe` (the shipped fork gate), `reconcile_safe`, `waitRestores_safe`; `master_violates_stale`, `master_violates_zero`, `publishFirst_violates` (gated restorer only; the free path and the exempt compressor restore are TLC-only) | propext |
| `SmashUffdMoveBack.lean` | `retry_safe`, `park_safe`, `Chain159.fix_safe` (#159's chain with RW only once the data is in place); `master_violates`, `master_m6_no_data`, `Chain159.shipped_violates` (the merged chain exposes the zero page) | propext / none |
| `SmashLockToken.lean` | `fixed_safe` (record_forker, release_all given its premise, linux; any thread/page type, injective nonzero tokens); `macos_violates` | propext / none |
| existing 8 files | unchanged statements | propext / none (SmashRestoreRace previously also used Classical.choice + Quot.sound via `simp` over `Int` `!=`; now `decide`) |

No `sorry` anywhere. All 14 files check with zero errors.

TLC bounds: SmashShadowReclaim Slots={s1,s2}, Vals={0,1}, 2 app threads, MaxOps=3, MaxComp=3 ticks;
SmashRestoreThirdParty MaxCycles=3, MaxOwnerOps=4, 2 restorers; SmashNonDeferredFail Slots={s1,s2}, Vals={1,2}, MaxOps=4, MaxComp=2;
SmashForkRestore one page, MaxW=2, MaxCW=1, MaxComp=2, MaxFault=2, MaxTick=2, uffd and classic modes, Linux and macOS prepare orderings, with the shutdown drain (D) and the self-fault gate skip in the shipped-gate configs; SmashUffdMoveBack MaxFail=2, MaxW=2, MaxComp=2 (chain159: MaxFail=4, MaxRound=2);
SmashLockToken 3 threads, 2 pages, Tokens {1,2,3,4}, one fork. `*_lostread_buggy` cfgs check only NoLostWrite, so the trace ends at the app's stale read of its own lost write
(the plain `_buggy` cfgs stop earlier, at the CoherenceInv precursor: the blob disagrees with the data).
Violated runs report the distinct states at the point TLC stopped; the trace length is TLC's shortest (BFS) counterexample.

`SmashCore.cfg` (2 pages, 2 app threads, 2 compressors, ColdThreshold=1, MaxReleases=1) is **exhausted**: No error, 951,058,914 distinct states (7.19 G generated), depth 162, 31 min on 40 workers (cloudnew, TLC 2026.12.03). `SmashCore_buggy` there: SafetyInv violated, 23-state trace.
The symmetry-reduced `SmashCoreSym.cfg` (3 pages) is exhaustive.


Baseline notes:
- `SmashThreadCreate.tla` was committed without its PlusCal translation (cfgs
  failed with "SafetyInv not defined"). It is now translated.
- `SmashExternalRace` and the other run-to-completion models need
  `-deadlock`; `run_all.sh` passes it.

---

# Model status / code sync (verified 2026-06-18)

> Historical; superseded by the 2026-12 audit above.

Re-checked every model in this directory against the current code. TLC results
(`tla2tools.jar` + JDK 21); Lean results (`lean <file>.lean`, zero errors):

| Model | Config | Result | Corresponds to |
|-------|--------|--------|----------------|
| `SmashRestoreRace` | `_atomic` | PASS (no error) | old models' atomic restore (why they missed the bug) |
| `SmashRestoreRace` | `_split_buggy` | **VIOLATED** NoStaleRead | the pre-fix mprotect-then-memcpy restore |
| `SmashRestoreRace` | `_procmem_fixed` | PASS (no error) | the shipped `restorePageContents` fix |
| `SmashCore` | `SmashCore.cfg` (BuggyMode=FALSE) | no violation found (state space large; not exhausted in bounded time) | allocator↔compressor PROT/state desync |
| `SmashCore` | `SmashCore_buggy.cfg` (BuggyMode=TRUE) | **VIOLATED** SafetyInv | freelist-PROT_NONE on the decommit→alloc-pop path |
| `SmashCoreSym` | `SmashCoreSym.cfg` (3 pages, symmetry) | **PASS, exhaustive** (24,804 distinct states) | symmetry-reduced `SmashCore`, fixed |
| `SmashCoreSym` | `SmashCoreSym_buggy.cfg` | **VIOLATED** SafetyInv | symmetry-reduced `SmashCore`, buggy |

Lean formalizations (machine-checked safety, independent of TLC):

| Lean file | Proves |
|-----------|--------|
| `SmashThreadCreate.lean` | pre-create-workers ⇒ `threadCreateSafe` (inductive invariant) |
| `SmashRestoreRace.lean` | coherence inv ⇒ `NoStaleRead` (atomic, procmem); split ⇒ concrete violation |
| `SmashCore.lean` | `WF ⇒ SafetyInv`, `WF` preserved by all fixed-mode transitions; buggy trace ⇒ violation (single page, atomic ops) |
| `SmashCoreConc.lean` | `reachable_safe`: `SafetyInv` for every page in every reachable state of the concurrent system — unbounded pages, unbounded threads, all interleavings; buggy trace ⇒ violation |

Note: the historical table referenced `SmashSnapshotRace4` and `SmashCoreBuggy`;
those files were never committed (the compress-side races are now subsumed by
`SmashRestoreRace`, and the buggy `SmashCore` is selected by `BuggyMode=TRUE`
rather than a separate module).

Notes:
- `SmashCore.tla` (the broad allocator+compressor PlusCal model) was left
  **untranslatable** by commit 823515f (double `lock[target]` assignment under
  one label). Fixed and re-translated; it model-checks again. Its state space
  is large; exhaustive runs are best done with bounded constants.
- The two race-specific models (`SmashRestoreRace`, `SmashSnapshotRace4`) are
  the ones that map 1:1 to the shipped data-race fixes and are confirmed in
  sync — each passes in the fixed configuration and produces a counterexample
  in the buggy configuration.
- TLC error-trace artifacts (`*_TTrace_*.tla/.bin`) are generated on a
  violation and are not source; they can be deleted.

## Lazy resolution of the Linux wrappers (SmashLazyResolve)

`SMASH_LAZY_RESOLVE` resolves a wrapper's real libc function with dlsym on first use; a recursion guard skips resolution when dlsym re-enters a wrapper on the same thread, and the skipped call fails (ENOSYS). The guard was one process-wide flag, so a second thread's first call to a different wrapper failed while the first thread resolved (the nightly's `test_log_sinks`; `tests/lazy_resolve_race_test.cpp`: 92-95 of 200 processes on 0f48463). It is now thread-local.

- `SmashLazyResolve_global_buggy.cfg`: NoSpuriousFail violated (8 states).
- `SmashLazyResolve_perthread_fixed.cfg`: no error (9 states).
- `SmashLazyResolve.lean`: `reachable_safe` (per-thread guard: no top-level call fails, any interleaving of the two threads) and `buggy_fails` (global guard: a failure is reachable); axioms: propext.

## Turning uffd mode on under running app threads (SmashUffdPublish)

`CompressorThread::uffdInit` registers the arena with smash's userfaultfd, publishes the fd (`vm::g_uffd_fd`), then zero-fills the MISSING pages committed so far: in a registered range a MISSING page fails every kernel-mode access with EFAULT. It runs in libsmash's constructor, and app threads can already be running then (ld.so runs the executable's DT_NEEDED libraries' constructors before an LD_PRELOADed library's; one that starts a thread, as OpenBLAS does, allocates during uffdInit: 50 of 50 runs). Actors: uffdInit (then a tick that registers an external page and zero-fills its holes), a fresh commit (`ensureCommitted`), a drop (`decommitPages` + `uffdZeroFill`), the madvise wrapper on a tracked external page, and the kernel's lazy reclaim of a MADV_FREE'd page. `SB = TRUE` models store buffering (x86-TSO and arm64): a thread's stores to the fd, the bump pointer and a dropped PTE can become visible after its own later loads; a fence, a lock acquire and a lock release drain them. Invariant `NoStrayMissing`: once everything is done, no registered page is MISSING or lazily freed.

| cfg | MadvFix | PubLock | Fences | SB | TLC (`-deadlock`) |
|---|---|---|---|---|---|
| `_master_buggy` | no | no | no | yes | NoStrayMissing violated (19-state trace) |
| `_master_sc_buggy` | no | no | no | no | violated (17-state trace): MADV_FREE before the publication, region registered, page reclaimed |
| `_madvfix_sc_fixed` | yes | no | no | no | no error (1984 states): master's commit and drop paths are correct when the accesses interleave |
| `_madvfix_sb_buggy` | yes | no | no | yes | violated (19-state trace): commit or drop misses under store buffering |
| `_nolock_sb_buggy` | yes | no | yes | yes | violated (20-state trace): fences alone leave the commit's bump store vs its fd load |
| `_nofence_sb_buggy` | yes | yes | no | yes | violated (20-state trace): the lock alone leaves the drop |
| `_fixed` | yes | yes | yes | yes | no error (2008 states, depth 21) |

Every row: `bash model/run_all.sh` (TLC 4 workers, cloudnew). Violated runs stop at the first counterexample; the trace is TLC's shortest.

`SmashUffdPublish.lean` (sequential consistency, which the fences and `commit_lock_` provide for these accesses): any index type of pages, each a commit, a drop or an external page, and any interleaving. `reachable_safe`: with the fix, every reachable state in which all actors are done has every registered page mapped. `master_violates`: the master madvise wrapper reaches a final state with a registered page MISSING. Axioms: propext only.

Regression test: `tests/uffd_publish_race_test.cpp` (`test_uffd_publish_race_madvise{,_large_only}`): 16 of 16 pages EFAULT on master, all pass with the fix.

## The syscall guard's touch of freed pages (SmashGuardEmpty)

Before a syscall the guard (src/sysguard) pins every smash page of the ranges it derives from the call's description and write-touches each page its `settled` hook does not call settled (an atomic OR of 0), so a reclaimed page is restored in user mode before the kernel gets to it. The ranges over-approximate: `write()` has 30 merged variant descriptions and the guard applies them all, so the 28-byte ALSA sequencer event in one of them reads a length (bytes 16..19) and a pointer (20..27) out of ordinary write() data. `settled` was "state = ACTIVE", so freed (EMPTY) pages in such a range were touched, and each touch turned the zero page into a private frame that the allocator believes it released (it decommitted the page) and that the compressor never visits (it skips EMPTY pages). On clangd this was the run-to-run `data_empty` (0.6-2.6 GB). Fix: `settled` = ACTIVE or EMPTY (src/smash_heap.h).

Actors: the guard (pin with settle, check, touch, then the kernel accesses the caller's own page b, then unpin; both page orders), another thread that allocates, writes and frees page f (which the guard's range covers by over-reach), the allocator's decommit of a freed page, and the compressor (any unpinned ACTIVE page). f starts decommitted, freed while compressed (still inaccessible), freed with its frame, or in use; b starts accessible or compressed. Invariants: `KernelSafe` (the kernel never meets an inaccessible page of the caller's buffer), `NoHiddenFrame` (no frame on a page the allocator believes released), `HiddenOnlyAfterSettleFail`.

| cfg | settled | settle may fail | TLC (deadlock checking on, local, 4 workers) |
|---|---|---|---|
| `_master_buggy` | ACTIVE | no | NoHiddenFrame violated (6-state trace: pins, check, touch of decommitted f) |
| `_fixed` | ACTIVE or EMPTY | no | no error (198 distinct states, depth 14) |
| `_settlefail_fixed` | ACTIVE or EMPTY | yes | no error (810 distinct states, depth 16) for KernelSafe and HiddenOnlyAfterSettleFail |
| `_notouch_buggy` | always | yes | KernelSafe violated (10-state trace): a page whose settle failed stays compressed |

What the fix leaves: with settle failures (VMA cap), a page that is COMPRESSED when checked, then freed and decommitted before the touch, still gets a frame (`NoHiddenFrame` fails for `_settlefail_fixed`; 8-state trace: check, free, decommit, touch). One page per occurrence, and it needs a failed settle; closing it would mean touching under the page lock with a re-check of the state, inside src/sysguard.

`SmashGuardEmpty.lean`: any index type of pages, any guard page list, any interleaving of other threads, allocator and compressor steps. `reachable_safe`: with the fix and settles that do not fail, every reachable state has no hidden frame and the kernel never met an inaccessible caller page. `master_hidden_frame`: the master hook reaches a hidden frame (one free decommitted page: pin, check, touch). Axioms: propext only.

Not modeled: a caller page that is ACTIVE but inaccessible (a recycled uffd page never touched since); the touch decision for it is ACTIVE = settled both before and after this fix.

Regression test: `tests/guard_empty_touch_test.cpp` (`test_guard_empty_touch{,_large_only,_classic}`): master makes 16384 of 16384 freed pages resident (+64 MiB RSS) in all three; the fix none.

## Which syscall variants apply to an fd (SmashFdClass)

syzkaller describes `write()` 31 ways; 28 are device-specific (ALSA sequencer, RDMA uverbs, uhid, vhost-net) and read pointers out of the data being written. The guard merged them all and applied them to every fd, so an ordinary `write()` whose data held a pointer-shaped word pinned and restored the range that word named (clangd: 1.4M pages per run). Now each variant applies only to fds whose fstat file type (and, for a socket, SO_DOMAIN) its fd kind can have (tools/sysguard/gen_table.py derives the kind's signature from its constructors). The guard classifies the fd at the call, lazily: only when a conditional variant would pin a smash page nothing else pinned.

Actors: one fd number bound to a file, a device or nothing; the app rebinds it through smash's wrappers (seen) or through calls smash does not interpose (glibc's `__close` / `__open` inside fclose / fopen: unseen); one write() through the guard (start, decide, the kernel's fd lookup and access). Invariants: `NoUnderPin` (the kernel never acts on a device without the device variant), `NoGarbagePin` (a plain file never gets it).

| cfg | Mode | another thread rebinds during the call | TLC (local, 4 workers, deadlock checking on) |
|---|---|---|---|
| `_merged_buggy` | master: every variant on every fd | no | NoGarbagePin violated (4-state trace) |
| `_cache_buggy` | per-fd cache, invalidated by seen close / open | no | NoUnderPin violated (8 states: write to a file caches "file", unseen rebinding to a device, write) |
| `_percall_fixed` | fstat at every call (the fix) | no | no error (12 distinct states) |
| `_percall_race_buggy` | fstat at every call | yes | NoUnderPin violated (5 states: rebinding between the guard's fstat and the kernel's fd lookup) |

The last row is the one way left to under-pin: the program closes and reopens, or dup2s onto, the number another of its threads is writing to at that moment, so that write lands on an object the writer did not name. That is why there is no per-fd cache: glibc's own close and open are not interposed, so no cache invalidation can be complete.

`SmashFdClass.lean`: `percall_safe` (every reachable state of the fix, no rebinding during a call: never under-pins, never applies the device variant to a file; an inductive invariant checked over all 216 states by `decide`), and the three counterexamples `merged_garbage`, `cache_underpin`, `percall_race_underpin` as explicit traces. Axioms: propext only.

## How the guard touches a page whose settle failed (SmashGuardTouch)

Closes the window SmashGuardEmpty left (`_settlefail_fixed`): a pinned page whose settle failed (VMA cap) is checked unsettled, then freed and decommitted, then write-touched, and the zero page becomes a private frame the allocator believes released. The guard now reads the page first (src/sysguard/sysguard.cpp, `Guard::pinPage`): an inaccessible page (PROT_NONE or uffd MISSING) faults and smash's handler restores it (COMPRESSED: plain RW, ACTIVE) or declines it (EMPTY); a decommitted page reads the zero page and gets no frame. It then checks again and write-touches only a page that is still unsettled, which is a PROT_READ page (MONITOR: ACTIVE_MONITORING or COMPRESSED_SHADOW) whose settle failed: a read does not fault on it.

**The residual window, closed.** After the second check, the guard no longer writes a page that is still unsettled. `Hooks::resettle` (`CompressorThread::resettlePinnedPage`) decides and settles in one step under the page lock: it leaves a page that is EMPTY by then (freed meanwhile) alone, and settles any other (mprotect RW / restore); nothing is written. The free path's release hook takes the same lock for every non-ACTIVE page, so the page is either freed or not for the whole step. A settle that fails again is retried with a yield, as the fault handler retried the old write (it re-faulted until mprotect succeeded).

**What the window cost** (before the fix; from the code):
- One private, zero-filled 4 KiB frame per occurrence, on a page that is EMPTY and believed decommitted. It counts in RSS (`data_empty`) until the allocator hands the page out again; the compressor skips EMPTY pages.
- Only where decommit leaves the page writable or zero-paged:
  - VmRegion's decommit (`commitPages`, i.e. PROT_RW, then `MADV_DONTNEED`);
  - a slab span in uffd mode (`MADV_DONTNEED`, then the MISSING fault is zero-paged).
  A slab span in classic mode keeps PROT_READ: the write faults, the handler declines the EMPTY page, and nothing changes.
- Nothing worse:
  - **No EFAULT.** The page is free, so no correct syscall makes the kernel access it; the caller's own buffer cannot be freed during the call.
  - **No lost store.** The touch is an atomic OR of 0. A page handed to another thread meanwhile keeps every store.
  - **No stale data.** The frame is a copy of the zero page, and that page reads zero after decommit anyway.
  - **No stale state.** The page stays EMPTY; the handler declines EMPTY.
- It needs three things together: a settle that failed (`vm.max_map_count`) on a PROT_READ page, that page lying in an over-approximated range, and a free plus decommit between the guard's second check and its write (adjacent steps in `Guard::pinPage`).

The model extends SmashGuardEmpty with the PROT_READ state, separate read / write accessibility, and both decommit paths (VmRegion: PROT_RW and `MADV_DONTNEED`; a slab span: `MADV_DONTNEED` only). `settled` is ACTIVE or EMPTY (#189); the kernel WRITES the caller's page b.

| cfg | Mode | PROT_READ pages | TLC (local, 4 workers, deadlock checking on) |
|---|---|---|---|
| `_checkwrite_buggy` | #189: check, write | no | NoHiddenFrame violated (8 states: settle fails on compressed f, check, free, decommit, write) |
| `_readfirst_fixed` | #190: read, check, write | no | no error (1084 distinct states) for KernelSafe and NoHiddenFrame |
| `_readfirst_monitor_fixed` | #190 | yes | no error (4044 distinct states) for KernelSafe and HiddenOnlyAfterReadOnlySettleFail |
| `_readfirst_monitor_residual_buggy` | #190 | yes | NoHiddenFrame violated (10 states: settle fails on PROT_READ f, read, check, free, decommit, write) |
| `_resettle_fixed` | the fix: read, check, settle under the lock | yes | no error (3996 distinct states) for KernelSafe and NoHiddenFrame |
| `_readonly_buggy` | read only | yes | KernelSafe violated (10 states): a PROT_READ buffer page whose settle failed must be made writable |

`SmashGuardTouch.lean` models one page: the guard's whole protocol in each mode, plus any interleaving of allocation, owner writes (faulting back), free, both decommits, and compression or a PROT_READ arm while the page is unpinned.
- `resettle_safe`: the fix, with PROT_READ pages and settle failures, never leaves a hidden frame. The inductive invariant is checked over all 1408 states by case split and `decide`.
- `readfirst_safe`: #190 without PROT_READ pages, the same.
- `readfirst_monitor_hidden_frame`: #190 with PROT_READ pages reaches a hidden frame (explicit trace).
- `checkwrite_hidden_frame`: #189's order reaches one.
- Axioms: `propext` only. Checked with `~/.elan/bin/lean`, Lean 4.36.

Regression test: `tests/guard_settle_retry_test.cpp`, `test_guard_settle_retry_{window,own_buffer}{,_large_only,_classic}`. The window is made deterministic with libsmash_testhooks:
- `smash_test_arm_readonly` arms the page PROT_READ;
- `smash_test_fail_resident(1)` fails the guard's settle;
- the `guard_window_cb` hook in the `settled` hook frees the 64 MiB block right after the guard's second check and waits until the page is decommitted.

| test | master (a371dab5) + the test hooks only | the fix |
|---|---|---|
| `window` (full, large-only, classic) | FAIL: private frame 1 | PASS: 0 |
| `own_buffer` (the caller's own PROT_READ page, settle failing; `read` from `/dev/zero` into it) | PASS | PASS (no EFAULT) |
| `window_write_touch` (`SMASH_SYSGUARD_RESETTLE=0`, the old write; must find the frame) | n/a | PASS (frame 1) |

## Fresh malloc blocks the kernel writes (SmashAllocSettle)

The JVM's "pthread_getattr_np failed with error = 14" (EFAULT). glibc's `pthread_getattr_np` calls `realloc(NULL, 32)` for a cpuset buffer and fills it with an internal `sched_getaffinity`: the block's first write comes from the kernel, not from user mode, so the fault handler never sees it. malloc could return a block on a page that was not plain RW:
- **Thread cache.** The lean malloc (`SmashFastRedirect::malloc`, smash_heap.cpp) pops a cached slot with no check. A slot that sat in the cache while its page cooled and compressed comes back on a PROT_NONE / uffd-MISSING page.
- **Refill fallback.** `Slab::allocateBatch` (core/slab.h) takes `Span::consumeFallback` slots (core/span.h) on a COOLING or COMPRESSED page when the span has no warm slot. TAP's sparse-page exception does this on purpose.

Both paths are reachable from every small-object entry point (malloc, realloc, calloc's malloc, posix_memalign, aligned_alloc, memalign, operator new). Large blocks are not affected: a cached large block is EMPTY and recommitted on reuse (measured: 0 of 6).

**The fix** has two halves. Neither adds an instruction to the lean malloc or free.
- **Refill settle.** Once the compressor has ticked, `ThreadCache::refill` calls `settleRefillBatch` (smash_heap.cpp), which calls `settleAllocPage` (compressor_thread.h) for each page of the batch:
  1. Store the page's alloc hold (`kAllocHoldTicks` = 3).
  2. Write-touch one byte of the block in user mode: an atomic OR of 0, seq_cst, which is also the fence. A fault restores the page.
  3. Load the page state:
     - not ACTIVE: settle the page under its lock (`settlePinnedLocked`), then loop;
     - ACTIVE, but the hold was used more than once meanwhile: loop;
     - otherwise: return.
- **Stale lanes.** Every tick, after Phase 1 and the futex-waiter scan, the coordinator walks every thread cache (`ThreadCache::markCachedLanes`, over a registry of the caches).
  - A non-empty lane without the stale bit gets the bit (`kStaleBit`, an atomic OR into the lane count). Its slots' pages are held for this tick and restored if they are not ACTIVE (`holdCachedRange`; tryLock; a busy page waits a tick).
  - A lane still stale a tick later is left alone, so its pages can be compressed.
  - The bit makes the count ≥ the lane depth, so the owner's next lean malloc or free on that lane fails its usual compare. The slow path (`refill` / `drain`) then settles every slot of the lane (`settleStaleLane`), clears the bit, and goes on.
  - An idle thread's cache therefore does not keep its pages resident: they go cold, and the thread settles them when it comes back.
  - A first version held cached slots' pages every tick, so they never compressed. Two macOS tests that wait for a malloc'd object to go cold failed with it: `test_sysguard_spawn_file_actions`, `test_kernel_write_mach_rcv_aux`.

A held page is skipped by every transition that makes an ACTIVE page inaccessible:
- `compressPage`, and with it the shadow and Phase B;
- `armReadCheck`;
- `escalateToDeepMonitoring`;
- the Phase 3 PROT_READ arm.

`compressPage`, `armReadCheck` and `flushPhase3Run` re-check the hold after their CAS, behind a seq_cst fence, and back off (Dekker). Phase 1 uses up one tick of the hold and restarts the cold streak. `SMASH_ALLOC_SETTLE=0` turns both halves off (negative control).

`SmashAllocSettle.tla` models one page, one application thread and the compressor's tick.
- Compressor: Phase 1, the scan (marks the lane stale; holds for `ScanHold` ticks), Phase 2 (CAS, re-check, protect), and Phase 3 (claim, re-check, protect).
- Application: the refill settle loop; a lean free into the cache, only while the TAP tag is warm; the lean pop, as a load and a later store of the lane count, which drops a bit set in between (`Straddle` bounds the Phase 1 passes in between); the stale pop (settle loop first); and the kernel write.
- `Window` bounds when the kernel write may come: 0 means before the next Phase 1 pass (pthread_getattr_np: microseconds), 1 means up to a full tick later.

TLC (run with `-deadlock`, bounded by `MaxTicks` = 5; local, 8 workers):

| cfg | Config | NoKernelEfault |
|---|---|---|
| `_master_buggy` | no settle, no hold, no scan | violated (3 states: a refill on a compressed page, then the kernel write) |
| `_touchonly_buggy` | user-mode touch only, floor 1 | violated (9 states: touched, recompressed, written) |
| `_nodekker_buggy` | no re-check after the CAS | violated (11 states: Phase 2 picks the page, the settle returns, the CAS lands) |
| `_noscan_buggy` | refill settle only | violated (20 states: a cached slot's page compresses, then the pop) |
| `_hold2_phase3_buggy` | 2-tick hold, Phase 3 | violated (16 states: one Phase 1 pass between the store and the return, a second before the write, then the Phase 3 arm) |
| `_fixed` | the fix, floor 4 / close 2, window 1 | holds (9307 distinct states) |
| `_floor2_window0_fixed` | the fix, floor 2 / close 1, window 0 | holds (8648) |
| `_phase3_refill_fixed` | the fix, Phase 3, refill path, window 1 | holds (4141) |
| `_noscanhold_fixed` | the fix without the scan's one-tick hold | holds (9548) |
| `_floor2_window1_buggy` | residual: floor 2, window 1 | violated (15 states) |
| `_floor1_window0_buggy` | residual: floor 1 (`SMASH_COLD_TIMEOUT_SEC=1`), window 0 | violated (10 states) |
| `_phase3_residual_buggy` | residual: Phase 3 with the cache path | violated (10 states) |
| `_straddle_residual_buggy` | residual: a pop preempted between its load and store of the count | violated (35 states) |

`_noscanhold_fixed` holds because TAP admits a slot into a cache only on a warm page. The lane is therefore marked before that page can reach the floor. The scan's hold and its page restore cover a slot whose page cooled while it sat in the lane. Non-TAP age orders are not covered: SmashAllocScan `_notap_buggy`, below.

**Residual windows** (cached-slot half only):
- A slot freed into a lane after the scan and popped before the next scan is not settled. It can be compressed before the kernel write only:
  - at floor ≤ close + 1 with a write a tick late (`SMASH_COLD_TIMEOUT_SEC=2`);
  - at floor 1 even with an immediate write (`SMASH_COLD_TIMEOUT_SEC=1`);
  - on a Phase 3 config (macOS; Linux without soft-dirty), where Phase 3 arms regardless of coldness.

  With the default floor 10 / close 5 the pass count alone keeps the page uncompressed for the window.
- A lean pop or free preempted between its load and its store of the lane count, for longer than the page takes to compress (seconds), drops the stale bit and can return a slot on a compressed page.
- Not modeled:
  - `SMASH_COOLING_CLOSE_TICKS` above the floor;
  - eager fill and the cgroup early floor;
  - kernel writes more than a tick after malloc returns.
- Modeled in SmashAllocScan (below): the scan step by step against the owner's loads and stores, including a slot store not yet visible to the scan (safe), and non-TAP age orders (`SMASH_AGE_ORDER` ≠ 3: violated, `_notap_buggy`).

`SmashAllocSettle.lean` proves the refill half with a compressor more permissive than the TLA+ one: Phase 2 may claim any unheld ACTIVE page, so the result holds for every cold floor.
- `fixed_no_kernel_efault`: in every reachable state of the fixed refill path (3-tick hold, Dekker re-checks), with Phase 3 on or off, no kernel write before the second Phase 1 pass after malloc returns gets EFAULT. The invariant is a Bool checked by kernel evaluation over all 2 × 7680 × 16 (Phase 3, state, action) cases.
- `master_violates`, `nodekker_violates`, `hold2_phase3_violates`: concrete traces.
- `hold3_same_schedule_blocked`: the `hold2` schedule is not possible with the 3-tick hold.
- Axioms: none. With a 2-tick hold, the evaluation fails.

**Cost** (same host, 3 interleaved runs × 4 rounds each, load 1.7–2.6):
- **Lean malloc/free pair.** 7.0 ns on master, 7.1 ns with the fix. Unchanged: the lane compare is still one compare.
- **Refill-heavy loop.** 1M `malloc(48)` then 1M `free`, so a refill every 16 mallocs and blocks never touched: 20.0 ns per pair on master, 24.2 ns with the fix, 21.2 ns with `SMASH_ALLOC_SETTLE=0`.
  - Hypothesis, not measured: most of the difference is the settle's write-touch of a block the loop never writes. An application pays that miss on its own first write anyway.
- **RSS after 20 s idle.** 1.6M small blocks, half freed, `SMASH_COLD_TIMEOUT_SEC=2`: 28.60 / 28.65 MB (uffd, master / fix) and 28.70 / 28.73 MB (classic).
- **Pages that stay resident.** Pages under the slots of a lane its owner uses every tick are held every tick, so they are not compressed. Idle lanes are not held.

Regression test: `tests/malloc_kernel_write_test.cpp` (Linux x86-64 / aarch64). It writes each fresh block first by an inline-asm `getrandom` syscall:
- `cache`: the main thread's cached slots after the heap went cold;
- `refill`: a fresh thread per allocation API at the same call site;
- `getattr`: 64 fresh threads call `pthread_getattr_np`;
- `large`.

Registered tests: `test_malloc_kernel_write{,_nouffd}`, plus `test_malloc_kernel_write_{cache,refill}{,_nouffd}_nofix_fails` (`SMASH_ALLOC_SETTLE=0`, `WILL_FAIL`).

Measured on the x86-64 test host (AMD EPYC 9R14, Amazon Linux 2023, Linux 6.12), `SMASH_COLD_TIMEOUT_SEC=1`. Each cell is "uffd / classic":

| case | master (8b7c7371) | `SMASH_ALLOC_SETTLE=0` | the fix (5 runs) |
|---|---|---|---|
| cache (lean malloc) | 128/128 / 128/128 EFAULT | 128/128 / 128/128 | 0/128 / 0/128 |
| refill, 6 APIs | 48/576 / 48/576 (all aligned_alloc) | 48/576 / 24-48/576 | 0/576 / 0/576 |
| pthread_getattr_np | 3/64 / 5/64 failed | 2/64 / 4-5/64 | 0/64 / 0/64 |
| large | 0/6 / 0/6 | 0/6 / 0/6 | 0/6 / 0/6 |

On master the `getattr` case first deadlocked inside `pthread_getattr_np`: its realloc was the thread's first arena lookup, which queries the stack base with `pthread_getattr_np` again (a separate bug, fixed on another branch). The test therefore does one malloc in each thread first.

### The scan against the owner, step by step (SmashAllocScan)

CI's ThreadSanitizer job (stress, both Linux ISAs) reported a data race on this PR: `ThreadCache::markCachedLanes` (the compressor's scan) loaded a lane's slots while the owner thread stored them with plain stores in `ThreadCache::deallocate`. The same test binary, run five times, also showed the count store in `ThreadCache::refill` racing the scan's count load. The question was whether a stale or torn read lets the scan treat a cached slot as not cached and so let its page be compressed. A later lean pop would then return the block with no settle, and the kernel's first write would get EFAULT.

`SmashAllocSettle` makes the scan one atomic step on a one-slot lane. `SmashAllocScan.tla` runs it as the code does, against the owner's individual loads and stores:
- **Scan.** Load the count (skip the lane if it is 0 or stale). OR the stale bit into the count as it is then. Load slot 0 .. n-1 and hold each slot's page.
- **Owner.** A lean pop loads the count, then stores count - 1. A lean free loads the count, stores the slot, then stores count + 1. Refill and drain also load and later store the count. A store after the OR drops the bit.
- **Lane.** One lane of depth 2 holds the slots of 2 blocks, each on its own page.
- **Slot reads.** `Read` selects what a slot load returns:
  - `"sc"`: the current value;
  - `"weak"`: the value the scan's core sees. A slot store may stay invisible until a flush or the next Phase 1 pass, so the count can be seen first (arm64, relaxed stores);
  - `"torn"`: as `"weak"`, or a value no store wrote.

**What can happen with untorn reads (a design property, not a bug):** the scan can miss a cached slot in a tick.
- It loads the count before a free completes, so the new slot is past n.
- On arm64 it sees the count but not yet the slot store.
- An owner operation that loaded the count before the OR drops the bit.

All three involve a slot freed into the lane during this tick. TAP admits such a slot only while its page tag is warm (cold < close at this tick's Phase 1), and nothing else enters a lane between two scans. So the missed page is at most close - 1 cold, and the next scan sees the slot and holds it, or the owner pops it first. Phase 2 needs cold ≥ floor, so neither this tick's Phase 2 nor the next tick's can compress it.

**What a torn read adds:** a slot that has been in the lane since an earlier tick, and is therefore colder, can be missed. One torn read plus one owner operation straddling the OR lose the hold for two ticks running. A lean pop then returns the block without a settle, and Phase 2 compresses it inside the kernel-write window (`_tornread_buggy`, 31 states; `torn_violates` in Lean).

The plain stores made such a read possible in the C++ memory model. No torn read was observed on x86-64 in 5 Release runs (about 23M slot reads each), and none was ever reported.

**The fix: every access to a lane is atomic.**
- `ThreadCache::putSlot` / `putCount` are relaxed atomic stores, used by the lean free, refill, `drainAll` and `reset`.
  - `refill` builds its batch in a local buffer and publishes it slot by slot.
  - `reset` stores the counts one by one instead of a `memset`.
- `laneCount` is an atomic load.
- The `no_sanitize("thread")` attribute on `markCachedLanes` is gone.

A relaxed load then returns a value some store wrote, so `"torn"` is excluded and `"weak"` covers every allowed outcome. On x86-64 and arm64 the stores are the same `mov` / `str` as before.

**Results:**

| cfg | Read | Straddle / Tap | NoKernelEfault |
|---|---|---|---|
| `_weak_fixed` | weak | 0 / TAP | holds (19335751 distinct states, depth 89, MaxTicks 7) |
| `_sc_fixed` | sc | 0 / TAP | holds (4728691, depth 75, MaxTicks 7) |
| `_tornread_buggy` | torn | 0 / TAP | violated (31 states) |
| `_straddle_residual_buggy` | weak | 1 / TAP | violated (22 states): the documented residual (an operation preempted across a Phase 1 pass) |
| `_notap_buggy` | weak | 0 / no TAP | violated (10 states): see below |

All runs use floor 4 / close 2, hold 3, scan hold 1, window 1. The default is floor 10 / close 5.

**`SmashAllocScan.lean`** proves the fixed configuration (untorn reads, TAP, no operation across a Phase 1 pass, floor 4 / close 2, window 1) for unbounded ticks.
- **Abstraction.** One tracked block, which can be any block. Every other block's operation appears only through the stale bit it may drop.
- **Scan reads.**
  - At the count load, if the block is in the lane with its slot store visible, the scan will read its slot this tick unless the block leaves the lane first.
  - The scan may also hold the block's page at any time during the slot loads (an over-approximation).
- **Settles** leave the page ACTIVE with a 2- or 3-tick hold, as `SmashAllocSettle.lean` proves.
- **Results.**
  - `fixed_no_kernel_efault`: an inductive invariant, checked by kernel evaluation over all 215040 × 38 (state, action) pairs.
  - `torn_violates`: the 26-step torn trace.
  - `fixed_same_schedule_blocked`: the same schedule is impossible with untorn reads.
  - Axioms: none, for all three. The check runs in 42 parts and takes 382 s with Lean 4.37.1.

**Not covered (found here).** Under `SMASH_AGE_ORDER` ≠ 3 (no TAP; experimental, not the default), the lean free puts a block in its lane whatever its page state. A block whose page was compressed while it was live can be freed into the cache and popped again before any scan, with no settle: `_notap_buggy`, 10 states, no race with the scan involved. Closing it needs a page check on the lean free, or the TAP cold tag set for compressed pages in every age order. Not done here.

**Regression test:** `tests/test_cache_scan_race.cpp` (`test_cache_scan_race`, added to CI's ThreadSanitizer job).
- 6 worker threads × 3 rounds churn small blocks: lean pops and pushes, refills, drains, stale-lane settles, and reuse of pooled caches.
- 2 threads run `markCachedLanes` in a loop next to the compressor's own scan.
- Each fresh block is written first by a `getrandom` syscall.
- It checks that every slot value read is a block address, and that no first write gets EFAULT.

On the x86-64 test host under ThreadSanitizer:
- **#201 as pushed:** 5 of 5 runs fail with a data race (the first report each time: `ThreadCache::refill`'s count store against `markCachedLanes`' count load). `test_contention` passed 5 of 5 there; its race only showed in CI.
- **With the fix:** 5 of 5 pass, with 4.6M to 5.1M slot reads and 1.8M kernel first writes each. `test_contention` also passes 5 of 5.

Release builds pass 5 of 5 both before and after the fix: 0 bad slot values and 0 EFAULT.

**Cost** (same host, 3 interleaved runs × 4 rounds, load 3.7 → 2.6, `mbench` as above):
- Lean malloc/free pair: 6.8–7.6 ns both before and after.
- Refill-heavy loop, steady rounds: 23.2–23.5 ns per pair both before and after.
