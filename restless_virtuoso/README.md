# restless_virtuoso

Plays selected ASIO input channels, or the audio files in a folder, on selected ASIO
output channels, for monitoring an audio interface at ASIO latency. MIDI input can
be played through a built-in sine synth, drum samples or a VST instrument and/or
forwarded to a MIDI output.

The driver's own ASIO interface is used directly, so no ASIO SDK download, PortAudio
or WASAPI is involved and no non-ASIO device can be selected.

## Build

```bash
make -C restless_virtuoso   # x86_64-w64-mingw32-gcc on PATH
```

Or build with the same source in Visual Studio / MSVC as a console project linked
against `winmm.lib` and `shell32.lib`.

## Usage

```bash
restless_virtuoso.exe --list
restless_virtuoso.exe --driver "Focusrite USB ASIO" --in 1,2 --out 1,2
restless_virtuoso.exe --in 1 --out 1,2 --buffer 128 --rate 48000
restless_virtuoso.exe --in none --midi-in "Keystation" --midi-out 0
restless_virtuoso.exe "Focusrite USB ASIO Input 1.json"
```

- Without `--driver`, `Focusrite USB ASIO` is loaded when installed; otherwise the first installed driver is used.
- `--in` / `--out` take 1-based channel numbers (`1,2`, `1-4`, `3,5-6`), default `1,2`.
  Output channel `j` plays input channel `j`, wrapping if there are more outputs than inputs.
- `--buffer` picks the ASIO buffer size; omitted, the driver's preferred size is used.
- `--rate` is validated with the driver; omitted, the driver's current rate is used.
- `--midi-in` accepts a device index from `--list` or an exact device name.
- `--midi-out` also accepts an index or name and forwards incoming MIDI unchanged.

## Settings file

Drop a JSON file onto `restless_virtuoso.exe` (or pass it as the first argument)
to start from it:

```json
{
  "instrument": "Focusrite USB ASIO",
  "input-channel": 1
}
```

A folder dropped onto `restless_virtuoso.exe` (or passed as the first argument) is
played directly, as if it were the `instrument` key, and may be longer than
`MAX_PATH`.

A plain double-click, with nothing passed to it, starts a stems instance on a random
project: every folder in `D:\[Library]\[Audio]\[Works]\[Projects]` that holds a
`[stems]` folder is a candidate, and one is drawn. The clicked instance exits as soon
as it has started that one. With nothing to draw from it monitors as usual.

`instrument` is an ASIO driver or MIDI input name from `--list`, or the absolute path
of a folder. A folder's audio files play together as stems and loop when the longest
one ends. `input-channel` is the 1-based ASIO input, or the MIDI channel for a MIDI
device, whose messages are then streamed to the console.
`Focusrite USB ASIO Input 1.json` is a ready template; settings files are named after
the input device, with its exact capitalization.

When `instrument` is a MIDI input, two more keys add instruments to it:

```json
{
  "instrument": "Keystation",
  "input-channel": 1,
  "samples_path": "C:\\samples",
  "vsts_path": "C:\\VSTs",
  "samples_ratio": 50
}
```

- `samples_path` loads every audio file under the folder and its subfolders as drum
  samples. Each of the 128 MIDI notes gets one by the taste lottery, and a note-on
  plays it.
- `vsts_path` loads every 64-bit VST 2 `.dll` under the folder and its subfolders,
  then plays a preset drawn by the taste lottery from one pool holding every preset
  of every plugin. Plugins without factory presets keep their default. A plugin is
  opened once and kept open, inactive while another sound plays, so a sound change
  only switches the preset of an instance that is already there. The editor of the
  plugin that is playing does not open on its own: Ctrl+G opens it in a window of its
  own, while the console has the focus, and a sound on another plugin, or the drums,
  closes that window.
  `vsti_stats.txt` in that folder supplies the real preset count and MIDI range for
  each plugin:

  ```json
  {
    "Serum.dll" : { "range" : [ 24, 96 ], "presets" : 128 },
    "Vital.dll" : { "range" : [ 0, 127 ], "presets" : 300 }
  }
  ```

    A plugin with no entry is left at 0-127. Entries are named by their `.dll` file name or the
  plugin's own name, case-insensitive. `presets` is how many presets the plugin
  actually has, and
  random presets are drawn from it instead of the count the plugin reports. `range`
  is the MIDI notes the plugin handles: notes outside it wrap around into it, and the
  range is taken inward to a whole number of octaves so a wrapped note keeps its pitch
  class. `vst_stats.txt` is read when `vsti_stats.txt` is not there.
