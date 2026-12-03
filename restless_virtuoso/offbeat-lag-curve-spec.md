# Offbeat scoring from the live self-similarity

Design note for turning the live self-similarity panel into a per-member offbeat
score. No code yet.

![Sample matrix, the 48 cells behind one lag slot on two different diagonals, the
resulting lag curve, and a zoom of the newest corner showing the two 501 ms spans](ssm-lag-curve-diagram.png)

## What the panel does today

- One take, one matrix, `LIVE_N = 1150` frames of `12000 / 1150 = 10.43` ms, so the
  frame axis is 12 s of audio.
- A cell is the cosine of two 48-frame contexts (`livePush`): `log1p` of the peak
  amplitude, mean removed, unit length. The 48-frame context is already inside the
  matrix.
- `liveCurve` averages every row of the window on each diagonal, so today a lag slot
  is the mean over all ~1100 cells of that diagonal, not over 48 of them.
- Lag floor 300 ms (`liveLagPick`); ceiling `(1150 - 48)` frames ≈ 11.5 s. This floor
  belongs to the tempo path; the score reads from a later slot (below).

## The quantity we settled on

- **Lag vector** `v(t)`: row `t` of the matrix, one cell per lag, so it reads every lag
  at one instant. That is the orthogonal direction; the main diagonal is the excluded
  lag 0. This row is the snapshot a score reads.
- **One lag** is a line of cells parallel to the main diagonal. It is one x-position of
  the curve, not a measurement in itself.
- **Lag curve** `c(t) = (1/48) · Σ v(t−k)` for `k = 0..47`: the mean of the 48 newest
  rows, so the orthogonal row is reduced along the parallel direction. One slot is 48
  cells on one such line, 501 ms of anchor frames.
- **48 frames twice**: 48 frames ≈ 501 ms of audio inside every cell, along the time
  axis, and 48 rows ≈ 501 ms of anchor history per slot, across the rows. Same span in
  two directions; panel (D) marks both on the newest corner.
- **Lag grid**: one slot per frame, 10.43 ms, giving ~1074 slots between the 300 ms
  floor and the 11.5 s ceiling. Adjacent cells reuse 47 of their 48 frames, which is why
  the curve moves smoothly rather than in steps.
- **Expiry**: one cell per tick. The 12 s of rhythmic history lives in the lag axis, so
  no other accumulator is needed.
- **What a cell compares**: one frame's 48-frame context against the context one lag
  earlier. On a beat diagonal every cell is a beat against a beat, so the 48 cells are
  near-equal and the slot is high: 0.89–0.97, mean 0.92, in the sample diagram.
- **The 12 s is the range of lags**, not the other side of a comparison. Every cell puts
  two 501 ms contexts against each other, so the newest half second is compared with
  every half second of the last 12 s, once per lag; nothing is compared with the matrix
  as a whole.
- **Off the beat** the same 48 frames give cells that run positive then negative, because
  the lag moves where each event sits inside the 48-frame context: one window's beat
  lands where the other has the offbeat or silence. The slot is then the average of a
  cancelling set, −0.14 at 657 ms in the same sample.
- Two-stage smoothing is unavoidable: the matrix already averages 48 frames per cell,
  and this averages 48 rows of them. Total ≈ 96 frames ≈ 1 s of context.
- **The newest half second only**: a slot averages the 48 newest rows, not the whole
  diagonal the panel averages today. The 12 s appears only as lags, so a slot reads
  what the member is doing now against each lag.
- **No self-reference**: under 48 frames of lag a cell's two contexts share audio, so at
  the 300 ms floor they overlap 19 of 48 frames and read towards 1.0. The score reads
  from 501 ms, where the contexts first touch without overlapping.
- **Tempo is unchanged**: the peak lag at each real time still feeds the lag histogram
  and the bar is still chosen from it, as today. That path keeps the 300 ms floor; the
  score reads the same curves and feeds nothing back into the histogram.
- **The score has two measures**: how well the member agrees with itself over the recent
  history, and how well it agrees with the rest of the group at that moment about the
  recent history. How the two combine is still open.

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

- **Offbeat is not visible in one member.** A member a fixed fraction of a beat behind
  the others still repeats at the beat lag, so its own curve matches theirs; only its
  phase against the group separates them.
- **The self measure.** The row mean rewards repetition anywhere, so it ranks members by
  how much content they play. The beat-lag slot above the row's own background asks
  whether the repetition lands at the beat, which is what being in time means.
- The score function: how the two measures combine, the threshold and the minimum
  segment length. An offbeat is an off *segment*: a contiguous run of frames above
  threshold, and the curve cannot resolve a run shorter than its 501 ms context.
- **Tempo against fixed spans**: the 501 ms context holds a beat and its offbeat at
  120 bpm, half a beat at 60, so the score sees less of the member's own repetition as
  the tempo drops.
