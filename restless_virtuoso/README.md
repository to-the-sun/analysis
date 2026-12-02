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
  only switches the preset of an instance that is already there.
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
- `taste` holds, in whole seconds, how long each drum sample and each preset of
  each plugin has sounded above -60 dBFS. A second counts in full if the sound peaked
  above the gate anywhere in it. Every entry starts at 1; `new sound` draws by
  weighted lottery with one ticket per second of taste, from one pool of every preset
  of every plugin, and once per MIDI note over the drum samples. Samples are keyed by
  their path under `samples_path`, presets by the plugin's file name, e.g. `Dexed.dll`,
  then their 1-based number and `+0` octave offset, e.g. `"2/+0"`. The instance writes
  the session's totals back into the settings file when it closes.

The sine synth stays off in this mode; the loaded instrument is the sound source.
A key that is not an existing folder is logged and ignored.

A folder is mixed onto the selected outputs with no ASIO input monitoring unless
`--in` is given. Files of any channel count play on all outputs, wrapping when there
are more outputs than file channels, and each file's sample rate is converted to the
driver's rate. `.wav`, `.wave`, `.aif`, `.aiff`, `.flac`, `.mp3`, `.ogg` and `.oga` files are
picked up, and each one is decoded as WAV, AIFF, FLAC, MP3 or Ogg Vorbis by its content
rather than its extension.

Before a stems instance plays anything it archives the project into a `[versions]`
folder beside the stems folder, named after the master mix, e.g.
`[versions]\2026-11-20-00-41-59.zip`. The archive holds the stems folder, the sibling
`song.json` and the master mix from the project folder, plus the copy of it in
`D:\[Library]\[Audio]\[Works]` under `[Works]` when that exists. An archive already
there under that name is replaced, so it always holds the state the instance started
from. Only a stems instance started from the exe itself, by a double-click or a stems
folder dropped onto it, archives; the one an instrument instance starts for a new
project's first take does not.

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
`passes_YYYY-MM-DD-HH-MM-SS.txt` with one `index, milliseconds 1.;` line per pass. The
take ends, and its files are completed, when the stems instance exits or the recording
instance is closed. Closing with the console's own close button is handled too, since
the program waits for the files before it lets Windows end it.

Every take also gets a `sounds_YYYY-MM-DD-HH-MM-SS.txt` beside it. An instrument take
records one `index, milliseconds number mode;` line for the sound it started with and
each `new sound`, timed from the take's start; `mode` is `samples` for a drum sample
set and `synth` for a VST preset. Every running instance shares one numbered list of
sounds, so a number identifies a drum sample set or VST preset in every take, and the
console prints the number with the description. A drawn sound always takes the next
number, even when its preset is already in the list, so a draw never jumps back to an
older sound. A take with no sound applied gives its input channel as the number and
its audio device as the mode, e.g. `0, 0.000000 1 Focusrite USB ASIO;`.

Beside `[palettes]` the song has a `song.json`, holding every shared sound keyed by its
number (`"3": "16 drum samples, seed 41290318"`) and the number of the sound each
instrument was last on. It also holds a `"random_scale"` object such as
`{ "scale": "Dorian", "key": "D" }` once a scale was playing during the song, which
every instance with `random_scale` set to 1 takes over when the song is started again.
A song written before the rename stores the key as `root`, and that is read when
`key` is absent.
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
as well, when that folder exists.

`--list` prints every installed ASIO driver and every MIDI input device.

In instrument mode, left-click anywhere in the console to move up to the next shared
sound, or to draw a new one when it is already on the highest, and right-click to move
back down to sound 1. Tab and 1 do the same as left and right click, whichever window has
the focus. A step skips the sounds the instance would never draw itself: at a
`samples_ratio` of 100 a drum instance steps over the VST presets, at 0 a VST instance
steps over the drums, and stepping up past the highest still draws a new sound. A new
sound comes from `samples_path` or `vsts_path` by `samples_ratio`.

## Rating and stems instances

