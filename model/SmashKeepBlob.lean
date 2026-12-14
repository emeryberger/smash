/-
  SmashKeepBlob.lean — companion to SmashKeepBlob.tla, unbounded.

  SMASH_KEEP_BLOB: a read refault (or a prefetch restore) moves the page's
  blob to a side slot `kept` instead of releasing it. No restore path reads
  `kept`. When the page goes cold again compressPage snapshots it and reuses
  the kept blob instead of running the codec iff it decodes to exactly the
  snapshot (`verify`). The buggy alternative (`dirty`) trusts write tracking:
  reuse iff no tracked write happened since the refault.

  * Contents: Nat; the codec is the identity (a blob is the value it decodes
    to). Any number of steps, any interleaving, any values.
  * Writers: tracked application writes (any thread) and untracked writes
    (read()/recv into the page, process_vm_writev, /proc/pid/mem, ptrace,
    MADV_DONTNEED): both change the contents; only the first sets `dirty`.
    In deferred mode both may also run while the page is COMPRESSING; Phase B
    then compares the frame with the blob before dropping it. Non-deferred:
    the snapshot is taken under PROT_READ, writers block until reclaim.
  * fork(): the child starts as a copy of the parent's page state (both the
    heap and the store are private copy-on-write mappings) and the two evolve
    independently: `Sys` is the parent plus an optional child.

  `reachable_safe`: with `verify`, in every reachable system state, for
  each process, a COMPRESSED page's blob decodes to the page's latest
  contents and an accessible page holds them: a refault never restores stale
  data.
  `dirty_stale_restore`: with `dirty`, non-deferred: compress, read refault,
  untracked write, compress: the page is COMPRESSED with a stale blob.
-/
namespace SmashKeepBlob

inductive St where | active | compressing | compressed
  deriving DecidableEq, Repr
inductive Rule where | verify | dirty
  deriving DecidableEq, Repr

structure P where
  st    : St
  truth : Nat          -- the latest contents the program stored
  frame : Nat          -- the physical page (meaningful unless compressed)
  blob  : Option Nat   -- compressed_[i]
  kept  : Option Nat   -- kept_[i]
  snap  : Nat          -- compressPage's snapshot
  dirty : Bool         -- a tracked write since the last restore

/-- The kept blob if it decodes to the snapshot, else a fresh encoding. -/
def verifyPick : Option Nat → Nat → Nat
  | some k, n => if k = n then k else n
  | none, n => n

/-- The kept blob if no tracked write was seen, else a fresh encoding. -/
def dirtyPick (o : Option Nat) (dirty : Bool) (n : Nat) : Nat :=
  match o with
  | some k => cond dirty n k
  | none => n

/-- The blob compressPage installs. -/
def newBlob (r : Rule) (s : P) : Nat :=
  match r with
  | .verify => verifyPick s.kept s.snap
  | .dirty => dirtyPick s.kept s.dirty s.snap

def writable (d : Bool) (s : P) : Prop :=
  s.st = .active ∨ (s.st = .compressing ∧ d = true)

inductive Step (d : Bool) (r : Rule) : P → P → Prop where
  | appWrite (s : P) (v : Nat) (h : writable d s) :
      Step d r s { s with frame := v, truth := v, dirty := true }
  | kernelWrite (s : P) (v : Nat) (h : writable d s) :
      Step d r s { s with frame := v, truth := v }
  | retire (s : P) (h : s.st = .active) :
      Step d r s { s with kept := none, frame := 0, truth := 0 }
  | readRefault (s : P) (b : Nat) (h : s.st = .compressed) (hb : s.blob = some b) :
      Step d r s { s with st := .active, frame := b, kept := some b, blob := none, dirty := false }
  | writeRefault (s : P) (b : Nat) (h : s.st = .compressed) (hb : s.blob = some b) :
      Step d r s { s with st := .active, frame := b, kept := none, blob := none, dirty := false }
  | snapshot (s : P) (h : s.st = .active) :
      Step d r s { s with st := .compressing, snap := s.frame }
  | finishDirect (s : P) (hd : d = false) (h : s.st = .compressing) :
      Step d r s { s with blob := some (newBlob r s), st := .compressed, kept := none }
  | finishDeferredOk (s : P) (hd : d = true) (h : s.st = .compressing)
      (hm : newBlob r s = s.frame) :
      Step d r s { s with blob := some (newBlob r s), st := .compressed, kept := none }
  | finishDeferredDiscard (s : P) (hd : d = true) (h : s.st = .compressing)
      (hm : newBlob r s ≠ s.frame) :
      Step d r s { s with blob := none, st := .active, kept := none }
  | abort (s : P) (h : s.st = .compressing) :
      Step d r s { s with st := .active }

