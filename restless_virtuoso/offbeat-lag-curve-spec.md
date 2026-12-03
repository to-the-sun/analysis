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
- **Tempo is unchanged**: the peak lag at each real time still feeds the lag histogram,
  per member, and the `segment` is chosen from it as the bar was. That path keeps the
  300 ms floor; the score reads the same curves and feeds nothing back into the histogram.
- **Two measures**: how well the member agrees with itself over the recent history
  (`rating`), and how well it agrees with the rest of the group at that moment about the
  recent history (`correlation`). How the two combine is still open.

## Terms

- **Score**: a slot, read as it is. One tick gives a score at every lag: the mean over the
  48 newest rows of the cosine between a frame's 48-frame window and the window one lag
  earlier. So a tick is a whole row of the matrix, ~1074 scores, and the curve is those
  scores over the lag axis. Each cell is mean-removed, so the sign is the reading: +1 the
  two windows have the same shape, 0 share nothing, −1 are reverse. That makes a score the
  member's predictability at that lag. Peak over the row median is a prominence instead:
  it cannot go negative, and a member flat at every lag reads the same as one that
  repeats.
- **Segment**: the densest 99 ms of the member's lag histogram, taken as a duration — the
  cycle the member's peaks actually hold, and one cycle of what that member repeats. It
  differs per member.
- **Peak lag**: the lag of the member's own highest score, as a duration. One sample of
  the histogram every 99 ms, and the peak the tempo path reads.
- **Rating**: `score` averaged over the last `segment`. One cycle is the shortest window
  that averages a repeating score to a steady number, so a member who repeats steadily
  rates steadily.
- **Correlation**: a slot of `k_i`, the cross curve — the member's 501 ms against the
  group's 501 ms ending that lag ago, averaged over the 48 newest rows exactly as a score
  is. One number per lag per tick, with the other members as the reference instead of the
  member's own past.

## Combining members

Each take is a member with its own matrix, its own window and its own curve, on the
same lag grid in ms, positioned by `offset_ms` on the session clock. Every
samples-class instrument is the one samples member, from the start of the session
through its patterns and its correlation.

### Group rhythm: the summed curves

- **Sum the curves, not the matrices**: `G = Σ c_i`, level-weighted so a quiet member
  does not dilute a loud one. `G` says how strongly the whole group repeats, and at
  which lag.
- `G` is not the reference a member is scored against. Every `c_i` is the member's own
  sound against their own, so `G` carries no phase: a member half a beat behind repeats
  at the beat lag exactly like an on-beat one does.
- **Recompute `G` fresh each tick** rather than accumulating deltas; drift would show up
  in `G`. **Membership changes** rebuild it from the live set.

### Member against the group: the cross curve

- **What it compares**: member `i`'s window `x_i(t)` against the other members' windows
  at lag `τ`, added: `R_i(t, τ) = Σ_{j≠i} w_j x_j(t − τ)`, with `w_j` the level weight.
  Each window is 48 frames of `log1p` peak amplitude, mean removed, unit length — the
  same window a matrix cell uses.
- **The read**: `k_i(t, τ) = x_i(t) · R_i(t, τ) / |R_i(t, τ)|`, averaged over the 48
  newest rows exactly as `c(t)` is. One value per lag from −1 to 1; the shape's cosine,
  so a quiet member counts as much as a loud one.
- **Alignment**: every window is read at the same session time, offset by `offset_ms`.
  Lateness is in the audio, never in where a window is read.
- **Reading the peak**: a member `δ` late plays now what the group played `δ` ago, so
  `k_i` peaks at `τ = δ`, and again at `δ` plus each whole beat. In time, the peak sits
  on the beat lag. Peak position is the phase against the group; peak height is how
  firmly they hold it.
- **Half a beat behind is the first slot**: at 120 bpm `δ = 500 ms`, one frame under the
  501 ms start of the score, so that peak sits at the bottom edge of what the score
  reads.
- **Duet limit**: with two members the interval is symmetric — both curves peak at the
  same lag and neither says who is late. Three or more, or level weighting, breaks it.
- **One member**: no cross curve; there is nothing to compare against.
- **Cost**: one cosine per member per lag per tick, `O(m · L)` with `L ≈ 1074`. The
  windows come from the matrices the app already holds.

### Reading rating with correlation

- **Self**: `rating`. The histogram gives the `segment`; `score` averaged over it gives
  the `rating`.
- **Cross**: the peak of `correlation`. In time it sits on the beat lag; late or drifting,
  it moves by the lateness.
- **Offbeat**: `rating` high, `correlation` at the beat lag low with the peak displaced. A
  low `rating` means the member is not playing rhythmically, so there is nothing to score.
- A member's own curve can never show an offbeat; only its phase against the group can.

## The module

- **`selfsimilarity.c`** takes over the whole analysis: the matrix per member, the self
  curve, the cross curve, the `rating` that follows from it, and the lag histogram behind
  the segment. It returns `score`, `peak_lag`, `segment`, `rating` and `correlation` per
  member per tick.
- **The histogram moves in, one per member**: a sample every 99 ms of that member's
  `peak_lag`, with its `segment` the centre of mass of the 99 ms of lag bins holding the
  most samples, as the bar was chosen. The tempo path reads `segment`; the report reads the
  histogram itself, which nothing else does.