Every instance sends the audio it plays through the cumulative flux analyzer on a
thread of its own, with the 15 s window, four bands and cumulative score history the
offline tools use. An instance playing a folder runs one analyzer per stem it plays;
an instance without one running runs a single analyzer over the audio it plays. The
analyzers of an instance share one group buffer, so their scores accumulate together
and give the instance one rating: the average of the scores from the last 15 s of
audio, rolling. In an instrument instance a new sound clears the 15 s of scores behind
the rating, so the rating starts over from zero while the analyzers keep running. The
console's last line shows it and replaces it as it changes,
beside a `score`: the last 100 ms of scores, but from the instance's own side only —
its stems when it plays a folder, its own audio when it has an analyzer of it. When
that window holds no scores the score keeps the last value it showed, since a gap is
no measurement rather than a drop to zero. An instrument instance recording a take puts
`O` after its rating. Every instance shows the current bar length of its group before the
rating, in milliseconds, e.g. `bar 2000 ms`: the high point of the group's cumulative
history averaged every 99 ms, which the analyzer gives as a time in the past and so is
shown as its absolute value.

An instance playing a folder publishes its rating as the recitation rating. An
instrument instance with one running adds one analyzer per stem that instance plays,
leaving out the stems whose sounds collide with the one it is playing, and all of them
share a second group buffer with its own analyzer, so their scores together give it a
separate jamming rating. It then records while the jamming rating is above the
recitation rating, and its takes are written into that instance's `[stems]` folder.
Closing that instance drops the take in progress and its memory instead of writing it
as a project of its own, and the instrument leaves its jamming group: its stem
analyzers go and the 15 s of scores behind the rating are cleared, so the rating
starts again from zero.
With no stems instance running it records while its own rating is above zero, and each
take is written to
`D:\[Library]\[Audio]\[Works]\[Projects]\[YYYY-MM-DD-HH-MM-SS]\[stems]`, after which a
`restless_virtuoso.exe` is started on that folder. A take is named after the sound that
played it, e.g. `3 16 drum samples.wav`, or after its input channel and audio device
when it has no sound, e.g. `1 Focusrite USB ASIO.wav`, and one recorded while a stems instance runs is
placed from the loop point of the pass it overlaps most, as the song builder places a
pattern in its pass, so the audio lands where it was played in the song. That placement
is leading silence in the stem's own file: the take is written with the silence before
it, and every stem is aligned to the earliest sound in the song, so a take that starts
before the others pads them back and a stem that had the earliest sound lets the rest
move forward when it goes. The song's length is its longest stem, which the console's
progress bar follows. A take with nothing above the noise floor is not written, and one
shorter than the bar its instance sees is dropped first.

An instance playing a folder puts a bar of the loop before its rating and score, e.g.
`[=========---------------] 0:12/0:32 bar 2000 ms  rating 0.000000  score 0.000000`: the
play position in the song over the song's length, in minutes and seconds.

A WAV dropped into a folder that a stems instance is playing joins the others at the
next loop point, aligned with them rather than at the top of the song, and the console
prints its name and how many stems are playing. A stem whose file has gone stops
playing at that point and is named the same way, as `dropped`.

Stems collide as their sounds' modes do: every drum sample set collides with every
other, a VST preset only with the same sound number, and an `audio` take only with
another take of the same device input. A take whose active audio overlaps an
older stem it collides with deletes that file, and the stems instance drops it from
the loop. For the same reason a stems instance mutes every stem a sound an instrument instance is playing collides with, so
the live instance is the only voice of that sound, and plays them again when that
instance stops or changes sound. A running audio device does the same for the stems
recorded from its own input, and leaves the other devices' and inputs' stems playing.

## Reports

Each instance writes its own reports, from the analyzers that rate it, so there is
nothing to run alongside the app. It writes an interactive report in the style of the
`analyze` reports for every member of its group: one per stem of a stems instance, one
for the instrument itself otherwise, all linked from an `index.html`. The reports are
rewritten as the session plays and finished when it exits, so a session that ends
abruptly still leaves what it had reached. `--no-reports` leaves them out of a run;
the analyzers and the rating still run.

Reports go to the song's `[reports]` folder beside `[stems]` and `[palettes]`, in a
folder named after the instance. The folder is made the first time a song the
instance belongs to is known, so an instance that starts on its own still lands in
that song's reports, even after that song's instance has gone. An instrument that
plays into more than one song leaves a report in each, writing the one it leaves as
it moves on; a session that never plays one writes beside the program instead, a
minute after it began or when it ends, whichever comes first. A report folder holds
`report.html`, `report_data.js` and `buffers.js`, with the member's own mono
`recording.wav` beside them, and the run's own log beside the `index.html`. That take is
written from the audio the instance plays as it plays it, so it holds the passes of the
song as they happened; a stem muted because an instrument is playing its sound is
recorded all the same.

