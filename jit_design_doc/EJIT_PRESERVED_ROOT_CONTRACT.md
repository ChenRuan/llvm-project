# Preserved-dimension root and field folding

This policy retains live cell/TRP arguments. It is independent of physical
version sharing: a folded value belongs to its logical version, and unequal
final identities must still use different physical code.

## Stable roots and fields

- A directly registered period-pointer slot may be materialized without a
  per-load may_const tag, matching the existing ordinary specialization
  contract. Its registration must match, its period must be tracked by the
  selected entry (or be the built-in static period), and pointer layout,
  byte order and explicit slot bounds must remain valid.
- Registration is an application stability contract, not an observation that
  arbitrary memory happens to have the same value during compilation. The
  existing deactivate/update/reactivate protocol still applies to updates.
- A missing tag on an intermediate pointer load can be recovered from the
  registered pointer-field layout. The slot must satisfy member selection,
  field width and bounds checks at real dimension values. A scalar free_dim
  witness must not choose which live pointer is returned or passed onward.
- The child load still needs its own field authorization and readable extent.
  Stable pointer identity does not make every child field constant.
- The stable common base may become constant. Derived live addresses,
  stores, call arguments and cell/TRP values are not replaced by a member's
  instance address.

## Ownership across optimization rounds

Fold authorized fields before materializing their registered roots. A root
with unresolved derived authorized reads remains in IR so later rounds cannot
lose its owning registration and borrow a different alias's field permission.
Follow proven closed helper aliases; defer pointer escapes, opaque helper
contexts and exhausted use-graph budgets. A stale owning pointee descriptor
cannot be rescued by another registration with a different base.

This can deliberately retain a root load when a derived field is still
unresolved. It is not evidence that all fields below that root failed.

## Entry references

For the selected exported entry, llvm.used/llvm.compiler.used are retention
references, not additional execution contexts. Remove those references and
bounded trivially dead internal caller chains before preserved analysis.
Keep real incoming calls, recursive contexts, observable function pointers
and retained callers subject to closure checks. Ordinary specialization is
unchanged. No new wrapper ABI, frontend flag or SDK callback is required.

## Missing dependencies and diagnostics

Do not infer a missing TRP dependency from an equal numeric cell instance.
An untracked period remains rejected; supporting it requires explicit version
and invalidation dependency wiring, not merely removing an optimizer guard.

The preserved-fold-summary distinguishes marked fields (marked/folded) from
additional stable pointer replacements (stable_pointers). Root rejections use
root_ prefixed reasons, including unresolved-derived-access, without counting
them again as failed may_const sites. Missing dependency, missing entry period
contract, stale root and child authorization failures remain distinguishable.

Native tests and big-endian object checks are not product board acceptance
and do not quantify recovered performance.