- `samples_ratio` is the percentage chance, 0 to 100 (default 50), that a new sound
  comes from `samples_path` instead of `vsts_path` when both are loaded. Only one of
  them plays, and MIDI reaches only that one: note-ons trigger drum samples only
  while a drum sound is drawn, and reach the plugin only while a VST preset is.
- `random_scale` is 1 to draw one of the named scales of Western music and a key to
  root it in at random when the instance starts, and 0 (default) for none. Note-ons,
  note-offs and aftertouch are moved to the nearest pitch of that scale as the MIDI
  input arrives, so the sine synth, the drum samples, the VST and the MIDI output only
  hear notes from it. The scale and its pitches are printed at startup. Every instance
  with `random_scale` set to 1 plays the one scale of the session: the first to draw
  one gives it to the others, instances that are already running included, and an
  instance started later takes that scale instead of drawing its own.
- `pitchbend` is 1 (default) to pass incoming pitch bends through, and 0 to ignore
  them: a dropped bend reaches neither the sound, the MIDI output nor the console stream.
- `taste` holds, in whole seconds, how long each drum sample and each preset of
  each plugin has sounded above -60 dBFS. A second counts in full if the sound peaked
  above the gate anywhere in it. Every entry starts at 1; `new sound` draws by
  weighted lottery with one ticket per second of taste, from one pool of every preset
  of every plugin that the song does not already have, and once per MIDI note over the
  drum samples. Samples are keyed by their path under `samples_path`, presets by the
  plugin's file name, e.g. `Dexed.dll`, then their 1-based number and `+0` octave
  offset, e.g. `"2/+0"`. The instance writes the session's totals back into the
  settings file when it closes.

The sine synth stays off in this mode; the loaded instrument is the sound source.
A key that is not an existing folder is logged and ignored.

A folder is mixed onto the selected outputs with no ASIO input monitoring unless
`--in` is given. Files of any channel count play on all outputs, wrapping when there
are more outputs than file channels, and each file's sample rate is converted to the
driver's rate. `.wav`, `.wave`, `.aif`, `.aiff`, `.flac`, `.mp3`, `.ogg` and `.oga` files are
picked up, and each one is decoded as WAV, AIFF, FLAC, MP3 or Ogg Vorbis by its content
rather than its extension.

Before a stems instance plays anything it archives the project into a `[versions]`
folder beside the stems folder, named after the time the instance started, e.g.
`[versions]\2026-11-20-00-41-59.zip`. The archive holds the stems folder, the sibling
`song.json` and the master mix from the project folder, so it holds the state the
instance started from. After saving a new archive, it checks the other archives in
`[versions]` and removes each stem entry whose bytes match a stem in the new archive, and the master mix when its bytes match the master mix in the new archive.
Only a stems instance started from the exe itself, by a
double-click or a stems folder dropped onto it, archives; the one an instrument
instance starts for a new project's first take does not.

## Loop recordings

The instance playing a folder sends a loop start cue to every other running instance
when its stems start and each time they loop. An instance started while a stems
instance is already playing records at once, and its first pass holds the negative of
the milliseconds since that stems instance last looped, so it is never further back
than one loop of the stems; every later pass is the milliseconds since the recording
instance started. An instance started before the stems instance begins at the palette's
first cue instead, its first pass at zero. The take, a
mono mix of the outputs, streams into the `[palettes]` folder beside the stems folder as
`palette_YYYY-MM-DD-HH-MM-SS.wav`, 16-bit PCM, and
`passes_YYYY-MM-DD-HH-MM-SS.txt` with one `index, milliseconds loop-start;` line per
pass, where the third number is the song's saved `loop` start in milliseconds, or `1.`
when that start is 0 or the song has no `loop`. The take ends, and its files are completed,
when the stems instance exits or the recording
instance is closed. Closing with the console's own close button is handled too, since
the program waits for the files before it lets Windows end it.

