---
title: Speed-Softvol-Replaygain-Conflict
description: Documents the speed-control bug where softvol and ReplayGain fought the WSOLA stretcher in cmus. It details the exact failure modes and the scale_pos/consumer_pos counter desync behind them. It also covers why the first fix attempt was rejected. Finally it states the fix that is now in this tree and how to verify it.
tags: [cmus, speed-control, softvol, replaygain, wsola, bug-analysis]
---

# Issue: speed control breaks softvol / ReplayGain

Status: **fixed in this tree** (`player.c` — `do_scale_samples`, `options.c` — `playback_speed` registration).

## Symptom

With pitch-preserving speed control active (`playback_speed != 1.0`) and either `softvol` or `replaygain` enabled, one of two things happened:

* **speed > 1.0** — cmus died on the first or second stretched buffer.
* **speed < 1.0** — cmus kept playing but volume/ReplayGain silently stopped being applied; it then died a few iterations later.

Either way the process exited with `: BUG: scale_pos < consumer_pos` on stderr and status **127**.

## Root cause

`scale_samples()` in `player.c` exists to apply softvol and ReplayGain exactly once per byte, because `op_write()` can accept a partial write. It tracks this with two byte counters:

* `consumer_pos` — bytes consumed from the track buffer.
* `scale_pos` — bytes up to which scaling has already been applied.

The function assumes the buffer it receives **begins at `consumer_pos`**, and derives a skip offset from the counters:

```c
BUG_ON(scale_pos < consumer_pos);
offs = scale_pos - consumer_pos;   /* already-scaled prefix */
if (offs >= count) return;         /* nothing left to do */
buffer += offs;  count -= offs;
scale_pos += count;
```

The ordinary paths satisfy that assumption: they pass `rpos` (the stream at `consumer_pos`) and advance both counters by the same `rc`.

The stretcher path violates it. It passes `stretched_buf`, a synthetic buffer of `produced` frames generated from `consumed` input frames, where `produced ≈ consumed / speed`. The two counters are then advanced by different amounts:

| counter | advanced by | inside |
|---|---|---|
| `scale_pos` | `produced * frame_size` | `scale_samples()` |
| `consumer_pos` | `consumed * frame_size` | `consumer_loop` |

So the gap `scale_pos - consumer_pos` drifts by `(produced - consumed) * frame_size` on every iteration and diverges monotonically:

* **speed > 1.0** → `produced < consumed` → `consumer_pos` overtakes → `BUG_ON` trips → `_debug_bug()` prints and calls `exit(127)` (`debug.c`).
* **speed < 1.0** → `scale_pos` races ahead → `offs` exceeds `count` → early `return` with nothing scaled → softvol/ReplayGain silently die. `scale_pos` then freezes while `consumer_pos` keeps going, and `BUG_ON` trips shortly after.

### Correction to the earlier write-ups

The first root-cause notes (`FixPlan.md`, and the analysis in [`softvol-segfault-and-settings-persistence-fix-plan.md`](../plans/softvol-segfault-and-settings-persistence-fix-plan.md)) describe this as a **segfault** caused by `buffer += offs` pointing at invalid memory after an unsigned underflow. That is not what happens: `BUG_ON(scale_pos < consumer_pos)` runs *before* `offs` is computed, and `offs >= count` catches the underflowed value anyway, so the pointer is never out of range. The failure is a deliberate `exit(127)`, not a memory fault. Same user-visible outcome (cmus vanishes mid-track), different mechanism.

## Secondary bug: speed did not persist

`double playback_speed` lived in `player.c` and `player_set_speed()` clamped it to 0.25–2.0, and `:speed [+|-]VALUE` worked — but `playback_speed` was never registered in the `simple_options` array in `options.c`. Consequences: `:set playback_speed=1.5` returned "unknown option", the value was absent from `:set`, and it could not be stored in an rc file. Speed reset to 1.0 on every launch.

## Fix attempt 1 — rejected

A first patch kept the global counters but temporarily neutralised them around the stretcher call:

```c
unsigned long saved_scale_pos = scale_pos;
scale_pos = consumer_pos;                              /* offs = 0 */
scale_samples((char *)stretched_buf, &produced_bytes);
scale_pos = saved_scale_pos + (consumed * frame_size); /* re-lock */
```

It works — `scale_pos == consumer_pos` is restored after each write, so `BUG_ON` cannot fire and each buffer is scaled exactly once — but it makes the bookkeeping a tautology instead of making it correct. `scale_pos` carries no information in this path; the patch survives only because `stretched_buf` is always written in one go, so the partial-write case the counters exist for never occurs. It also relies on `op_write` succeeding: a failed write leaves the counters desynced until the next seek.

## Fix applied — in this tree

1. **`player.c`** — split the DSP body out into `do_scale_samples(char *buffer, unsigned int count)`, which touches neither `scale_pos` nor `consumer_pos`. `scale_samples()` keeps the position logic and delegates to it; the stretcher path calls `do_scale_samples(stretched_buf, produced_bytes)` directly and does no position bookkeeping at all. No global state is mutated, and the counters stay consistent with the ordinary paths.
2. **`options.c`** — `get_playback_speed` / `set_playback_speed` plus `DN(playback_speed)` in `simple_options`, making speed settable, listable and persistent.

## Verification

1. Build and install.
2. `:set playback_speed=1.5`, restart cmus, `:set playback_speed?` → `1.5` (persistence).
3. `:set softvol=true`, `:speed 1.5`, play a track → no crash, volume keys still work.
4. Same at `:speed 0.5` → volume still audibly changes (the silent-no-op case).
5. ReplayGain on at both speeds → gain still applied.

## Related

- [`softvol-segfault-and-settings-persistence-fix-plan.md`](../plans/softvol-segfault-and-settings-persistence-fix-plan.md) — original fix plan for this issue.
- [`webm-and-32bit-audio-speed-control-fix.md`](../implementation/webm-and-32bit-audio-speed-control-fix.md) — separate issue: speed control ignored for 32-bit / `.webm` audio.
