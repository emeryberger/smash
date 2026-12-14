---------------------------- MODULE SmashKeepBlob ----------------------------
(***************************************************************************)
(* Keeping a page's compressed blob after a READ refault (SMASH_KEEP_BLOB). *)
(*                                                                         *)
(* On a read refault (or a prefetch restore) handleFault / prefetchPage    *)
(* move the page's blob from compressed_[i] to a side slot kept_[i] instead *)
(* of releasing it; the page becomes ACTIVE as before. No restore path      *)
(* reads kept_[i]. When the page goes cold again, compressPage takes its    *)
(* usual snapshot (masked free slots) and, instead of running the codec,    *)
(* reuses the kept blob iff it decodes to exactly that snapshot.           *)
(*                                                                         *)
(* One page per process; contents are small integers (Vals); the codec is *)
(* the identity (a blob IS the value it decodes to). Writers:              *)
(*   AppWrite    - an application store (any thread). Write tracking       *)
(*                 (uffd-wp / soft-dirty / PROT_READ) sees it: dirty.      *)
(*   KernelWrite - read()/recv into the page, process_vm_writev,           *)
(*                 /proc/pid/mem, ptrace, MADV_DONTNEED by the app: the    *)
(*                 contents change with NO write fault smash sees.         *)
(*   Free        - the slot is freed and reused (zeroed here).             *)
(* Both kinds may also run while the page is COMPRESSING in deferred mode  *)
(* (the snapshot is taken from a writable page; Phase B verifies the frame *)
(* against the blob before dropping it). In non-deferred mode the snapshot *)
(* is taken under PROT_READ, so writers block until the page is reclaimed. *)
(* Fork copies the whole parent page state into the child (MAP_PRIVATE     *)
(* store and heap: copy-on-write, so afterwards the two evolve apart).     *)
(*                                                                         *)
(* Reuse rule (constant Reuse):                                             *)
(*   "verify" - the fix: reuse iff kept = snapshot.                         *)
(*   "dirty"  - buggy: reuse iff no TRACKED write since the refault.       *)
(*                                                                         *)
(* Safety (NoStaleRestore): a COMPRESSED page's blob always decodes to the *)
(* page's latest contents, so a refault can never restore stale data; and  *)
(* an accessible page always holds its latest contents.                    *)
(***************************************************************************)
EXTENDS Naturals

CONSTANTS Vals, Reuse, Deferred, MaxSteps

Procs == {"parent", "child"}
None == 99   \* no blob (an integer outside Vals, so TLC can compare it)

VARIABLES st,      \* proc -> "absent" | "active" | "compressing" | "compressed"
          truth,   \* proc -> the page's latest contents (what the program last stored)
          frame,   \* proc -> the physical page contents (meaningful unless compressed)
          blob,    \* proc -> compressed_[i]: a value or None
          kept,    \* proc -> kept_[i]: a value or None
          snap,    \* proc -> compressPage's snapshot
          dirty,   \* proc -> a tracked write since the last restore
          steps

vars == <<st, truth, frame, blob, kept, snap, dirty, steps>>

Init ==
    /\ st = [p \in Procs |-> IF p = "parent" THEN "active" ELSE "absent"]
    /\ truth = [p \in Procs |-> 0]
    /\ frame = [p \in Procs |-> 0]
    /\ blob = [p \in Procs |-> None]
    /\ kept = [p \in Procs |-> None]
    /\ snap = [p \in Procs |-> 0]
    /\ dirty = [p \in Procs |-> FALSE]
    /\ steps = 0

Writable(p) == st[p] = "active" \/ (st[p] = "compressing" /\ Deferred)

Tick == steps' = steps + 1

AppWrite(p, v) ==
    /\ Writable(p)
    /\ frame' = [frame EXCEPT ![p] = v] /\ truth' = [truth EXCEPT ![p] = v]
    /\ dirty' = [dirty EXCEPT ![p] = TRUE]
    /\ UNCHANGED <<st, blob, kept, snap>> /\ Tick

KernelWrite(p, v) ==
    /\ Writable(p)
    /\ frame' = [frame EXCEPT ![p] = v] /\ truth' = [truth EXCEPT ![p] = v]
    /\ UNCHANGED <<st, blob, kept, snap, dirty>> /\ Tick

\* Free + reuse of the slot: the kept blob is released (releaseCompressedPages)
\* only when the whole span is retired; a slot reuse is just a write. Model the
\* span retirement: page empty, kept released, then re-allocated zeroed.
Retire(p) ==
    /\ st[p] = "active"
    /\ kept' = [kept EXCEPT ![p] = None]
    /\ frame' = [frame EXCEPT ![p] = 0] /\ truth' = [truth EXCEPT ![p] = 0]
    /\ UNCHANGED <<st, blob, snap, dirty>> /\ Tick

\* handleFault (COMPRESSED), a read fault: restore, keep the blob aside.
ReadRefault(p) ==
    /\ st[p] = "compressed" /\ blob[p] # None
    /\ st' = [st EXCEPT ![p] = "active"]
    /\ frame' = [frame EXCEPT ![p] = blob[p]]
    /\ kept' = [kept EXCEPT ![p] = blob[p]]
    /\ blob' = [blob EXCEPT ![p] = None]
    /\ dirty' = [dirty EXCEPT ![p] = FALSE]
    /\ UNCHANGED <<truth, snap>> /\ Tick

\* A write fault (or any refault smash does not classify as a read): restore,
\* release the blob. The write itself follows as AppWrite.
WriteRefault(p) ==
    /\ st[p] = "compressed" /\ blob[p] # None
    /\ st' = [st EXCEPT ![p] = "active"]
    /\ frame' = [frame EXCEPT ![p] = blob[p]]
    /\ kept' = [kept EXCEPT ![p] = None]
    /\ blob' = [blob EXCEPT ![p] = None]
    /\ dirty' = [dirty EXCEPT ![p] = FALSE]
    /\ UNCHANGED <<truth, snap>> /\ Tick

\* prefetchPage: a neighbour restored without any access: kept like a read.
Prefetch(p) == ReadRefault(p)

\* compressPage, part 1: claim the page (ACTIVE -> COMPRESSING) and snapshot.
Snapshot(p) ==
    /\ st[p] = "active"
    /\ st' = [st EXCEPT ![p] = "compressing"]
    /\ snap' = [snap EXCEPT ![p] = frame[p]]
    /\ UNCHANGED <<truth, frame, blob, kept, dirty>> /\ Tick

\* The blob compressPage installs: the kept one if the reuse rule allows,
\* else a fresh encoding of the snapshot.
NewBlob(p) ==
    IF kept[p] # None /\ ( (Reuse = "verify" /\ kept[p] = snap[p])
                        \/ (Reuse = "dirty" /\ ~dirty[p]) )
    THEN kept[p] ELSE snap[p]

\* compressPage, part 2, non-deferred: install the blob and reclaim.
FinishDirect(p) ==
    /\ ~Deferred /\ st[p] = "compressing"
    /\ blob' = [blob EXCEPT ![p] = NewBlob(p)]
    /\ st' = [st EXCEPT ![p] = "compressed"]
    /\ kept' = [kept EXCEPT ![p] = None]
    /\ UNCHANGED <<truth, frame, snap, dirty>> /\ Tick

\* Deferred mode: COMPRESSED_SHADOW then Phase B: the frame is taken away
\* (UFFDIO_MOVE / PROT_NONE), compared with the blob, and dropped only if it
\* matches; otherwise the shadow is discarded and the page stays ACTIVE.
FinishDeferred(p) ==
    /\ Deferred /\ st[p] = "compressing"
    /\ kept' = [kept EXCEPT ![p] = None]
    /\ IF NewBlob(p) = frame[p]
       THEN /\ blob' = [blob EXCEPT ![p] = NewBlob(p)]
            /\ st' = [st EXCEPT ![p] = "compressed"]
       ELSE /\ blob' = [blob EXCEPT ![p] = None]
            /\ st' = [st EXCEPT ![p] = "active"]
    /\ UNCHANGED <<truth, frame, snap, dirty>> /\ Tick

\* compressPage's abort paths (ROI / ratio gate / state changed): back to
\* ACTIVE, nothing installed, kept untouched.
Abort(p) ==
    /\ st[p] = "compressing"
    /\ st' = [st EXCEPT ![p] = "active"]
    /\ UNCHANGED <<truth, frame, blob, kept, snap, dirty>> /\ Tick

\* fork(): the child gets a copy of everything (the compressor quiesces first,
\* so the parent is not mid-compress).
Fork ==
    /\ st["child"] = "absent" /\ st["parent"] # "compressing"
    /\ st' = [st EXCEPT !["child"] = st["parent"]]
    /\ truth' = [truth EXCEPT !["child"] = truth["parent"]]
    /\ frame' = [frame EXCEPT !["child"] = frame["parent"]]
    /\ blob' = [blob EXCEPT !["child"] = blob["parent"]]
    /\ kept' = [kept EXCEPT !["child"] = kept["parent"]]
    /\ snap' = [snap EXCEPT !["child"] = snap["parent"]]
    /\ dirty' = [dirty EXCEPT !["child"] = dirty["parent"]]
    /\ Tick

Next ==
    /\ steps < MaxSteps
    /\ \/ Fork
       \/ \E p \in Procs, v \in Vals : AppWrite(p, v) \/ KernelWrite(p, v)
       \/ \E p \in Procs : \/ Retire(p) \/ ReadRefault(p) \/ WriteRefault(p)
                           \/ Prefetch(p) \/ Snapshot(p) \/ FinishDirect(p)
                           \/ FinishDeferred(p) \/ Abort(p)

Spec == Init /\ [][Next]_vars

TypeOK ==
    /\ \A p \in Procs : st[p] \in {"absent", "active", "compressing", "compressed"}
    /\ \A p \in Procs : blob[p] \in Vals \cup {None} /\ kept[p] \in Vals \cup {None}

\* The page's contents as the program would read them: the frame if
\* accessible, the decoded blob after a refault.
NoStaleRestore ==
    \A p \in Procs :
        /\ (st[p] = "compressed" => blob[p] = truth[p])
        /\ (st[p] \in {"active", "compressing"} => frame[p] = truth[p])
=============================================================================