Every take also gets a `sounds_YYYY-MM-DD-HH-MM-SS.txt` beside it. An instrument take
records one `index, milliseconds number mode;` line for the sound it started with and
each `new sound`, timed from the take's start; `mode` is `samples` for a drum sample
set and `synth` for a VST preset. Every running instance shares one numbered list of
sounds, so a number identifies a drum sample set or VST preset in every take, and the
console prints the number with the description. Every drawn sound takes the next
number, so a draw never jumps back to an older sound; a VST draw never picks a
VST/preset combo already in the shared sound list. A take with no sound applied gives
its input channel as the number and its audio device as the mode, e.g.
`0, 0.000000 1 Focusrite USB ASIO;`.

Beside `[palettes]` the song has a `song.json`, holding every shared sound keyed by its
number (`"3": "16 drum samples, seed 41290318"`) and the number of the sound each
instrument was last on. It also holds a `"random_scale"` object such as
`{ "scale": "Dorian", "key": "D" }` once a scale was playing during the song, which
every instance with `random_scale` set to 1 takes over when the song is started again.
A song written before the rename stores the key as `root`, and that is read when
`key` is absent.
It also holds the song's `"transcript"` of the patterns in it: each entry names the
sound the take entered as and gives the pattern's start and end in song milliseconds on
one pass. A pattern that enters clears colliding entries over the cleared incumbent
span, then trims colliding entries at its edges, splits one it covers in the middle
into two entries, and removes one it fully covers.
The stems instance reads it when the project opens, and it is written with every other
change.
Every running
instance writes it when its sound changes and when it closes, so the order the
instruments and the stems instance are closed in makes no difference, and an instrument
that has already closed still has its sound saved. An instance started on a song with a
`song.json` takes those sounds as the numbering, replacing whatever list the session
already held, and sets every instrument to its saved sound: instruments that are already running take it on when the stems instance
starts, and instances started later begin on it. A drum sound keeps the seed that draws
its sample set, so it comes back the same. Closing a stems instance also writes a mix of
every stem in its folder into the project folder, mixed and peak-normalized to 1, named
after the project folder itself, e.g.
`2026-11-20-00-41-59.wav`. A copy of it goes into `D:\[Library]\[Audio]\[Works]`
as well, when that folder exists. A song with `"export": 0` writes neither file;
without the key both are written as before, and a `0` is kept when the file is written
back. A `"loop"` key holds two floating-point seconds, the start and the end of the
chosen loop; when it is valid the stems play that loop only. Both ends round inward onto
segment lines of the song segment, counted backwards from zero before the origin, so a
loop may start before the stems or end past them and hold the outer parts as silence. If
the loop is too short to round inward, the ends round outward instead.
Patterns are rated and cut the same with or without a loop. Each
loop return crossfades each stem individually, blending the start of the next pass with
the audio after the loop end using the dynamic fade lengths of `crossfade.c`, so the loop
timing stays unchanged; a song without `loop` crossfades with the silence after its end. A take that starts before
the origin pads every existing stem so the earliest stem starts at origin 0, and moves
the loop points with the origin. The running stems instance takes
the moved loop and origin too, and every other instance reads the loop back before it
saves.

`--list` prints every installed ASIO driver and every MIDI input device.

In instrument mode, left-click anywhere in the console to move up to the next shared
sound, or to draw a new one when it is already on the highest, and right-click to move
back down to sound 1. Tab and 1 do the same as left and right click, whichever window has
the focus. A step skips the sounds the instance would never draw itself: at a
`samples_ratio` of 100 a drum instance steps over the VST presets, at 0 a VST instance
steps over the drums, and stepping up past the highest still draws a new sound. A new
sound comes from `samples_path` or `vsts_path` by `samples_ratio`.

## Rating and stems instances

Every instance runs the cumulative flux analyzer on a thread of its own: a 12 s
buffer of 1 ms frames, four bands and a lag histogram. An instance playing
a folder makes each class/sound its stems collide into a member — every take of one
device, every preset of one sound number and every drum sample set — so the takes of
one member are scored as one voice; an instance without one running is a single member
of its own audio; an instrument jamming into a stems instance adds the classes of the
stems it plays. Every member is its own solo group: its own analyzer keeps its own
accumulated flux history, its own self-similarity lag curve histogram gives its
segment, and it is scored and cuts patterns the same as an instrument's own take. Every
member shares one frame clock. The stems are also summed into one song stream for the
song lag curve on stems reports and the loop point; there is no group accumulated
buffer. A member stays for the song once it joins: a stem that leaves the folder drops
out of its member, which plays silence, until its class/sound returns, and the
members go with the song.

