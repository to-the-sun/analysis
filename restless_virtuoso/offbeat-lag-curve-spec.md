# Offbeat scoring from the live self-similarity

How the app reads a member: the matrix the module keeps, the lag curve and correlation
it reads from it, the patterns the app cuts, and the crucible that decides what enters
the song.

![Sample matrix, the cells behind one lag slot on two different diagonals, the
resulting lag curve, and a zoom of the newest corner showing the two 501 ms spans](ssm-lag-curve-diagram.png)

## The live matrix

- One matrix per member, `SS_FRAMES = 1150` frames of `12000 / 1150 = 10.4348` ms, so
  the frame axis is 12 s of audio and the ring holds the newest 12 s.
- A frame's value is the peak absolute amplitude of its samples, `log1p` of it, so a
  quiet frame still counts.
- A cell is the cosine of two 48-frame contexts: one frame's context is its 48 newest
  frame values, mean removed and made unit length; the cell is `ctx(t) · ctx(t−k)`.
  The 48-frame context is 501 ms of audio.
- A **lag** is a line of cells on one diagonal. The lag axis runs from `SS_LO = 48`
  (501 ms), where two contexts first touch without sharing audio, to `SS_HI = 1101`
  (11.48 s), the newest frame against the oldest context the ring holds: 1054 slots,
  one every 10.4348 ms.
- A **row** is one frame's cell at every lag. The diagonal (lag 0) is excluded.

## The quantity

- **Score**: the mean of one frame's short context against the context at the segment
  and every multiple of it under the twelve seconds, from −1 to 1. The short context is
  8 frames, 83 ms: short enough that a missing beat is most of it, and long enough that
  a held note still has a shape to compare. Each cosine is weighted by
  its lag, 1 at the shortest lag (501 ms) falling to 0 at 12 s, and the mean divides by
  the weights' sum, so the nearest repeat counts most. The matrix's cells stay 48
  frames; the short context is read for `score` alone. The segment is steadier than the
  peak lag, and a mean over every lag is mostly lags that do not repeat; the segment and
  its multiples are where a repeating frame repeats.
- **Lag curve**: the mean of every row on one lag's diagonal in the member's newest
  twelve seconds, `min(frames - k, SS_FRAMES)` rows, so a slot follows the whole window
  rather than the newest half second.
- **Peak lag**: the lag of the newest lag curve's highest slot, in ms, or 0 when no
  slot is above 0. One sample of it is taken each 100 ms tick into the member's
  histogram.
- **Histogram**: 1054 bins, one per lag slot, holding every peak lag the take has read,
  so a bin only ever rises and the histogram is the take's own. A tick with no lag above
  0 has no peak and counts nothing.
- **Segment**: the densest ten-bin (104 ms) window of the histogram, read as the centre
  of mass of its samples, in ms. It is the cycle the peaks hold. The histogram needs 20
  samples (2 s) before a segment is read; before that the segment is 0. A member reads
  its own; a stems group reads the group song's and uses it for every stem.
- **Group song**: every stem of the group summed into one stream, scored the same way
  but beside the members rather than as one. Its lag curve, peak lag, histogram and
  segment are the group's, and a stems group uses that segment for every member's grid
  and for the pass.
- **Rating**: each frame's score, averaged over the last `segment` frames. One cycle is
  the shortest window that averages a repeating score to a steady number.
- **Correlation**: the mean over the newest `min(48, frames)` rows, with the group
  as the reference. At an anchor frame `g`, the reference is every member's context
  added: `ref(g) = Σ_j ctx_j(g)`. The cell is
  `(ctx_i(t) · ref(g) − ctx_i(t) · ctx_i(g)) / |ref(g) − ctx_i(g)|`, so it is the
  member's 501 ms against the group's 501 ms that ended at `g` with the member's own
  window taken out, a cosine from −1 to 1.