/-- Per-process safety plus what compressPage relies on mid-compress. -/
def Inv (d : Bool) (s : P) : Prop :=
  (s.st = .compressed → s.blob = some s.truth) ∧
  (s.st = .active → s.frame = s.truth) ∧
  (s.st = .compressing → s.frame = s.truth ∧ (d = false → s.snap = s.truth))

/-- The verify rule always installs a blob that decodes to the snapshot. -/
theorem verifyPick_eq (o : Option Nat) (n : Nat) : verifyPick o n = n := by
  cases o with
  | none => rfl
  | some k =>
    show (if k = n then k else n) = n
    split
    · next h => exact h
    · rfl

theorem newBlob_verify (s : P) : newBlob .verify s = s.snap :=
  verifyPick_eq s.kept s.snap

theorem step_preserves (d : Bool) (s s' : P) (hi : Inv d s) (hs : Step d .verify s s') :
    Inv d s' := by
  obtain ⟨hc, ha, hg⟩ := hi
  cases hs with
  | appWrite v hw =>
    refine ⟨fun h => ?_, fun _ => rfl, fun h => ⟨rfl, fun hd => ?_⟩⟩
    · cases hw with
      | inl h' => exact absurd (h'.symm.trans h) (by intro e; cases e)
      | inr h' => exact absurd (h'.1.symm.trans h) (by intro e; cases e)
    · cases hw with
      | inl h' => exact absurd (h'.symm.trans h) (by intro e; cases e)
      | inr h' => rw [h'.2] at hd; cases hd
  | kernelWrite v hw =>
    refine ⟨fun h => ?_, fun _ => rfl, fun h => ⟨rfl, fun hd => ?_⟩⟩
    · cases hw with
      | inl h' => exact absurd (h'.symm.trans h) (by intro e; cases e)
      | inr h' => exact absurd (h'.1.symm.trans h) (by intro e; cases e)
    · cases hw with
      | inl h' => exact absurd (h'.symm.trans h) (by intro e; cases e)
      | inr h' => rw [h'.2] at hd; cases hd
  | retire h =>
    refine ⟨fun h2 => ?_, fun _ => rfl, fun h2 => ?_⟩
    · exact absurd (h.symm.trans h2) (by intro e; cases e)
    · exact absurd (h.symm.trans h2) (by intro e; cases e)
  | readRefault b h hb =>
    refine ⟨(fun h2 => by cases h2), fun _ => ?_, (fun h2 => by cases h2)⟩
    show b = s.truth
    have := hc h
    rw [hb] at this
    exact Option.some.inj this
  | writeRefault b h hb =>
    refine ⟨(fun h2 => by cases h2), fun _ => ?_, (fun h2 => by cases h2)⟩
    show b = s.truth
    have := hc h
    rw [hb] at this
    exact Option.some.inj this
  | snapshot h =>
    refine ⟨(fun h2 => by cases h2), (fun h2 => by cases h2), fun _ => ⟨ha h, fun _ => ha h⟩⟩
  | finishDirect hd h =>
    refine ⟨fun _ => ?_, (fun h2 => by cases h2), (fun h2 => by cases h2)⟩
    show some (newBlob .verify s) = some s.truth
    rw [newBlob_verify]
    exact congrArg some ((hg h).2 hd)
  | finishDeferredOk hd h hm =>
    refine ⟨fun _ => ?_, (fun h2 => by cases h2), (fun h2 => by cases h2)⟩
    show some (newBlob .verify s) = some s.truth
    rw [hm]
    exact congrArg some (hg h).1
  | finishDeferredDiscard hd h hm =>
    exact ⟨(fun h2 => by cases h2), fun _ => (hg h).1, (fun h2 => by cases h2)⟩
  | abort h =>
    exact ⟨(fun h2 => by cases h2), fun _ => (hg h).1, (fun h2 => by cases h2)⟩

/-- Parent plus an optional fork child. -/
structure Sys where
  parent : P
  child  : Option P