Every member's segment is read from its own lag curve histogram, and the module's
segment is rounded to the nearest millisecond before the app uses it, so the grid, the
patterns and the reports all use that whole-millisecond length. The song stream's lag
curve histogram gives the song segment, which sets the loop point and is shown on stems
reports.

The console's last line shows the segment and the rating, e.g.
`segment 2000 ms  rating 0.000000`, with `O` after the rating while the instance is
recording. A stems instance shows the song segment and its first member's rating; its
members walk their own grids and cut patterns. The rating is the mean score of the
peaks inside the last segment rated,
the same number an instrument report's segment boxes show, and it changes only when
the next segment's far line is reached; the segment is the densest window of its lag
curve histogram. A new sound frees this instance's own analyzer
and adds it again, so the rating starts over from silence, and the take it was cutting
is finished and sent through the crucible instead of being dropped.

The self-similarity module still runs beside the analyzer: its 1150 frames of 10.43 ms
and its lag curve from 501 ms to 11.48 s are the lag curves and histograms the reports
draw. Each member's lag curve histogram gives its segment and cuts its patterns; the
song stream's gives the song segment and is the song lag curve on stems pages. Its own
rating and score are read by nothing.

An instrument records the spans its own patterns cover, and a pattern that holds a
whole segment or more carries its pattern rating into the crucible. The challenger is the
finished pattern. Every colliding stem in the song is cut again from its audio by a solo
analyzer faster than real time, with the same segment, peak scoring and pattern cutting
as an instrument member; the result is cached until the stem file changes. The
incumbent span is the union of the challenger's span and every redetermined incumbent
pattern that overlaps it. The incumbent span's span rating is the mean of its segments'
pattern ratings: each segment of an incumbent pattern counts once with that pattern's
pattern rating, and a segment with no pattern rating is N/A and does not count. The
challenger enters when its pattern rating is higher than the incumbent span's span
rating; when no incumbent pattern overlaps its span it enters freely. When the
challenger span holds no audio above the silence floor in every colliding stem, the
challenger enters at once without a re-cut or contest.

The pattern that enters first clears the incumbent span's audio from the member's stem,
crossfaded from its first sample and backwards from its last, then writes its audio over
its pattern span with the same crossfades at both ends, and is added to the transcript
with its start and end in song milliseconds on one pass. With a loop active, the take is
clipped to the segment-rounded loop points and crossfaded in on both ends without
clearing the incumbent span first. Every member, instrument or stem, cuts patterns with
its own solo group.

The crucible runs in its own process, one per song, with its own console and log. A solo
instance with no song has its own worker until the first take makes a project. Instances
send finished takes to the worker over a local connection and keep it open while they
run. The worker queues them in arrival order, uses one cache for the song, and continues
after the instances close. It exits when its queue is empty and every instance
connection is closed. If it crashes, queued takes are lost; the next take starts a new
worker. Its console positions itself with the instance consoles. It writes
`crucible-YYYY-MM-DD_HH-MM-SS.log` in the program's `[logs]` folder and copies it into
the song's report folder when it exits.

Closing that instance discards the take in progress instead of writing it as a project
of its own. With no stems instance running, each written pattern becomes a project of
its own, to
`D:\[Library]\[Audio]\[Works]\[Projects]\[YYYY-MM-DD-HH-MM-SS]\[stems]`, after which
a `restless_virtuoso.exe` is started on that folder. A stem is named after the sound
that played it, e.g. `3 16 drum samples.wav`, or after its input channel and audio
device when it has no sound, e.g. `1 Focusrite USB ASIO.wav`. A take recorded while a
stems instance runs joins the one stem of its member after the incumbent span is
cleared and the challenger is written with crossfades at both ends, and is placed from
the loop point of the pass it overlaps most, as the song builder places a pattern in its
pass, so the audio lands where it was played in the song. Every stem the member has is
merged, so a project that already holds many stems for one member leaves one stem when
its next take enters. Colliding stems already on disk are merged into one stem as soon as
they are found, when a folder is opened or before a take is contested, keeping stems at
different sample rates apart. That placement is leading silence in the stem's own file:
the take is written with the silence before it. A folder with stems keeps its origin at
the start of the stems, so existing stems are not shifted and leading silence in a folder
stays until a take clears the earliest sound; then the leading silence is trimmed from
every stem and the origin moves to the next sound. A take that starts before the origin
pads every stem so the earliest stem starts at origin 0, and the loop points move with
it. A new folder sets its origin at the first stem's first sound. The song's length
is its longest stem. The loop waits for the next bar line of the segment in play, so the song
holds the gap as silence and returns to the top on a line, and the console's progress
bar shows the length of a pass, the song's length rounded up to that segment. A take
with nothing above the noise floor is not written.

