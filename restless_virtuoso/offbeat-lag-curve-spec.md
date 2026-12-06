# Offbeat scoring from the live self-similarity

How the app scores a member: the matrix the module keeps, the score and correlation it
reads from it, the patterns the app cuts, and the crucible that decides what enters the
song.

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
- A **row** is one frame's score at every lag. The diagonal (lag 0) is excluded.

## The quantity

- **Score** `c(t, k)`: the cell at frame `t` and lag `k`. The lag curve at `t` is the
  mean of every row on that lag's diagonal in the member's newest twelve seconds,
  `min(frames - k, SS_FRAMES)` rows, so a slot follows the whole window rather than
  the newest half second.
- **Peak lag**: the lag of the newest curve's highest slot, in ms, or 0 when no slot
  is above 0. One sample of it is taken each 100 ms tick into the member's histogram.
- **Histogram**: 1054 bins, one per lag slot, holding every peak lag the take has read,
  so a bin only ever rises and the histogram is the take's own. A tick with no lag above
  0 has no peak and counts nothing.
- **Segment**: the densest ten-bin (104 ms) window of the histogram, read as the centre
  of mass of its samples, in ms. It is the cycle the member's peaks hold. The histogram
  needs 20 samples (2 s) before a segment is read; before that the segment is 0.
- **Rating**: the score at each frame's own peak lag, averaged over the last `segment`
  frames. One cycle is the shortest window that averages a repeating score to a steady
  number.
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
  from silence the same way.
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

- **A pattern** is a span of recorded time made of whole segments, cut by the app from
  the member's readings; the module cuts nothing. The module reads one rating per
  segment, at least ten frames apart, and the app cuts from those ratings, so a pattern
  of `n` segments holds `n` ratings.
- **Starting**: a rating above 0 starts a pattern. Zero or below starts nothing.
- **The pattern's worth** is its smallest rating times its number of segments,
  `min(r) · n`. A pattern is worth its weakest segment; length is what makes it count.
- **Growing**: the next segment's rating joins when that lets the number rise —
  `min(pMin, r) · (n + 1) > pValue` — while `r` does not exceed `pMin · (n + 1)`.
- **A strong segment on its own** ends the pattern at once when
  `r > pMin · (n + 1)`, and starts the next one with that segment, so a weak stretch
  cannot hold a strong segment down at the weak stretch's minimum.
- **A segment change** is a segment more than 49 ms from the one the pattern began on;
  a smaller drift is the same length. A change ends the pattern where it stands and
  starts a new one at that sample, since ratings either side of it are not averages over
  the same length. The finished pattern keeps the length it was cut on.
- **Whole segments**: a pattern's span ends where its last whole segment does, so the
  part of a segment its end fell in is cut off rather than counted.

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
- **Discarded**: an unfinished take is dropped at shutdown, at a mode change, at a
  sound change, and when the cue it jams into closes.
- **Longer than one segment**: a finished pattern is written only when its span holds
  more than one whole segment; a one-segment pattern is cut and then dropped. Its span
  is measured against the length it was cut on, so a segment change is judged by the
  length it changed from rather than the one it changed to.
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
  the waveform minimum and maximum, the per-tick `segment` array, a `rating` for every
  segment the module rated with the time it was read, and the patterns the app cut on
  the member, each its span on the take's own timeline.
- **`buffers.js`**: `lags = 1054`, `frame_ms`, the histogram times, the histogram
  snapshots, and base64 of the member's curves. A tick every 100 ms stores the score
  and correlation curves and the score over the newest 501 ms that the live panel's
  rows are drawn from, each value quantized to a signed byte at 127; a slot with no
  tick repeats the last row. The histogram is the member's own, kept once a second, at
  most 300 snapshots: every peak lag since the take began, so a bar only ever rises. A
  tick whose peak lag is 0 counts nothing. The page reads it, and the segment saved
  beside it, and recomputes neither.
- **`recording.wav`**: the member's take.
- **`report.html`**: the page with six panels, all read from those files: the
  waveform with a player, its segment marks and a shaded band for each pattern in its
  own color; three boxes of one segment, the length the member stood at, with its
  rating on the badge and the color of the pattern the segment belongs to; the lag curve at the playhead with its peak marked; the lag
  histogram at the playhead with its densest 104 ms marked; and the member's score at
  every lag over the newest 501 ms, one row every 100 ms, with the score and
  correlation the twelve-second curve read at the playhead over it. Nothing in the
  page recomputes a score.

## Rejected

- **Tolerance snapping** around beat lags: the score is read at the frame grid.
- **Peak-over-median prominence**: it cannot go negative, and a member flat at every
  lag reads the same as one that repeats.