- **Members**: an instrument's own take is one member; a stems instance makes each
  class/sound its stems collide into a member, and an instrument jamming into it adds
  the classes of the stems it plays. Two stems are one member exactly when they
  collide, so every take of one device is one member. All share the module's frame
  clock: a member added later starts at the clock's current frame, and every frame
  before its start is silent, a zero context. A member freed and added again starts
  from silence the same way. The stems are summed into the group song stream, which is
  not a member: it joins no reference and its correlation is never read.
- **Staying**: a member stays while its song plays. A stem that leaves the folder
  drops out of its member, and the member's context stays a zero context until its
  class/sound returns, so a member that comes back is the one it was. The group's
  members go with the song.

## Combining members

- **Own curve**: `rating` from the score. It says how firmly the member repeats; a
  member that does not repeat has nothing to score.
- **Cross curve**: the correlation. A member `δ` late plays now what the group played
  `δ` ago, so the cross curve peaks at `τ = δ`, and again at `δ` plus every whole beat.
  Peak position is the phase against the group, peak height how firmly it holds it.
- **Duet limit**: with two members the correlation is symmetric — both peak at the same
  lag, and neither says who is late.
- **One member**: no cross curve; every correlation is 0.
- **Offbeat**: rating high, correlation at the beat lag low with the peak displaced. A
  member's own curve cannot show an offbeat; only its phase against the group can.
- **Nothing else**: correlation decides at the crucible and nowhere else. Patterns are
  cut from rating alone.

## Patterns

- **The grid**: one grid per member, walked up from the pass's loop point in steps of
  the segment. A line is the only time a rating is taken, so it is the only time a take
  can start or stop, and a pattern covers whole steps of the grid. Its span therefore
  begins and ends on the report's own lines. A take keeps the loop point it started on,
  so a loop point cannot cut it short. The segment is read on every line, in a take or
  between them: a drift of 49 ms or less moves the step with it, and a larger change
  ends the take on that line and walks a new grid from the loop point in the new step,
  so the next take starts on its next line. The grid moves to a loop point it has walked
  past; one that has not reached its first line yet stays put, so a pass shorter than the
  segment leaves it walking. A pattern runs on across a loop point, and its take is
  placed from the pass it overlaps most.
- **A pattern** is a span of recorded time made of whole grid steps, cut by the app
  from the rating each line reads; the module cuts nothing. The module reads a rating
  once its own segment's frames have passed and holds it, and the app takes it on a
  line, so a pattern of `n` steps holds `n` ratings.
- **Starting**: a rating above 0 on a line starts a pattern from that line. Zero or
  below starts nothing.
- **The pattern's worth** is its smallest rating times its number of steps,
  `min(r) · n`. A pattern is worth its weakest step; length is what makes it count.
- **Growing**: the next line's rating joins when that lets the number rise —
  `min(pMin, r) · (n + 1) > pValue` — while `r` does not exceed `pMin · (n + 1)`.
- **A strong step on its own** ends the pattern at once when `r > pMin · (n + 1)`, and
  starts the next one with that step, so a weak stretch cannot hold a strong one down at
  the weak stretch's minimum.
- **A segment change** is a segment more than 49 ms from the length in play, read on a
  line. It ends the take on that line, if one is being cut, and walks a new grid from the
  loop point in the new step, so nothing starts again until its next line. A smaller
  drift is the same length: the step moves with it and the take carries on.
- **Whole steps**: a pattern runs from the line it starts on to the far edge of the
  last step it covers, so no part of a step is counted that the pattern did not hold.

## The crucible

- **When**: a pattern has finished recording, over its own span in the song's time.
- **Collision**: as stems already have it — every drum sample set with every other, a
  VST preset with the same sound number, an audio take with a take of the same device
  input. A pattern only meets a member whose span overlaps its own. A member's span is
  its active pattern, or its newest finished one when it has none.
- **Free entry**: a pattern whose span overlaps no colliding member enters the song as
  a stem, with nothing to compare and nothing pruned.
- **Held entry**: where the span overlaps colliding members, each one is tried on its
  own. The union of the overlapping spans is read over the last twelve seconds the
  module holds — time before that is outside its ring — so time only one of the two
  covers averages in as well.