An instance playing a folder puts a bar of the loop before its segment, e.g.
`[=========---------------] 0:12/0:32 segment 2000 ms`: the play position in the pass
over the pass's length, in minutes and seconds.

## Reports

Each instance writes its own reports from the module that rates it, so no separate
report program is needed. It writes an interactive report for every member, named for
the member rather than the stem it plays, all linked from an `index.html`: a stems instance's members are its classes of sound, so every take of
one device is one page and its takes are one recording, and each page shows the stem
its member is playing. A member's take is one recording from the moment it first
exists to the song's end, so a member whose stems have all gone goes on writing
silence rather than losing its recording, and a report folder grows with the session.
The reports are written as the session plays: the take, the peaks, the envelopes,
the curves, the lines, the patterns and the histories all go to their files as they
are made. Closing finishes the last bytes, closes the files and moves them into place.
A report is a snapshot of the live analyzers, not a record of the crucible: a take still
in its queue, or one it accepts after the report closes, does not change the finished
report. The report keeps a page for every member that joins, not the first 64.
`--no-reports` leaves them out of a run; the module and the rating still run.

Reports go to the song's `[reports]` folder beside `[stems]` and `[palettes]`, in one
folder named by the date and time the first report of the run was opened. Instances
running together on the same song share that folder. The folder is made the first
time a song the instance belongs to is known, so an instance that starts on its own
still lands in that song's reports, even after that song's instance has gone. An instrument that plays into more
than one song leaves a report in each, writing the one it leaves as it moves on; a
session that never plays one writes beside the program instead, a minute after it
began or when it ends, whichever comes first. The song's folder holds one
`index.html` linking every finished report in it, the run's own logs and one folder per
instance: an instrument's is named after its device and input, which is the MIDI
device and channel or the audio device and input channel, and holds
its `report.html`, `report_data.js`, `buffers.js`, `history.js`, `peaks.js`, `phist_*.js`,
`penv_*.js`, `curve_*.js` and mono `recording.wav`; a stems instance's is `stems`,
holding the shared song `buffers.js` and `curve_*.js` and one folder per member with
the member's own files, including its own `buffers.js`, `history.js` and `curve_*.js`.
The member's `buffers.js` loads the shared song `buffers.js` and holds the member's own
solo lag curve histogram. `peaks.js` loads the member's peaks from `peaks_0001.js`
onward, so no single script grows past the browser's string limit. Each peak's history
is in a `phist_*.js` chunk, the flux envelopes in `penv_*.js` chunks and the curves in
`curve_*.js` chunks; the page loads only the chunks its playhead needs and releases the
ones it leaves, so a long session does not hold every buffer in memory at once. The
waveform is written as blocks of base64 floats. A take is written from the audio the
instance plays as it plays it, so it holds the passes of the song as they happened; a
stem muted because an instrument is playing its sound is recorded all the same.

An instrument instance reports the take it plays and nothing of the song it jams into,
which is the stems instance's. The take's sounds follow each other inside it, so they
share one report rather than each getting one of its own, and its audio is the take as
it played. On a stems page the shared song buffers are on the song group's clock; the
member's `reportData.start_ms` maps them onto its own take. Its own history is on its
own take's clock.