def init : P :=
  { st := .active, truth := 0, frame := 0, blob := none, kept := none, snap := 0, dirty := false }

inductive SysStep (d : Bool) (r : Rule) : Sys → Sys → Prop where
  | parent (S : Sys) (p' : P) (h : Step d r S.parent p') :
      SysStep d r S { S with parent := p' }
  | child (S : Sys) (c c' : P) (hc : S.child = some c) (h : Step d r c c') :
      SysStep d r S { S with child := some c' }
  -- fork(): the compressor is quiesced, so the parent is not mid-compress.
  | fork (S : Sys) (hn : S.child = none) (hq : S.parent.st ≠ .compressing) :
      SysStep d r S { S with child := some S.parent }

inductive Reachable (d : Bool) (r : Rule) : Sys → Prop where
  | init : Reachable d r { parent := init, child := none }
  | step (S S' : Sys) (h : Reachable d r S) (hs : SysStep d r S S') : Reachable d r S'

def SysInv (d : Bool) (S : Sys) : Prop :=
  Inv d S.parent ∧ ∀ c, S.child = some c → Inv d c

theorem init_inv (d : Bool) : Inv d init :=
  ⟨(fun h => by cases h), fun _ => rfl, (fun h => by cases h)⟩

theorem reachable_safe (d : Bool) (S : Sys) (h : Reachable d .verify S) : SysInv d S := by
  induction h with
  | init => exact ⟨init_inv d, (fun c hc => by cases hc)⟩
  | step S S' _ hs ih =>
    obtain ⟨hp, hch⟩ := ih
    cases hs with
    | parent p' h => exact ⟨step_preserves d _ _ hp h, hch⟩
    | child c c' hc h =>
      refine ⟨hp, fun c2 hc2 => ?_⟩
      have e : c' = c2 := Option.some.inj hc2
      rw [← e]
      exact step_preserves d _ _ (hch c hc) h
    | fork hn hq =>
      refine ⟨hp, fun c2 hc2 => ?_⟩
      have e : S.parent = c2 := Option.some.inj hc2
      rw [← e]
      exact hp

/-! The buggy rule: one concrete reachable state that violates the invariant. -/

def s1 : P := { init with st := .compressing, snap := 0 }
def s2 : P := { s1 with blob := some 0, st := .compressed, kept := none }
def s3 : P := { s2 with st := .active, frame := 0, kept := some 0, blob := none, dirty := false }
def s4 : P := { s3 with frame := 1, truth := 1 }          -- read() into the page: no fault
def s5 : P := { s4 with st := .compressing, snap := s4.frame }
def s6 : P := { s5 with blob := some (newBlob .dirty s5), st := .compressed, kept := none }

theorem dirty_stale_restore :
    Reachable false .dirty { parent := s6, child := none } ∧ ¬ Inv false s6 := by
  refine ⟨?_, ?_⟩
  · have r1 : Reachable false .dirty { parent := s1, child := none } :=
      Reachable.step _ _ Reachable.init (SysStep.parent _ s1 (Step.snapshot init rfl))
    have r2 : Reachable false .dirty { parent := s2, child := none } :=
      Reachable.step _ _ r1 (SysStep.parent _ s2 (Step.finishDirect s1 rfl rfl))
    have r3 : Reachable false .dirty { parent := s3, child := none } :=
      Reachable.step _ _ r2 (SysStep.parent _ s3 (Step.readRefault s2 0 rfl rfl))
    have r4 : Reachable false .dirty { parent := s4, child := none } :=
      Reachable.step _ _ r3 (SysStep.parent _ s4 (Step.kernelWrite s3 1 (Or.inl rfl)))
    have r5 : Reachable false .dirty { parent := s5, child := none } :=
      Reachable.step _ _ r4 (SysStep.parent _ s5 (Step.snapshot s4 rfl))
    exact Reachable.step _ _ r5 (SysStep.parent _ s6 (Step.finishDirect s5 rfl rfl))
  · intro ⟨hc, _, _⟩
    have h := hc rfl
    -- s6.blob = some 0 (the kept, stale blob) but s6.truth = 1
    have e : (some 0 : Option Nat) = some 1 := h
    cases e

end SmashKeepBlob

#print axioms SmashKeepBlob.reachable_safe
#print axioms SmashKeepBlob.dirty_stale_restore
