import Lean

/- A small, self-contained compiler oracle. These declarations test elaboration
   of receiver expressions without importing or imitating Mathlib tactics. -/
structure Box where
  val : Nat
def Box.showValue (x : Box) := x.val

structure Data (P : Type) where
  count : Nat
structure Other where
  count : Nat

theorem Data.primeRemainder_le {P} (D : Data P) : D.count ≤ D.count := Nat.le_refl _
theorem Data.exists_family_covolumeSq_le {P} (D : Data P) : ∃ n : Nat, D.count = n :=
  ⟨D.count, rfl⟩
theorem Other.primeRemainder_le (D : Other) : D.count ≤ D.count := Nat.le_refl _

theorem bound {P} (D : Data P) : D.count ≤ D.count := D.primeRemainder_le
theorem different (D : Other) : D.count ≤ D.count := D.primeRemainder_le
theorem family {P} {D : Data P} : ∃ n : Nat, D.count = n :=
  D.exists_family_covolumeSq_le.elim fun n h => ⟨n, h⟩

section
variable {P : Type} (D : Data P)
def readCount := D.count
def readOther (D : Other) := D.count
end

-- Without the implicit binder, G would refer to the global definition.
def G := Nat
def keepLocal {G} (v : G) : G := v
def keepGlobal (v : G) : G := v
def localValue (v : Nat) : Nat := by
  let x : Box := ⟨v⟩
  exact x.showValue

-- Projection evidence includes both the theorem and the field on its result.
theorem existsZero : True ↔ ∃ n : Nat, n = 0 := ⟨fun _ => ⟨0, rfl⟩, fun _ => trivial⟩
theorem useForward : ∃ n : Nat, n = 0 := existsZero.mp trivial
theorem useReverse : True := existsZero.mpr ⟨0, rfl⟩
theorem applyIff (P : Prop) : P ↔ P := Iff.rfl
theorem useApplied (P : Prop) (h : P) : P := (applyIff P).mp h
theorem useLocal (h : True ↔ True) : True := h.mpr trivial
theorem usePair (h : True ∧ ∃ n : Nat, n = n) : True := h.left

-- Both references are essential for the result even though the direct link
-- has an alternate two-hop path. A structural candidate is not a deletion.
def base (n : Nat) := n + 1
def middle (n : Nat) := base n + 2
def total (n : Nat) := middle n + base n
def otherTotal (n : Nat) := middle n * base n
example : total 1 = 6 := rfl
example : otherTotal 1 = 8 := rfl

/- Print statement and body constants, including opaque theorem proofs. The
    comparison driver checks local calls only, leaving implicit imports out. -/
open Lean in
run_cmd do
  let env ← getEnv
  for name in [``Box.showValue, ``bound, ``different, ``family, ``readCount, ``readOther,
               ``keepLocal, ``keepGlobal, ``localValue, ``total, ``otherTotal,
               ``useForward, ``useReverse, ``useApplied, ``useLocal, ``usePair] do
    let some info := env.find? name | throwError "missing {name}"
    let some body := info.value? (allowOpaque := true) | throwError "missing body {name}"
    IO.println s!"SEEN {name}"
    for callee in info.type.getUsedConstants ++ body.getUsedConstants do
      IO.println s!"USES {name} {callee}"