The member's segment is read from its own solo group's lag curve histogram, on an
instrument or a stems page. It sits over the top-left corner of the waveform graph,
reading `N/A` until the segment length is known, with `(pending x ms)` while the grid
waits on a new segment length. The five sections are the four-band flux panel, the
audio waveform with its player and a shaded band for each pattern, the segment
inspector, the accumulated history buffer, and the solo lag curve with its histogram
at the playhead. A stems page adds a sixth: the song lag curve with its histogram,
which gives the song segment and sets the loop point. On an instrument or a stems
page the shaded bands are the patterns the app cut on that member with its own solo
group. The flux panel
draws each band's flux and smoothed envelope over the 25 s around the playhead, with
an X at each peak and dashed lines at the far end of the analyzer's window and the
current moment; the band chosen in the drop-down is drawn in front and the others recede. A
segment box is the span between the member grid lines on the waveform, holds on its
badge the rating the app scored at its far line, or the mean of
its peaks when no line was scored there, and draws one
dashed hash per peak at
its time, colored and labeled with the score it earned, the newest peak behind the
playhead bold. Loop points inside the box are drawn as the same solid, heavier light-blue lines
as on the waveform. The history panel shows the buffer the newest peak was scored against,
with its lag histogram behind the curve and the gold line at the segment that peak's
own lag histogram reads; the qualifiers are that peak's own, and each snaps within
9 ms.
member page shows its own solo history buffer, written in its own `history.js`.
Everything follows the audio as it plays. The timeline is the take's
own, so it runs across the session's passes and every part sits at the point in the
take its audio was written. Each member walks its own independent grid by its solo
segment, with every dashed line one step after the last, so each dashed span matches
the segment in play. Loop points are arbitrary solid lines that do not move the grid.
A segment more than 49 ms from the length in play ends an active pattern and puts the
next line one new segment past the pattern's end; with no active pattern it moves the
next line to one new segment past the last line. A smaller drift moves the next line
and an active pattern's rating window and length with it. A pending segment shows
until its next line. When adding the next segment would lower a pattern's pattern
rating, the pattern ends and the next positive rating starts a new pattern on its
line. A pattern does not start when its step would reach into the last reported
pattern; it starts on the next line instead.

`reanalyze_report.exe`, beside the app and copied beside every report's `index.html`, reruns a report folder's recording as though
it were live, replaying its loop points and starting the analyzers over at each sound
change the old curves show. Drag a report folder onto it, pick ±9 ms, ±19 ms, ±29 ms or ±39 ms in
the dialog, and it writes a new report folder beside the old one named
`<report> (19 ms tolerance)`, with the title given the same suffix. Every qualifier
snaps within that hard tolerance of its original lag, and the recording is analyzed
again for the peaks, envelopes, histories, lines, ratings and patterns. The new page
records the hard tolerance in `reportData.hard_tolerance_ms`.

`stem_loop_player.py`, at the repository root and copied beside every report's
`index.html`, plays the song's stems and saves the chosen loop to `song.json`.

The lag curve sections are the self-similarity module's twelve-second lag curve and
histogram at the playhead. Section 5 is the member's own solo lag curve, whose gold
band marks the segment that cuts its patterns; on a stems page section 6 is the song
lag curve, whose gold band marks the song segment that sets the loop point. All of it
comes from the report's own buffers, and the histogram is kept once a second as the
module counts it. The waveform holds a min/max pair every two milliseconds for the
whole take, so a segment draws its own detail.

## Notes

- 64-bit Windows only; ASIO drivers are loaded in-process, so the driver must be 64-bit.
- Supported ASIO sample formats: `Int16LSB`, `Int24LSB`, `Int32LSB`, the 16/18/20/24-bit
  aligned `Int32LSB` variants, and `Float32LSB`. Big-endian formats are rejected.
- ASIO is exclusive: close your DAW before starting the monitor.
- The synth is a 16-voice sine with a short attack/release, mixed onto the first two
  selected outputs; `--no-synth` leaves MIDI input to the MIDI thru path only.
- Changing the sample rate or buffer size in the control panel reopens the buffers
  automatically.
- The master output is scaled by the Windows master volume, re-read while running, and limited on the way to the outputs: a frame above full scale turns every output down by the one gain its loudest channel needs, and the gain returns over 50 ms, so stacked stems cannot clip the monitor. The take, the rating and the recording keep the unlimited sum.
- Every sound is auto gained: its gain is the difference between the loudest sample it has played this session and 1.0, so a quiet sound is lifted and a hot one is turned down. Each MIDI sound keeps its own peak and an ASIO input keeps one for the session. The gain is applied where the audio is produced, so the monitor and the takes both hear it. It is not saved. A block at or below the -60 dBFS noise floor is gated to digital silence before the gain and the analyzers see it, so an idle device is neither lifted nor mistaken for sound; the gate opens over a 1 ms attack and closes over a 49 ms release, so crossing the floor never steps.
- A MIDI input that fails to open is retried, then reported with the Windows error code,
  its device name and driver version, and whether it opens without a callback.