An instrument instance reports the take it plays and nothing of the song it jams into,
which is the stems instance's. The take's sounds follow each other inside it, so they
share one member rather than each getting a report of its own, and the audio played
before the take's palette opened is a member of its own, since the palette does not hold
it. The palette member plays the take's own palette file where the take wrote it, so the
report is of the palette as it is.

The top panel is the bar length taken from the average lag buffer, and the five sections
are the audio waveform with its player, the segment inspector whose segments are one bar
long, the group's accumulated history buffer, the group's average lag buffer, and the
take's own live self-similarity. The bar length and everything below it follow the audio
as it plays. The timeline is the take's own, so it runs across the session's passes and
every peak sits at the point in the take its audio was written.

The live panel compares the take with itself as it plays: a row is the newest moment's
similarity at every lag, one frame per pixel column, so a pattern that repeats shows a
band at its own lag, and the curve beneath it is the mean similarity on each lag's
diagonal with the lag it repeats at marked. It is built from the waveform pairs the
report already holds, a frame behind the playhead and never ahead of it, in a window
that rolls, so a report carries nothing more for it and a long session costs the same.

The group buffer shows the buffer as it stood at the peak most recently behind the
playhead, with that peak's score in the corner coloured the way analyze.exe colours it,
and marks the qualifiers it was scored on: a dashed line coloured by its score with the
score written beside it, inside the tolerance the peak snapped them within. The buffer
is the analyzer's own snapshot of the moment it scored that peak, so each mark sits on
the window's high point it was snapped to and its colour agrees with the mean line. Those
qualifiers are the analyzer's own, as it scored them: where each peak happened, where it
snapped to, and the score it earned against the buffer's mean at that moment, from +1 at
the window's high point through 0 at the mean to -1 at its low point, so a peak that
lands below the mean is negative. A member keeps its own most recent 300 peaks that
way, since its analyzer is the only one that scores its audio. The
segment inspector carries the peaks themselves, one for each band that peaked, so four
can coincide, each placed at its own moment in the take, and its average rating is the
average of their scores. The waveform holds a min/max pair every two
milliseconds up to 300,000 pairs, so a segment draws its own detail.

## Notes

- 64-bit Windows only; ASIO drivers are loaded in-process, so the driver must be 64-bit.
- Supported ASIO sample formats: `Int16LSB`, `Int24LSB`, `Int32LSB`, the 16/18/20/24-bit
  aligned `Int32LSB` variants, and `Float32LSB`. Big-endian formats are rejected.
- ASIO is exclusive: close your DAW before starting the monitor.
- The synth is a 16-voice sine with a short attack/release, mixed onto the first two
  selected outputs; `--no-synth` leaves MIDI input to the MIDI thru path only.
- Changing the sample rate or buffer size in the control panel reopens the buffers
  automatically.
- The master output is scaled by the Windows master volume, re-read while running.
- Every sound is auto gained: its gain is the difference between the loudest sample it has played this session and 1.0, so a quiet sound is lifted and a hot one is turned down. Each MIDI sound keeps its own peak and an ASIO input keeps one for the session. The gain is applied where the audio is produced, so the monitor and the takes both hear it. It is not saved. A block at or below the -60 dBFS noise floor is gated to digital silence before the gain and the analyzers see it, so an idle device is neither lifted nor mistaken for sound; the gate opens and closes over a short attack and release, so crossing the floor never steps.
- A MIDI input that fails to open is retried, then reported with the Windows error code,
  its device name and driver version, and whether it opens without a callback.
- Every run writes a new `restless_virtuoso-YYYY-MM-DD_HH-MM-SS.log` into the `[logs]` folder next to the exe with startup stages, every plugin call with its thread and timestamp, when plugin processing starts or resumes after a gap, the first call of each host callback, and errors. Whatever the plugins print goes into the same log, timestamped beside the host's lines: stdout as `plugin out:`, stderr as `plugin err:` and `OutputDebugString` as `plugin debug:`. When reports are on, the run's log is copied into the instance's report folder when its reports are written, and refreshed once more as the instance exits.
- At startup, the program's logs older than 7 days are moved to the Recycle Bin.