- **The numbers**: each side's correlation against the group with the whole dispute
  taken out — every colliding take's windows that end inside the union, and the side's
  own — so no take in the dispute props another up. The union is read every 20 frames
  (209 ms) and every second lag slot; each reading is the peak of the correlation curve
  at that frame, and the side's number is the mean of those peaks.
- **By time, not by member**: the recitation member's patterns outside the union stay
  in the jamming member's reference, so both sides are read against the song minus the
  audio under dispute. A window is masked by where it ends, so each edge is a ramp
  501 ms wide.
- **Several colliding members**: each one's number is read over the same union, and the
  jamming member's number must be higher than every one of theirs.
- **No reference**: when the group holds only the two sides, the reference is empty,
  every average is 0, and the pattern is discarded: there is nothing to earn the entry
  against.
- **Win**: the jamming member's average is strictly higher. Its pattern is written as a
  stem, and colliding takes whose spans overlap are pruned from the song.
- **Equal or lower** discards the pattern and leaves the song as it was.

## Recording

- **Starts and stops on the rating worker**: a pattern that becomes active starts a
  take on that tick, a pattern that finishes ends it, and the take holds that one
  pattern's audio. It starts up to 100 ms after the pattern's own start, so its head can
  be shorter than the span the crucible reads.
- **Sound change**: a sound change ends the pattern in progress, so its take goes
  through the crucible like any other finished one, and the new sound starts a grid of
  its own.
- **Discarded**: an unfinished take is dropped at shutdown, at a mode change, and when
  the cue it jams into closes.
- **Longer than one step**: a finished pattern is written only when its span holds more
  than one whole step; a one-step pattern is cut and then dropped. Its span is measured
  against the length of its last step.
- **Silence**: a take with nothing above the noise floor is discarded before the
  crucible.
- **What is written**: the audio the instance played. An own take is the instance's
  output; a copy's take is the stem's samples as they played.
- **Nothing else starts or stops a take**: no rating is compared with another one to
  decide whether to record, and a take is written only through the crucible.

## Reports

Every member keeps its own report beside the takes; its take is written as it plays and
its pages when the session finishes:

- **`report_data.js`**: title, member, instance, duration, the timeline step (100 ms),
  the sample rate, `frame_ms`, `lag_from_ms`, the last `segment`, the audio file name,
  the waveform minimum and maximum, a `bounds` pair for every line of the grid with the
  segment it walks in from there, a `rating` for every line with the time it was read,
  and the patterns the app cut on the member, each its span on the take's own timeline.
  A pattern's span and the lines it lies on take the same offset onto the take, so its
  shade begins and ends on them.
- **`buffers.js`**: `lags = 1054`, `frame_ms`, the histogram times, the histogram
  snapshots, and base64 of the curves. A tick every 100 ms stores the lag curve, the
  curve over the newest 501 ms that the live panel's rows are drawn from, and the
  score, each value quantized to a signed byte at 127; a slot with no tick repeats the
  last row.
  An instrument page also stores its correlation curve. The histogram is kept once a
  second for the whole take: every peak lag since the take began, so a bar only ever
  rises. A tick whose peak lag is 0 counts nothing. The page reads it, and the segment
  saved beside it, and recomputes neither. A stems report writes the group song's one
  copy at its root, and every member folder loads that file instead of keeping its
  own curves and histogram.
- **`recording.wav`**: the member's take.
- **`report.html`**: the page with five panels, all read from those files: the
  waveform with a player, its segment marks and a shaded band for each pattern in its
  own color; three boxes of one segment, the length the member stood at, with its
  rating on the badge, the score drawn over the segment's waveform from -1 to 1, and
  the color of the pattern the segment belongs to; the lag curve at
  the playhead with its peak marked; the lag histogram at the playhead with its densest
  104 ms marked; and the member's curve at
  every lag over the newest 501 ms, one row every 100 ms, with the lag curve and
  correlation it read at the playhead over it. Nothing in the page recomputes a curve.

## Rejected

- **Tolerance snapping** around beat lags: the lag curve is read at the frame grid.
- **Peak-over-median prominence**: it cannot go negative, and a member flat at every
  lag reads the same as one that repeats.