- Every run writes a new `restless_virtuoso-YYYY-MM-DD_HH-MM-SS.log` into the `[logs]` folder next to the exe with startup stages, every plugin call with its thread and timestamp, when plugin processing starts or resumes after a gap, the first call of each host callback, and errors. Whatever the plugins print goes into the same log, timestamped beside the host's lines: stdout as `plugin out:`, stderr as `plugin err:` and `OutputDebugString` as `plugin debug:`. When reports are on, the run's log is copied into the instance's report folder when its reports are written, and refreshed once more as the instance exits. The crucible worker writes its own `crucible-YYYY-MM-DD_HH-MM-SS.log` in the same `[logs]` folder and copies it into the song's report folder when it exits.
- At startup, the program's logs older than 7 days are moved to the Recycle Bin.

## Glossary

The words the code, reports and logs use. Use each with this meaning and no other.
Three of them are about timing and are never interchangeable: **pattern span**,
**song placement**, and **stem collision**, which compares no time at all.

- **Challenger pattern** — the finished pattern a member sends to the crucible. It is
  already cut, so its pattern rating is known, and that is also its span rating because
  the pattern is its whole span. It competes with that rating against the incumbent
  span's span rating.
- **Correlation** — the member's 501 ms context against the group's 501 ms context with
  the member's own window removed, a cosine from −1 to 1. It decides nothing.
- **Crucible** — the decision that a finished pattern enters the song. Every colliding
  stem is cut again from its audio by a solo analyzer faster than real time, with the
  same segment, peak scoring and pattern cutting as an instrument member, and the
  result is kept until the stem file changes. The incumbent span is the union of the
  challenger's span and every redetermined incumbent pattern overlapping it. The
  challenger enters freely when no incumbent pattern overlaps its span, or when its
  pattern rating is higher than the incumbent span's span rating. An entering
  challenger clears the whole incumbent span's audio from the member's stem with
  crossfades at its first and last sample, writes its own audio over its pattern span
  with the same crossfades, and is added to the transcript. With a loop active, the
  take is clipped to the segment-rounded loop points and crossfaded in on both ends
  without clearing the incumbent span first.
- **Cue** — the loop start a stems instance sends every other instance when its stems
  start and each time they loop; a take's `offset` is measured from it.
- **Dynamic crossfade** — the crossfade `crossfade.c` makes between two signals. Each
  signal has a ramp whose fade length follows its own peak amplitude: the envelope
  rises at once to a higher absolute sample and decays toward the sample over the low
  length (`999000 / rate` ms), and the fade length is the envelope times the high
  length, held between the low and high lengths. The fade factor is the distance
  between the ramp's toggle and its elapsed progress over that length, clipped to 0
  and 1, and one ramp fades out while the other fades in with the opposite toggle.
  `crossfade_process` sums the two ramps and starts the next fade when both finish and
  the control changes. A loop return crossfades each stem individually with a dynamic
  crossfade of its audio after the loop end into its loop start.
- **Frame** — one 10.4348 ms step of the self-similarity module's matrix; the 1150 it
  holds are twelve seconds of audio. The cumulative flux buffer is 1 ms a sample.
- **Group** — the analyzers sharing one frame clock, and the only thing a member is a
  member of. Every member keeps its own accumulated history as a solo group. The stems
  are also summed into the group song stream, which has no accumulated flux history.
- **Group song** — every stem summed into one stream, scored by the self-similarity
  module beside the members. It has one lag curve, peak lag, histogram and segment, and
  no correlation. Its lag curve and histogram are the stems page's song lag curve, and
  its segment sets the loop point.
- **Histogram** — the cumulative flux lag histogram: 12001 bins, one per millisecond of
  the 12 s buffer, holding every lag the buffer's high point has read. Each member's
  own analyzer keeps its own; there is no group accumulated one. The self-similarity
  histogram (1054 bins) is the lag curve histogram, and the segment is read from it. A
  peak lag enters it only when the lag curve on each side of the peak falls to a valley
  and rises again.
- **Lag** — one diagonal of the matrix, from 501 ms (`SS_LO = 48` frames) to 11.48 s
  (`SS_HI = 1101` frames): how far back a repetition is looked for.
- **Lead** — the silence before a take in its own file, placed from the loop point of
  the pass the take overlaps most.
- **Member** — one analyzer instance inside a group: one stream the analyzers score.
  A member exists only in a group. The instance's own take is one member, and each
  class/sound of a folder's stems is another. Each member is its own solo group for
  scoring, pattern cutting and its report.
- **Origin** — time zero in the stems' files. A folder with stems keeps origin 0 unless
  a take clears the earliest sound, which trims the leading silence from every stem, or
  starts before the origin, which pads every stem; an empty folder sets origin at its
  first stem's first sound.
