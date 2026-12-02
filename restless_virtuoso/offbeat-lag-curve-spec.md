# Offbeat scoring from the live self-similarity

Design note for turning the live self-similarity panel into a per-member offbeat
score. No code yet.

![Sample matrix, the 48 cells behind one lag slot on two different diagonals, and the resulting lag curve](ssm-lag-curve-diagram.png)

## What the panel does today

- One take, one matrix, `LIVE_N = 1150` frames of `12000 / 1150 = 10.43` ms, so the
  frame axis is 12 s of audio.
- A cell is the cosine of two 48-frame contexts (`livePush`): `log1p` of the peak
  amplitude, mean removed, unit length. The 48-frame context is already inside the
  matrix.
- `liveCurve` averages every row of the window on each diagonal, so today a lag slot
  is the mean over all ~1100 cells of that diagonal, not over 48 of them.
- Lag floor 300 ms (`liveLagPick`); ceiling `(1150 - 48)` frames ≈ 11.5 s.

## The quantity we settled on

- **Lag vector** `v(t)`: row `t` of the matrix, one cell per lag. Perpendicular to the
  main diagonal; the main diagonal itself is the excluded lag 0.
- **Lag curve** `c(t) = (1/48) · Σ v(t−k)` for `k = 0..47`: the mean of the 48 newest
  lag vectors, 501 ms of anchor frames. One curve slot = 48 cells on one diagonal.
- **Expiry**: one cell per tick. The 12 s of rhythmic history lives in the lag axis, so
  no other accumulator is needed.
- **What a cell compares**: one frame's 48-frame context against the context one lag
  earlier. On a beat diagonal every cell is a beat against a beat, so the 48 cells are
  near-equal and the slot is high: 0.89–0.97, mean 0.92, in the sample diagram.
- **Off the beat** the same 48 frames give cells that run positive then negative, because
  the lag moves where each event sits inside the 48-frame context: one window's beat
  lands where the other has the offbeat or silence. The slot is then the average of a
  cancelling set, −0.14 at 657 ms in the same sample.
- Two-stage smoothing is unavoidable: the matrix already averages 48 frames per cell,
  and this averages 48 rows of them. Total ≈ 96 frames ≈ 1 s of context.

## Combining members

Each take is a member with its own matrix and its own curve, on the same lag grid in
ms, positioned by `offset_ms` on the session clock.

- **Sum the curves, not the matrices**: `G = Σ c_i`, a level-weighted sum, so a quiet
  member does not dilute a loud one.
- **Score member `i` against `G − c_i`** (leave-one-out): one `O(L)` subtraction per
  member per tick, `L` = lag slots. Comparing before adding instead makes the score
  depend on member order, and the first member has nothing to compare against.
- **Recompute `G` fresh each tick** from the live curves rather than accumulating
  deltas; drift would show up inside every `G − c_i` reference.
- **`G`'s window must equal the member window**, never longer, or `G − c_i` still holds
  member `i`'s own older contributions.
- **Membership changes** rebuild `G` from the live set. That is a whole-curve
  subtraction, not history.
- **One member**: no sum; the reference is that member's own long-run curve.

## Rejected

- **Summing matrices before reading a curve**: 5.3 MB per member, `O(N²)` per combine,
  and the lag grid is fixed at 10.43 ms at reduction time.
- **Tolerance snapping** around beat lags: deferred.
- **`cumulative_flux` peak scoring** (`analyzer_process_peak`, `total_score =
  peak_val * q_sum`): obsolete for this score.

## Open

- The score function itself: residual against `G − c_i` or correlation with it, whether
  a member is normalised before comparison, the threshold, and the minimum segment
  length. An offbeat is an off *segment*: a contiguous run of frames above threshold.
- Whether the curve keeps the 48-row mean of this note or the whole-diagonal mean the
  panel computes today.
- The 501 ms context smooths whatever it contains. At a 1000 ms beat the half-beat slot
  still reads 0.34 against 0.92, so the dip survives there, but the effect scales with
  tempo: a fast beat narrows the gap between the beat slot and the half-beat slot.
- The 300 ms floor means any offbeat quicker than that has no slot to be read from.