- **It supplants `cumulative_flux` completely**, not beside it: the peak-and-count score
  and the accumulators that feed on it go with it.

## Patterns

- **A pattern** is a span of recorded time made of whole segments, one after another. A
  full `segment` contributes one `rating`, sampled once per segment rather than every
  tick, so a pattern of `n` segments holds `n` ratings.
- **Starting**: a rating above 0 starts recording. Zero or below starts nothing — the
  member is not repeating, so there is nothing to record.
- **The pattern's rating** is its smallest rating times its number of segments,
  `min(r) · n`. A pattern is worth its weakest segment; length is what makes it count.
- **Growing**: the next segment's rating joins the pattern when that lets the number rise.
  When it does not, the pattern ends and a new one starts immediately with that segment.
- **A strong segment on its own** also ends the pattern, when `r · 1` is higher than the
  pattern would be with it in, `min(r) · (n + 1)`. Otherwise a weak stretch would hold a
  strong segment down at the weak stretch's minimum.
- **Per member**: each member records its own patterns, on its own segment grid.
- **A segment change** stops that member's pattern where it stands and starts a new one at
  once, since ratings either side of it are not averages over the same length.
- **At least one segment**: a pattern that finishes shorter than one `segment` is not kept,
  so no fragment reaches the crucible.

## The crucible

- **When**: a pattern has finished recording, over its own span in the song's time.
- **Free entry**: a pattern whose span overlaps no pattern it collides with enters the
  song as a stem, with nothing to compare.
- **Collision**: as stems already have it — every drum sample set with every other, a VST
  preset with the same sound number, an audio take with a take of the same device input.
  A pattern only collides with one whose span overlaps its own.
- **One colliding member**: collision stays inside a mode and each mode is one member,
  samples instruments included, so a span never meets more than one recitation member.
- **Held entry**: where the span overlaps one or more colliding patterns, the pattern
  that finished is the jamming member's and those in the song are the recitation
  member's.
- **The numbers**: each side's `correlation` against the group with only two things
  taken out: itself, and the other side's audio that lies inside the union. The
  recitation member's reference loses the jamming member's windows that end in the union,
  and the jamming member's reference loses the recitation member's the same way.
- **By time, not by member**: the recitation member's patterns outside the union stay in
  the jamming member's reference, so both sides are read against the song minus the audio
  under dispute, and neither is scored against what it would replace. A window is masked
  by where it ends, so each edge is a ramp 501 ms wide.
- **Several jamming members**: each one is tried on its own, as if the others were not
  playing. A reference holds what has entered the song and nothing that has not, so two
  patterns arriving at once neither prop each other up nor compete with each other.
- **The average**: each `correlation` over the union of the overlapping patterns' spans.
  The union is used as it stands, so time only one of the two patterns covers averages
  in as well.
- **Nothing else**: `correlation` decides here and nowhere else; patterns are still cut
  from `rating` alone.
- **Win**: the jamming member's average is higher. Its pattern enters as a stem and every
  one of those colliding patterns loses its stem. Equal or lower discards the pattern and
  leaves the song as it was.
- **Against today's rule**: an overlapping take deletes the colliding older stem outright.
  The crucible makes that deletion a win, and a correlation has to earn it.
- **The old trigger goes**: nothing records because one rating is above another. A take
  holds one pattern's span, and the crucible alone decides whether it stays.

## Reports

Five sections today, each keeping its place and drawn from the new quantities.

- **Segment length**: the member's `segment`, in the metric card at the top where the bar
  length was.
- **1. Interactive audio waveform**: the member's audio, the segment marks and the player.
  Audio only, so it carries over as it is.
- **2. Zoomed-in segment inspector**: the same three boxes, each one `segment` long, with
  the segment's `rating` on the badge. No peak lines, since a segment no longer holds
  peaks at all.
- **3. Accumulated history buffer**: becomes the lag curve at the playhead — `score` over
  the lag axis, its peak marked with `segment`, and the zero line where the mean line was.
  A buffer snapshot and a curve are one row of the same matrix, so this is the same panel
  read from the matrix instead of from flux.
- **4. Lag histogram**: the member's, unchanged in form, gold line at `segment`.
- **5. Live self-similarity**: the matrix and its curve as drawn today, taken from the
  module instead of recomputed in the page, with `correlation` drawn beside `score`.
- **Nothing of the old system survives**: peaks, qualifiers, bands, snapshots and the
  demarcation line go from `report.c` and the page, and every panel reads one of the
  module's returns.

## Rejected

- **Summing matrices before reading a curve**: 5.3 MB per member, `O(N²)` per combine,
  and the lag grid is fixed at 10.43 ms at reduction time.
- **Tolerance snapping** around beat lags: deferred.
- **Recording while the jamming rating is above the recitation rating**, with its two
  group buffers: replaced whole by the pattern rule and the crucible.
- **`cumulative_flux` peak scoring** (`analyzer_process_peak`, `total_score =
  peak_val * q_sum`): obsolete for this score.

## Open

- **`G` after the move**: the histogram now counts each member's own peak lag, so the
  summed curve has no reader left.
- **Tempo against fixed spans**: the 501 ms context holds a beat and its offbeat at
  120 bpm, half a beat at 60, so the score sees less of the member's own repetition as
  the tempo drops.
