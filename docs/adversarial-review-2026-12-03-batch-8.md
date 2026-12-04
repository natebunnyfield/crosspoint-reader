# Adversarial review, batch 8 (2026-12-03)

A read-only agent that did not write the code reviewed `a4300771c..campaign-b8`:
the 13 code commits of batch 8 (upstream `f2120a3f8`..`ddadc36f0`). Its brief was
to refute: try to disprove each finding before reporting it, give a severity, and
list what it checked and found clean. It ran in two rounds; the first left five
areas unchecked, and the second round covered them.

How sure: everything below is **by reading**. The reviewer ran nothing and built
nothing. The device builds, the latency gate and the host suite were run by the
porting session (see the Batch 8 section of `docs/fork-sync.md`).

## Found before the review, by the device build

**B1. `forEachBaseSetting` did not compile for the device.** Its sink took
`push_back(SettingInfo&&)`, and the rows built with `.withDisplayOrder(...)` pass
the `SettingInfo&` that call returns (`src/SettingsList.h`, Line Breaks and Sleep
Screen rows). The host suites never compile `CrossPointSettings.cpp` (`test/sleep_screen`
compiles the header only), so 1049 host tests passed over it; `pio run -e default`
failed. Fixed in the port commit itself (folded into `41e40cf7f`, upstream
`130560437`): the sink takes `const SettingInfo&`, which binds both forms and
copies nothing.

## Findings

**R1. `shrinkToFit()` can abort on a failed allocation** (reported HIGH,
`lib/Memory/Memory.h`, used by `SdCardFontRegistry::discover()`). The temporary
vector is not nothrow. **Refuted** on pushback, and the reviewer agreed: the
function is identical to upstream's; the scan before it now grows the vector by
push_back with no reserve, whose growth steps already make abortable allocations
with a larger peak (old capacity plus double) than the shrink (old capacity plus
size); and the elements are moved, not copied. The shrink adds no abort risk the
scan did not already carry. Not changed.

**R2. The visitor's `const SettingInfo&` sink is "less efficient"** (reported
MEDIUM). **Refuted**: binding a temporary or an lvalue reference to `const&`
copies nothing, and the visitor only reads the entry while it is alive. Not
changed.

No finding survived.

## Checked and found clean

All twelve areas of the brief:

- `bc9ce9a78` (upstream `7365c1acd`) windowed cumulative sizes: mutex, window
  edges, lookups.
- `3b2b03a3a` (`75c1c8343`) the removed CSS low-memory floor: lookup and merge
  allocate nothing; the rule-growth and cache-load floors stay.
- `4dc272bf3` (`089e7ae5f`) the word flush before header and block tags.
- `9e799baef` + `41e40cf7f` (`e852510ff`, `130560437`) settings: the template
  builds the same rows in the same order for the vector and the visitor, Picco
  `#if` rows included; `return` in the lambda skips an entry as `continue` did;
  no consumer keeps a pointer into the list.
- `8b038bd72` (`696fcc5c0`) Home cover restore.
- `bcfd8e4d1` (`cac12269c`) ActivityManager lifecycle and the
  `onRecentBookSelected` rename (its callers are direct, not virtual).
- `cc52a82d0` (`1bd323ddb`) `inherit`: resolved in the parser and bounded in
  the cache validation.
- `4723236d8` (`19985520b`) no caller keeps a pointer into the registry's
  families across `discover()` (the four callers re-read it).
- `8536f593c` (`e78f09fd1`) the two strings and their call sites.
- `6e8ce5380` (`2a8c1ec55`) Clear Cache warning in the popup.
- `9bea485d3` (`30ca03df6`) nothing calls `XML_GetInputContext`.
- `d6342966c` (`ddadc36f0`) the spine href index: null checks and the scan
  fallback.

## Limits

The reviewer's two rounds were short and by reading only; it wrote no probe.
A host test that exercises `toJson`/`fromJson` does not exist, which is how B1
reached the device build. Nothing ran on a device.