- **Own curve, cross curve** — the self-similarity rating read as a curve, and the
  correlation read as one. A member `δ` late peaks its cross curve at `τ = δ`.
- **Pass** — one loop of the song, from `k · cue->length` to `(k + 1) · cue->length` in
  session milliseconds. `cue->length` is the song's length rounded up to the segment in
  play, so a pass ends on a bar line and holds the gap before it as silence.
- **Pattern** — a span of recorded time made of whole segments, cut by the app from the
  segment ratings on a member, instrument or stem. Its rating is its pattern rating.
- **Pattern end** — the end of a pattern's span, its actual endpoint, not the later line
  whose rating makes the app decide not to extend the pattern. Say the decision to end
  the pattern for that later line.
- **Pattern rating** — the smallest segment rating of a pattern times its current
  total length in seconds. Adding a segment that would lower it ends the pattern. It is
  the rating a challenger pattern competes with.
- **Pattern span** (`PatternSpan`) — the session frames a member's pattern covers. A
  challenger's span is compared in `recording_finish` with the redetermined incumbent
  patterns to form the incumbent span.
- **Peak lag** — the lag of the newest self-similarity lag curve's highest slot,
  sampled every 100 ms. The segment is the densest window of the lag curve histogram,
  not this.
- **Rating** — the usual rating, and the default meaning of the word: the mean score of
  the peaks inside one segment. It says how firmly a member repeats, and it cuts the
  member's patterns when the segment's far line is reached. A pattern's rating is its
  pattern rating; a span's rating is its span rating.
- **Report** — the per-member pages an instance writes: `report.html`,
  `report_data.js`, `buffers.js`, `history.js`, `peaks.js` with its `peaks_*.js`,
  `phist_*.js`, `penv_*.js` and `curve_*.js` chunks, and the member's `recording.wav`.
- **Score** — one cumulative flux peak's total score, from the qualifiers it read. The
  self-similarity score (a cell's cosine) is read by nothing.
- **Segment** — the centre of mass of the densest window of the lag curve histogram,
  whose width is 3.9% of the lag it is centred on. Every member's is read from its own
  solo group's lag curve histogram. The group song's segment sets the loop point and is
  shown in the song lag curve on stems pages.
- **Silence floor** — the −60 dBFS gate. A block at or below it is digital silence, and
  a take with nothing above it is not written.
- **Solo, recitation, jamming** — the three group types, named by the members they
  hold. *Solo* (`GROUP_SOLO`) holds the one member of the instance's own take, with no
  folder. *Recitation* (`GROUP_RECITATION`) holds one member per class/sound of the
  folder's stems and holds no own take, so it is the song and records nothing; its
  group song stream gives the song lag curve. *Jamming* (`GROUP_JAMMING`) holds the own
  take plus one member per class/sound of the stems it plays into the running song, and
  records the patterns it plays. Every member is scored and cuts patterns as its own
  solo group.
- **Song placement** — where a written stem's audio sits in the song, `lead + begin −
  origin` to `lead + end − origin`, held as leading silence in the file rather than as
  a number anywhere.
- **Span rating** — the mean of the pattern ratings of the segments in a span: each
  segment inside a pattern counts once with that pattern's pattern rating, and a
  segment with no pattern rating (N/A) does not count. Only segments with numeric
  values contribute. A challenger pattern's span rating is its pattern rating; an
  incumbent span's span rating is what the challenger competes against.
- **Stem** — one WAV in `[stems]`, named `<number> <sound>.wav`, and one voice of the
  song.
- **Stem collision** (`stems_collide`) — whether two stem names are one voice: every
  drum sample set with every other, a VST preset with the same sound number, an audio
  take with a take of the same device input. It reads names, never time.
- **Take** — the audio one instance records between a pattern starting and finishing;
  it becomes a stem when the crucible writes it.
- **Transcript** — the song's record of the patterns in it: each entry is the sound
  the take entered as and the pattern's start and end in song milliseconds on one pass,
  from the song's origin. A pattern that enters clears colliding entries over the
  cleared incumbent span, then trims colliding entries at its edges, splits one it
  covers in the middle into two entries, and removes one it fully covers. It is saved
  in `song.json` as `"transcript"` and read back when a project opens. Its entries do
  not decide the incumbents; the crucible cuts the colliding stems again for that.
