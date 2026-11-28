"""Interactive reports for every running restless_virtuoso.exe.

Double-click this file. It finds every running instance, and every one that starts
while it runs, and reads the group buffer out of each instance's memory while it
plays, at the ratingScores symbol its linked exe carries. When an instance exits it
writes an analyze-style interactive report for each member of that instance's group:
one per stem of a stems instance, one for the instrument itself otherwise. Nothing
in the app changes; a stems instance's recordings are written while it plays and the
reports when it exits.

A members's report goes to the song's `[reports]` folder beside `[palettes]`, in a
folder named after the instance, with an `index.html` linking them all.
"""

import base64
import ctypes
import json
import os
import shlex
import struct
import sys
import time
import traceback
import wave
from array import array
from ctypes import wintypes
from urllib.parse import quote

# The field layout of SharedTransientBuffer, the group buffer the analyzers share.
VALUES = 15001
LAG_OFFSET = VALUES * 8 + 40
LAG_COUNT = LAG_OFFSET + VALUES * 8
GROUP_SIZE = LAG_COUNT + 8
SAMPLE_MS = 100
SNAPSHOT_MS = 1000

# Where a TransientAnalyzer keeps the peaks it has detected: per band a chain of
# nodes, each holding the frame its peak sits at and, PEAK_NEXT bytes on, the next.
# The group buffer only sums them, so this is the one place a member's peaks survive.
MAX_BANDS = 4
QUEUE_FILES = 1024
ANALYZER_HEADS = 420256
ANALYZER_FRAME_MS = 420320
ANALYZER_FRAMES = 420504
ANALYZER_BANDS = 420528
PEAK_NEXT = 120016
MAX_PEAKS = 4096
# A copy of a stem being rated: its track, then the analyzer listening to it. The
# struct grows with the fields the exe is built with, so each layout is tried against
# the stems the exe holds and the one that fits is the layout it was built with.
RATING_COPY_STRIDES = (48, 56)
TRACK_SIZE = 48
TRACK_SAMPLES, TRACK_FRAMES, TRACK_POSITION = 0, 8, 16
TRACK_CHANNELS, TRACK_RATE = 24, 28
POINTERS = {"own_address": "ratingOwn", "copies_address": "ratingCopies",
            "copy_count_address": "ratingCopyCount", "tracks_address": "stems",
            "stem_files_address": "stemFiles"}
SNAPSHOT_CAP = 1800
BUCKETS = 1500                # the least a report's waveform holds
BUCKETS_PER_SECOND = 500      # one min/max pair every two milliseconds
MAX_BUCKETS = 300000
AUDIO_EXTENSIONS = (".wav", ".wave", ".aif", ".aiff", ".flac", ".mp3", ".ogg", ".oga")

HERE = os.path.dirname(os.path.abspath(__file__))

PROCESS_QUERY_INFORMATION = 0x0400
PROCESS_VM_READ = 0x0010
TH32CS_SNAPPROCESS = 0x00000002
FILE_MAP_READ = 0x0004
STILL_ACTIVE = 259
INVALID = (None, -1, 0xFFFFFFFFFFFFFFFF)
CUE_NAME = "Local\\RestlessVirtuosoLoopCue2"


class PROCESSENTRY32W(ctypes.Structure):
    _fields_ = [("dwSize", wintypes.DWORD), ("cntUsage", wintypes.DWORD),
                ("th32ProcessID", wintypes.DWORD), ("th32DefaultHeapID", ctypes.c_size_t),
                ("th32ModuleID", wintypes.DWORD), ("cntThreads", wintypes.DWORD),
                ("th32ParentProcessID", wintypes.DWORD), ("pcPriClassBase", wintypes.LONG),
                ("dwFlags", wintypes.DWORD), ("szExeFile", wintypes.WCHAR * 260)]


class LoopCue(ctypes.Structure):
    """The mapping a stems instance publishes so the others follow its loop."""

    _fields_ = [("seq", wintypes.LONG), ("qpc", ctypes.c_longlong), ("pid", wintypes.DWORD),
                ("folder", wintypes.WCHAR * 1024), ("stems", wintypes.WCHAR * 1024),
                ("stems_count", wintypes.LONG), ("generation", wintypes.LONG),
                ("closing", wintypes.LONG), ("recording", wintypes.LONG),
                ("length", ctypes.c_double)]


if os.name == "nt":
    kernel32 = ctypes.WinDLL("kernel32", use_last_error=True)
    psapi = ctypes.WinDLL("psapi", use_last_error=True)
    ntdll = ctypes.WinDLL("ntdll")

    kernel32.CreateToolhelp32Snapshot.restype = wintypes.HANDLE
    kernel32.CreateToolhelp32Snapshot.argtypes = [wintypes.DWORD, wintypes.DWORD]
    kernel32.Process32FirstW.argtypes = [wintypes.HANDLE, ctypes.POINTER(PROCESSENTRY32W)]
    kernel32.Process32NextW.argtypes = [wintypes.HANDLE, ctypes.POINTER(PROCESSENTRY32W)]
    kernel32.OpenProcess.restype = wintypes.HANDLE
    kernel32.OpenProcess.argtypes = [wintypes.DWORD, wintypes.BOOL, wintypes.DWORD]
    kernel32.CloseHandle.argtypes = [wintypes.HANDLE]
    kernel32.ReadProcessMemory.argtypes = [wintypes.HANDLE, ctypes.c_void_p, ctypes.c_void_p,
                                           ctypes.c_size_t, ctypes.POINTER(ctypes.c_size_t)]
    kernel32.ReadProcessMemory.restype = wintypes.BOOL
    kernel32.QueryFullProcessImageNameW.argtypes = [wintypes.HANDLE, wintypes.DWORD,
                                                    wintypes.LPWSTR, ctypes.POINTER(wintypes.DWORD)]
    kernel32.GetProcessTimes.argtypes = [wintypes.HANDLE] + [ctypes.c_void_p] * 4
    kernel32.GetExitCodeProcess.argtypes = [wintypes.HANDLE, ctypes.POINTER(wintypes.DWORD)]
    kernel32.OpenFileMappingW.restype = wintypes.HANDLE
    kernel32.OpenFileMappingW.argtypes = [wintypes.DWORD, wintypes.BOOL, wintypes.LPWSTR]
    kernel32.MapViewOfFile.restype = ctypes.c_void_p
    kernel32.MapViewOfFile.argtypes = [wintypes.HANDLE, wintypes.DWORD, wintypes.DWORD,
                                       wintypes.DWORD, ctypes.c_size_t]
    kernel32.UnmapViewOfFile.argtypes = [ctypes.c_void_p]
    psapi.EnumProcessModules.argtypes = [wintypes.HANDLE, ctypes.POINTER(wintypes.HMODULE),
                                         wintypes.DWORD, ctypes.POINTER(wintypes.DWORD)]
    ntdll.NtQueryInformationProcess.argtypes = [wintypes.HANDLE, ctypes.c_uint, ctypes.c_void_p,
                                                ctypes.c_uint, ctypes.POINTER(ctypes.c_uint)]
else:
    kernel32 = psapi = ntdll = None


def image_path(handle):
    text = ctypes.create_unicode_buffer(32768)
    length = wintypes.DWORD(len(text))
    if not kernel32.QueryFullProcessImageNameW(handle, 0, text, ctypes.byref(length)):
        return None
    return text.value


def created(handle):
    times = [wintypes.FILETIME() for _ in range(4)]
    if not kernel32.GetProcessTimes(handle, *[ctypes.byref(t) for t in times]):
        return 0
    return times[0].dwHighDateTime << 32 | times[0].dwLowDateTime


def alive(handle):
    code = wintypes.DWORD()
    return bool(kernel32.GetExitCodeProcess(handle, ctypes.byref(code))) and code.value == STILL_ACTIVE


def module_base(handle):
    module = wintypes.HMODULE()
    needed = wintypes.DWORD()
    if not psapi.EnumProcessModules(handle, ctypes.byref(module), ctypes.sizeof(module),
                                    ctypes.byref(needed)):
        return 0
    return module.value


def instances():
    """The running instances, oldest first."""
    snapshot = kernel32.CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0)
    if snapshot in INVALID:
        return []

    entry = PROCESSENTRY32W()
    entry.dwSize = ctypes.sizeof(entry)
    found = []
    more = kernel32.Process32FirstW(snapshot, ctypes.byref(entry))
    while more:
        if entry.szExeFile.lower() == "restless_virtuoso.exe":
            handle = kernel32.OpenProcess(
                PROCESS_QUERY_INFORMATION | PROCESS_VM_READ, False, entry.th32ProcessID)
            path = image_path(handle) if handle else None
            if path:
                found.append((created(handle), entry.th32ProcessID, handle, path))
            elif handle:
                kernel32.CloseHandle(handle)
        more = kernel32.Process32NextW(snapshot, ctypes.byref(entry))

    kernel32.CloseHandle(snapshot)
    return sorted(found, key=lambda instance: instance[0])


def symbol_rva(path, name):
    """The RVA of a symbol, from the symbol table the linked exe keeps."""
    data = open(path, "rb").read()
    header = struct.unpack_from("<I", data, 0x3C)[0]
    _, _, _, table, entries, options, _ = struct.unpack_from("<HHIIIHH", data, header + 4)
    sections = header + 24 + options
    strings = table + entries * 18

    i = 0
    while i < entries:
        entry = table + i * 18
        if data[entry:entry + 4] == b"\0\0\0\0":
            offset = struct.unpack_from("<I", data, entry + 4)[0]
            end = data.index(b"\0", strings + offset)
            symbol = data[strings + offset:end].decode("ascii", "replace")
        else:
            symbol = data[entry:entry + 8].rstrip(b"\0").decode("ascii", "replace")
        if symbol == name:
            value, section = struct.unpack_from("<Ih", data, entry + 8)
            return struct.unpack_from("<I", data, sections + (section - 1) * 40 + 12)[0] + value
        i += 1 + data[entry + 17]
    return 0


def read(handle, address, size):
    buffer = ctypes.create_string_buffer(size)
    got = ctypes.c_size_t()
    if not kernel32.ReadProcessMemory(handle, ctypes.c_void_p(address), buffer, size,
                                      ctypes.byref(got)) or got.value != size:
        raise OSError("could not read %d bytes at 0x%x" % (size, address))
    return buffer.raw


def read_double(handle, address):
    return struct.unpack("<d", read(handle, address, 8))[0]


def pointer(handle, address):
    return struct.unpack("<Q", read(handle, address, 8))[0]


def integer(handle, address):
    return struct.unpack("<i", read(handle, address, 4))[0]


def analyzer_peaks(handle, analyzer):
    """The frames the analyzer's own peak list holds, and its frame count."""
    frames = struct.unpack("<q", read(handle, analyzer + ANALYZER_FRAMES, 8))[0]
    bands = min(MAX_BANDS, max(1, integer(handle, analyzer + ANALYZER_BANDS)))
    found = []
    for band in range(bands):
        node = pointer(handle, analyzer + ANALYZER_HEADS + band * 8)
        for _ in range(MAX_PEAKS):
            if not node or node % 8:
                break
            found.append(integer(handle, node))
            node = pointer(handle, node + PEAK_NEXT)
    return frames, found


def read_group(handle, address):
    """The group accumulated history and average lag buffers, as float32."""
    raw = read(handle, address, GROUP_SIZE)
    return (array("f", struct.unpack_from("<%dd" % VALUES, raw, 0)),
            array("f", struct.unpack_from("<%dd" % VALUES, raw, LAG_OFFSET)))


def command_line(handle):
    """The instance's command line, read from its PEB."""
    class Basic(ctypes.Structure):
        _fields_ = [("exit_status", ctypes.c_void_p), ("peb", ctypes.c_void_p),
                    ("affinity", ctypes.c_void_p), ("base_priority", ctypes.c_long),
                    ("pid", ctypes.c_void_p), ("parent", ctypes.c_void_p)]

    basic = Basic()
    returned = ctypes.c_uint()
    if ntdll.NtQueryInformationProcess(handle, 0, ctypes.byref(basic), ctypes.sizeof(basic),
                                       ctypes.byref(returned)) != 0:
        return ""
    if not basic.peb:
        return ""
    parameters = struct.unpack("<Q", read(handle, basic.peb + 0x20, 8))[0]
    length = struct.unpack("<H", read(handle, parameters + 0x70, 2))[0]
    if not length or length > 65536:
        return ""
    buffer = struct.unpack("<Q", read(handle, parameters + 0x78, 8))[0]
    return read(handle, buffer, length).decode("utf-16-le", "replace")


def display_name(handle):
    try:
        tokens = shlex.split(command_line(handle), posix=False)
    except (ValueError, OSError):
        return ""
    for token in tokens[1:]:
        token = token.strip('"')
        if token.startswith("-") or not token:
            continue
        name = os.path.basename(token.rstrip("\\/"))
        return os.path.splitext(name)[0] if name.lower().endswith(".json") else name
    return ""


def open_cue():
    mapping = kernel32.OpenFileMappingW(FILE_MAP_READ, False, CUE_NAME)
    if not mapping:
        return None
    view = kernel32.MapViewOfFile(mapping, FILE_MAP_READ, 0, 0, ctypes.sizeof(LoopCue))
    if not view:
        kernel32.CloseHandle(mapping)
        return None
    return ctypes.cast(view, ctypes.POINTER(LoopCue))


def audio_files(folder):
    try:
        names = os.listdir(folder)
    except OSError:
        return []
    return sorted(os.path.join(folder, name) for name in names
                  if name.lower().endswith(AUDIO_EXTENSIONS)
                  and os.path.isfile(os.path.join(folder, name)))


def envelope(data, seconds=0.0):
    """A min/max pair per bucket across 16-bit PCM frames, for the report graphs.

    The buckets are two milliseconds of audio apart so a segment of a couple of
    seconds has its own points, and the whole recording is capped so a long take
    stays a file the page can hold.
    """
    samples = array("h")
    samples.frombytes(data)
    if not samples:
        return [], []
    buckets = max(BUCKETS, min(MAX_BUCKETS, int(seconds * BUCKETS_PER_SECOND)))
    step = max(1, len(samples) // buckets)
    lows, highs = [], []
    for start in range(0, len(samples), step):
        chunk = samples[start:start + step]
        lows.append(round(min(chunk) / 32768.0, 4))
        highs.append(round(max(chunk) / 32768.0, 4))
        if len(lows) == buckets:
            break
    return lows, highs


def report_folder(instance):
    """Where an instance's reports go, named for when it started."""
    kind = "stems" if instance.stems_instance else "instrument"
    started = time.localtime(instance.started_wall)
    return os.path.join(instance.project or HERE, "[reports]",
                        "%s_%s_%d" % (time.strftime("%Y-%m-%d-%H-%M-%S", started),
                                      kind, instance.pid))


class StemRecorder:
    """One stem's audio, written as the instance plays it."""

    def __init__(self, folder, member, rate, lead):
        self.folder, self.member = os.path.basename(folder), member
        self.position = None
        os.makedirs(folder, exist_ok=True)
        self.wav = wave.open(os.path.join(folder, "recording.wav"), "wb")
        self.wav.setnchannels(1)
        self.wav.setsampwidth(2)
        self.wav.setframerate(rate)
        if lead > 0:
            self.wav.writeframes(b"\0\0" * int(lead * rate))

    def follow(self, handle, track):
        """Writes the frames the track has played since the last look."""
        samples = pointer(handle, track + TRACK_SAMPLES)
        frames, position = struct.unpack("<QQ", read(handle, track + TRACK_FRAMES, 16))
        channels = struct.unpack("<I", read(handle, track + TRACK_CHANNELS, 4))[0]
        if not samples or not frames or not channels or position > frames:
            return
        if self.position is None:
            self.position = position
            return
        if position >= self.position:
            self.write(handle, samples, channels, self.position, position)
        else:
            self.write(handle, samples, channels, self.position, frames)
            self.write(handle, samples, channels, 0, position)
        self.position = position

    def write(self, handle, samples, channels, first, last):
        count = last - first
        if count <= 0:
            return
        values = array("f")
        values.frombytes(read(handle, samples + first * channels * 4, count * channels * 4))
        mixed = values[0::channels]
        for channel in range(1, channels):
            mixed = array("f", [(a + b) * 0.5 for a, b in zip(mixed, values[channel::channels])])
        self.wav.writeframes(array("h", [int(max(-1.0, min(1.0, value)) * 32767)
                                         for value in mixed]).tobytes())

    def close(self):
        if self.wav:
            self.wav.close()
            self.wav = None


def read_recording(path):
    try:
        with wave.open(path, "rb") as wav:
            params = wav.getparams()
            data = wav.readframes(params.nframes)
    except (OSError, EOFError, wave.Error):
        return None, 0, 0.0
    if params.comptype != "NONE" or params.sampwidth != 2:
        return None, 0, 0.0
    seconds = params.nframes / float(params.framerate)
    return envelope(data, seconds), params.framerate, seconds


def write_js(path, name, value):
    with open(path, "w", encoding="utf-8") as file:
        file.write("window.%s=" % name)
        json.dump(value, file, separators=(",", ":"))
        file.write(";\n")


def encode(values):
    return base64.b64encode(b"".join(value.tobytes() for value in values)).decode("ascii")


def safe_name(text):
    cleaned = "".join("-" if char in '<>:"/\\|?*' else char for char in text).strip(" .")
    return cleaned or "member"


def fill_bars(bars):
    """Every bar a value, so the page can read the timeline by index alone."""
    known = [bar for bar in bars if bar]
    last = known[0] if known else 1000
    filled = []
    for bar in bars:
        if bar:
            last = bar
        filled.append(last)
    return filled


class Instance:
    """One running restless_virtuoso.exe, its group buffer and its members."""

    def __init__(self, pid, handle, path):
        self.pid, self.handle, self.path = pid, handle, path
        self.started = time.monotonic()
        self.started_wall = time.time()
        self.bars, self.ratings, self.snapshots = [], [], []
        self.next_snapshot = 0.0
        self.stems, self.project = None, None
        self.stems_instance, self.palette = False, None
        self.name = display_name(handle) or "instrument %d" % pid
        self.written = self.reported_error = False
        self.peak_member, self.peak_seen, self.peak_at = {}, {}, {}
        self.recorders, self.report_folder = {}, None

        base = module_base(handle)
        self.group = base + symbol_rva(path, "ratingScores")
        self.bar_address = base + symbol_rva(path, "ratingBar")
        self.rating_address = base + symbol_rva(path, "ratingValue")
        if not (base and self.group and self.bar_address and self.rating_address):
            raise LookupError("the group buffer is not in %s" % path)
        for name, symbol in POINTERS.items():
            setattr(self, name, base + symbol_rva(path, symbol))

    def track_index(self, track):
        """Where a track sits in the playlist's stem array, or None if it is not one."""
        if not (self.tracks_address and track):
            return None
        try:
            array = pointer(self.handle, self.tracks_address)
        except OSError:
            return None
        if not array or track < array or (track - array) % TRACK_SIZE:
            return None
        index = (track - array) // TRACK_SIZE
        return index if index < QUEUE_FILES else None

    def stem_name(self, track):
        """The file a copy's track was decoded from, by its place in the stem array."""
        index = self.track_index(track)
        if index is None or not self.stem_files_address:
            return None
        try:
            path = pointer(self.handle, self.stem_files_address + index * 8)
            if not path:
                return None
            name = read(self.handle, path, 1024).decode("utf-16-le", "replace").split("\0")[0]
        except OSError:
            # The playlist's arrays are freed and rebuilt as it moves, so a pointer
            # read a moment ago can already be gone.
            return None
        return os.path.basename(name.replace("\\", "/"))

    def copies(self):
        """Each copy's track and analyzer, at the layout this exe was built with."""
        if not (self.copies_address and self.copy_count_address):
            return []
        count = integer(self.handle, self.copy_count_address)
        array = pointer(self.handle, self.copies_address)
        if not array or not 0 < count <= QUEUE_FILES:
            return []
        for stride in RATING_COPY_STRIDES:
            try:
                raw = read(self.handle, array, count * stride)
            except OSError:
                continue
            found = [struct.unpack_from("<QQ", raw, i * stride) for i in range(count)]
            if all(analyzer and self.track_index(track) is not None
                   for track, analyzer in found):
                return found
        return []

    def group_analyzers(self):
        """Every analyzer the group runs, with the member whose audio it hears."""
        found = []
        own = pointer(self.handle, self.own_address) if self.own_address else 0
        if own:
            found.append((own, None, 0))
        if self.stems_instance:
            for track, analyzer in self.copies():
                found.append((analyzer, self.stem_name(track), track))
        return found

    def follow_peaks(self, at):
        """Records the exact peaks each member's analyzer has detected by now."""
        for analyzer, member, _ in self.group_analyzers():
            try:
                frame_ms = read_double(self.handle, analyzer + ANALYZER_FRAME_MS)
                frames, peaks = analyzer_peaks(self.handle, analyzer)
            except OSError:
                continue
            self.peak_member.setdefault(analyzer, member)
            seen = self.peak_seen.setdefault(analyzer, set())
            times = self.peak_at.setdefault(analyzer, set())
            for frame in peaks:
                age = frames - frame
                if frame in seen or not frame_ms or not 0 <= age < 20000:
                    continue
                seen.add(frame)
                times.add(int(round(at - age * frame_ms)))

    def poll(self, now):
        if not alive(self.handle):
            raise ProcessGone()

        # A scan can take a while, so the poll that follows it may name a moment
        # before the instance it just found began.
        milliseconds = max(0, int((now - self.started) * 1000))
        bar = read_double(self.handle, self.bar_address)
        rating = read_double(self.handle, self.rating_address)

        slot = min(milliseconds // SAMPLE_MS, len(self.bars) + 100)
        while len(self.bars) <= slot:
            self.bars.append(self.bars[-1] if self.bars else 0)
            self.ratings.append(self.ratings[-1] if self.ratings else 0.0)
        if bar > 0:
            self.bars[slot] = int(round(bar))
        self.ratings[slot] = round(rating, 6)

        if self.stems_instance:
            self.record_stems(now)

        if now >= self.next_snapshot:
            history, lag = read_group(self.handle, self.group)
            self.snapshots.append((slot * SAMPLE_MS, history, lag))
            self.follow_peaks(slot * SAMPLE_MS)
            interval = SNAPSHOT_MS if len(self.snapshots) < SNAPSHOT_CAP else 5 * SNAPSHOT_MS
            self.next_snapshot = now + interval / 1000.0

    def record_stems(self, now):
        """Writes each stem's audio as its own track plays it."""
        if self.report_folder is None:
            self.report_folder = report_folder(self)
        for _, member, track in self.group_analyzers():
            if not member or not track:
                continue
            try:
                recorder = self.recorders.get(member)
                if recorder is None:
                    rate = struct.unpack("<I", read(self.handle, track + TRACK_RATE, 4))[0]
                    if not rate:
                        continue
                    recorder = self.recorders[member] = StemRecorder(
                        os.path.join(self.report_folder, safe_name(os.path.splitext(member)[0])),
                        member, rate, max(0.0, now - self.started))
                recorder.follow(self.handle, track)
            except OSError:
                continue

    def recordings(self, folder):
        """Closes the stem takes and reads back what each one holds."""
        found = []
        for recorder in self.recorders.values():
            recorder.close()
            waves, rate, _ = read_recording(os.path.join(folder, recorder.folder,
                                                         "recording.wav"))
            found.append((recorder.folder, recorder.member, waves, rate,
                          "recording.wav" if waves else ""))
        if found:
            return found
        return [(safe_name(os.path.splitext(os.path.basename(path))[0]),
                 os.path.basename(path), None, 0, "") for path in audio_files(self.stems)]

    def close(self):
        for recorder in self.recorders.values():
            recorder.close()
        if self.handle:
            kernel32.CloseHandle(self.handle)
            self.handle = None


class ProcessGone(Exception):
    pass


def write_report(folder, data, history, lag, times):
    try:
        with open(os.path.join(folder, "report.html"), "w", encoding="utf-8") as file:
            file.write(REPORT_PAGE)
        write_js(os.path.join(folder, "report_data.js"), "reportData", data)
        write_js(os.path.join(folder, "buffers.js"), "reportBuffers",
                 {"len": VALUES, "count": len(times), "times": times,
                  "history": history, "lag": lag})
    except OSError as error:
        print("  could not write the report in %s: %s" % (folder, error))
        return False
    return True


def write_index(root, title, lines, members):
    links = "".join('<li><a href="%s/report.html">%s</a></li>' % (quote(name), label)
                    for name, label in members)
    body = "".join("<p>%s</p>" % line for line in lines)
    with open(os.path.join(root, "index.html"), "w", encoding="utf-8") as file:
        file.write("""<!DOCTYPE html>
<html lang="en">
<head>
<meta charset="UTF-8">
<title>%s</title>
<style>
    body { font-family: 'Segoe UI', sans-serif; background: #f8f9fa; color: #2c3e50; padding: 20px; }
    .container { max-width: 900px; margin: 0 auto; background: #fff; padding: 25px; border-radius: 10px; box-shadow: 0 4px 15px rgba(0,0,0,0.1); }
    h1 { margin-top: 0; border-bottom: 2px solid #ecf0f1; padding-bottom: 10px; }
    p { color: #7f8c8d; font-size: 14px; margin: 4px 0; }
    li { margin: 8px 0; font-size: 16px; }
</style>
</head>
<body><div class="container"><h1>%s</h1>%s<ul>%s</ul></div></body>
</html>
""" % (title, title, body, links))


def finalize(instance, reason=""):
    """Write the reports of an instance that has stopped."""
    if instance.written:
        return
    instance.written = True

    try:
        if not instance.bars:
            print("instance %d: nothing to report%s" % (instance.pid, reason))
            return

        total = len(instance.bars) * SAMPLE_MS / 1000.0
        kind = "stems" if instance.stems_instance else "instrument"
        started = time.localtime(instance.started_wall)
        folder = report_folder(instance)

        # A take that started after the instance did leaves the first samples of the
        # recording without audio, so the series are shifted onto the take's timeline.
        palette_waves, palette_rate, offset = None, 0, 0
        if instance.palette and not instance.stems_instance:
            palette_waves, palette_rate, seconds = read_recording(instance.palette)
            if seconds and seconds < total:
                offset = int(round((total - seconds) * 1000))
                total = seconds

        if instance.stems_instance:
            reports = instance.recordings(folder)
        else:
            name = safe_name(instance.name)
            audio = ""
            if instance.palette:
                audio = "/".join(quote(part) for part in
                                 os.path.relpath(instance.palette, os.path.join(folder, name))
                                 .replace("\\", "/").split("/"))
            reports = [(name, None, palette_waves, palette_rate, audio)]
        if not reports:
            print("instance %d: no members to report" % instance.pid)
            return

        bars = fill_bars(instance.bars[offset // SAMPLE_MS:])
        ratings = instance.ratings[offset // SAMPLE_MS:]
        snapshots = [(at - offset, history, lag) for at, history, lag in instance.snapshots
                     if at >= offset]
        history = encode([history for _, history, _ in snapshots])
        lag = encode([lag for _, _, lag in snapshots])
        times = [at for at, _, _ in snapshots]

        written = []
        for name, member, waves, rate, audio in reports:
            directory = os.path.join(folder, name)
            os.makedirs(directory, exist_ok=True)
            marks = sorted(at - offset for analyzer, times in instance.peak_at.items()
                           if instance.peak_member.get(analyzer) == member
                           for at in times if at >= offset)

            data = {
                "title": name,
                "member": name,
                "marks": marks,
                "instance": "%s instance %d, %s" % (kind, instance.pid,
                                                    time.strftime("%Y-%m-%d %H:%M:%S", started)),
                "sample_rate": rate,
                "frame_duration_ms": 1000.0 * (rate // 1000) / rate if rate else 1.0,
                "total_dur_s": round(total, 4),
                "timeline_step_ms": SAMPLE_MS,
                "audio": audio,
                "waveform_min": (waves or ([], []))[0],
                "waveform_max": (waves or ([], []))[1],
                "bar": bars,
                "rating": ratings,
            }
            if write_report(directory, data, history, lag, times):
                written.append((os.path.basename(directory), name))

        write_index(folder, "Restless Virtuoso Reports", [
            "Instance: %s" % kind,
            "Started: %s" % time.strftime("%Y-%m-%d %H:%M:%S", started),
            "Duration: %.2fs" % total,
            "Recorded from pid %d" % instance.pid,
        ], written)
        print("wrote %d report(s) to %s" % (len(written), folder))
    except Exception:
        print("instance %d: could not write its reports" % instance.pid)
        traceback.print_exc()
    finally:
        instance.close()


class Watcher:
    """Follows the running instances and the group buffer each of them holds."""

    def __init__(self):
        self.instances = {}
        self.cue = None
        self.palettes = set()
        self.next_scan = 0.0

    def scan(self, now):
        found = instances()
        running = {pid for _, pid, _, _ in found}
        for _, pid, handle, path in found:
            if pid in self.instances:
                kernel32.CloseHandle(handle)
                continue
            try:
                self.instances[pid] = Instance(pid, handle, path)
                print("watching pid %d  %s" % (pid, path))
            except Exception as error:
                kernel32.CloseHandle(handle)
                print("pid %d: %s" % (pid, error))

        for pid in list(self.instances):
            if pid not in running:
                finalize(self.instances.pop(pid))
                continue
        self.follow_cue()

    def follow_cue(self):
        if self.cue is None:
            self.cue = open_cue()
            if self.cue is None:
                return

        pid, stems, folder = self.cue.contents.pid, self.cue.contents.stems, self.cue.contents.folder
        leader = self.instances.get(pid)
        if leader and stems:
            leader.stems_instance = True
            leader.stems = stems
            leader.project = os.path.dirname(stems)

        if stems and folder:
            for instance in self.instances.values():
                if instance is not leader:
                    instance.project = os.path.dirname(stems)

        if not folder or not os.path.isdir(folder):
            return
        try:
            names = os.listdir(folder)
        except OSError:
            return
        for name in names:
            if not name.startswith("palette_") or not name.lower().endswith(".wav"):
                continue
            path = os.path.join(folder, name)
            if path in self.palettes:
                continue
            self.palettes.add(path)
            self.claim_palette(path, name)

    def claim_palette(self, path, name):
        """The takes are named for when they started, so the nearest instance takes one."""
        try:
            take = time.mktime(time.strptime(name[8:27], "%Y-%m-%d-%H-%M-%S"))
        except (ValueError, OverflowError):
            return

        best, distance = None, None
        for instance in self.instances.values():
            if instance.stems_instance or instance.palette or not alive(instance.handle):
                continue
            gap = abs(instance.started_wall - take)
            if distance is None or gap < distance:
                best, distance = instance, gap
        if best:
            best.palette = path

    def run(self):
        print("watching for restless_virtuoso instances; close this window to stop")
        try:
            while True:
                now = time.monotonic()
                if now >= self.next_scan:
                    self.scan(now)
                    self.next_scan = now + 1.0
                    now = time.monotonic()
                for pid in list(self.instances):
                    try:
                        self.instances[pid].poll(now)
                    except ProcessGone:
                        finalize(self.instances.pop(pid))
                    except Exception as error:
                        # A read that fails while the instance still runs is no reason
                        # to lose what it has played; it is reported once and tried again.
                        instance = self.instances.get(pid)
                        if instance and not instance.reported_error:
                            instance.reported_error = True
                            print("instance %d: %s" % (pid, error))
                time.sleep(SAMPLE_MS / 1000.0)
        except KeyboardInterrupt:
            pass
        finally:
            for pid in list(self.instances):
                finalize(self.instances.pop(pid), " (watcher closed)")


def main():
    if kernel32 is None:
        print("restless_virtuoso runs on Windows only")
        return 1
    Watcher().run()
    return 0


REPORT_PAGE = """<!DOCTYPE html>
<html lang="en">
<head>
    <meta charset="UTF-8">
    <title>Restless Virtuoso Report</title>
    <script src="report_data.js"></script>
    <script src="buffers.js"></script>
    <style>
        body { font-family: 'Segoe UI', sans-serif; background-color: #f8f9fa; color: #2c3e50; margin: 0; padding: 20px; }
        .container { max-width: 1200px; margin: 0 auto; background: #ffffff; padding: 25px; border-radius: 10px; box-shadow: 0 4px 15px rgba(0,0,0,0.1); }
        h1 { color: #2c3e50; border-bottom: 2px solid #ecf0f1; padding-bottom: 10px; margin-top: 0; }
        .metrics-card { display: flex; gap: 20px; margin-bottom: 25px; max-width: 360px; }
        .metric-box { flex: 1; background: #eef2f7; padding: 15px; border-radius: 8px; text-align: center; border-left: 4px solid #3498db; }
        .metric-value { font-size: 22px; font-weight: bold; color: #2980b9; }
        .metric-label { font-size: 13px; color: #7f8c8d; text-transform: uppercase; }
        .section-title { font-size: 18px; font-weight: bold; margin-top: 25px; margin-bottom: 15px; color: #34495e; }
        .audio-controls { margin: 20px 0; text-align: center; }
        audio { width: 100%; max-width: 800px; outline: none; }
        .canvas-container { position: relative; margin-top: 15px; border: 1px solid #dcdde1; border-radius: 8px; overflow: hidden; background: #ffffff; }
        canvas { display: block; width: 100%; }
        #waveformCanvas { height: 250px; }
        #historyBufferCanvas, #lagBufferCanvas { height: 250px; cursor: crosshair; }
        .hint { font-size: 12px; color: #7f8c8d; text-align: center; margin-top: 6px; }
        .segment-inspector-container { display: flex; flex-direction: column; gap: 15px; margin-top: 15px; }
        .segment-box { border: 1px solid #dcdde1; border-radius: 8px; padding: 12px; background: #fdfdfd; box-shadow: 0 2px 6px rgba(0,0,0,0.04); position: relative; }
        .segment-box.active-seg-box { border: 2px solid #3498db; background: #f4f8fc; }
        .segment-box-header { display: flex; justify-content: space-between; align-items: center; margin-bottom: 8px; }
        .seg-title { font-size: 14px; font-weight: bold; color: #2c3e50; }
        .seg-rating { font-size: 14px; font-weight: bold; color: #27ae60; background: #e8f8f5; padding: 4px 10px; border-radius: 12px; border: 1px solid #2ecc71; }
        .seg-canvas { height: 120px; border: 1px solid #e1e8ed; border-radius: 6px; background: #ffffff; cursor: pointer; }
    </style>
</head>
<body>
<div class="container">
    <h1>Restless Virtuoso Report</h1>
    <div style="font-size: 14px; color: #7f8c8d; margin-bottom: 20px;" id="subtitle"></div>
    <div class="metrics-card">
        <div class="metric-box">
            <div class="metric-value" id="metricBar">--</div>
            <div class="metric-label">Bar Length</div>
        </div>
    </div>
    <div class="section-title">1. Interactive Audio Waveform</div>
    <div class="audio-controls">
        <audio id="audioPlayer" controls></audio>
    </div>
    <div class="canvas-container" style="cursor: pointer;">
        <canvas id="waveformCanvas" width="1150" height="250"></canvas>
    </div>
    <div class="hint" id="waveformHint">💡 Click anywhere on the waveform graph above to seek to that point in the recording and play audio.</div>
    <div class="section-title">2. Zoomed-In Segment Inspector (Vertically Stacked)</div>
    <div class="segment-inspector-container">
        <div class="segment-box" id="boxPrev">
            <div class="segment-box-header">
                <span class="seg-title" id="titlePrev">Previous Segment</span>
                <span class="seg-rating" id="ratingPrev">Average Rating: --</span>
            </div>
            <canvas id="canvasPrev" class="seg-canvas" width="1150" height="120"></canvas>
        </div>
        <div class="segment-box active-seg-box" id="boxCurr">
            <div class="segment-box-header">
                <span class="seg-title" id="titleCurr">Current Playing Segment</span>
                <span class="seg-rating" id="ratingCurr">Average Rating: --</span>
            </div>
            <canvas id="canvasCurr" class="seg-canvas" width="1150" height="120"></canvas>
        </div>
        <div class="segment-box" id="boxNext">
            <div class="segment-box-header">
                <span class="seg-title" id="titleNext">Next Segment</span>
                <span class="seg-rating" id="ratingNext">Average Rating: --</span>
            </div>
            <canvas id="canvasNext" class="seg-canvas" width="1150" height="120"></canvas>
        </div>
    </div>
    <div class="hint">💡 Segments are one bar long, measured from the average lag buffer, and they follow it as it changes.</div>
    <div class="section-title">3. Accumulated History Buffer</div>
    <div class="canvas-container" style="background: #ffffff;">
        <canvas id="historyBufferCanvas" width="1150" height="250"></canvas>
    </div>
    <div class="hint">💡 Select a section to zoom in on. Right-click anywhere on the graph to zoom back out to the full duration. Graph updates in real time during audio playback.</div>
    <div class="section-title">4. Average Lag Buffer</div>
    <div class="canvas-container" style="background: #ffffff;">
        <canvas id="lagBufferCanvas" width="1150" height="250"></canvas>
    </div>
    <div class="hint">💡 The gold dashed line marks the bar length. Select a section to zoom in on, right-click to zoom back out.</div>
</div>
<script>
    const D = window.reportData || {};
    const B = window.reportBuffers || {};
    const TOTAL = D.total_dur_s || 0;
    const STEP = D.timeline_step_ms || 100;
    const FRAME = D.frame_duration_ms || 1;
    const BARS = D.bar || [];
    const RATINGS = D.rating || [];
    const WF_MIN = D.waveform_min || [];
    const WF_MAX = D.waveform_max || [];

    document.title = (D.title || 'Restless Virtuoso') + ' Report';
    document.getElementById('subtitle').innerHTML =
        'Member: <strong>' + (D.member || '') + '</strong> | ' + (D.instance || '') +
        ' | Recorded Duration: <strong>' + TOTAL.toFixed(2) + 's</strong>';

    const audio = document.getElementById('audioPlayer');
    if (D.audio) audio.src = D.audio;
    else {
        audio.parentNode.style.display = 'none';
        document.getElementById('waveformHint').textContent = 'No recording was available for this member.';
    }

    const metricBar = document.getElementById('metricBar');
    const canvas = document.getElementById('waveformCanvas');
    const ctx = canvas.getContext('2d');
    let fallbackMs = 0;

    function decode(b64) {
        if (!b64) return null;
        const text = atob(b64);
        const bytes = new Uint8Array(text.length);
        for (let i = 0; i < text.length; i++) bytes[i] = text.charCodeAt(i);
        return new Float32Array(bytes.buffer);
    }

    const HISTORY = decode(B.history);
    const LAG = decode(B.lag);
    const LEN = B.len || 0;
    const WINDOW_MS = Math.max(1, (LEN - 1) * FRAME);

    function lagMs(index) { return (index - (LEN - 1)) * FRAME; }

    // The waveform is stored fine enough for a segment to have its own points; the map
    // of the whole recording only needs one mark per pixel column.
    function buildMap(lows, highs, points) {
        if (lows.length <= points) return [lows, highs];
        const width = lows.length / points, mapLows = [], mapHighs = [];
        for (let c = 0; c < points; c++) {
            const from = Math.floor(c * width);
            const to = Math.max(from + 1, Math.min(lows.length, Math.floor((c + 1) * width)));
            let low = lows[from], high = highs[from];
            for (let i = from + 1; i < to; i++) {
                if (lows[i] < low) low = lows[i];
                if (highs[i] > high) high = highs[i];
            }
            mapLows.push(low); mapHighs.push(high);
        }
        return [mapLows, mapHighs];
    }

    const [MAP_MIN, MAP_MAX] = buildMap(WF_MIN, WF_MAX, 1500);

    // The peaks the member's own analyzer detected, at the moment each one occurred.
    // The buffer sums the whole group, so only these peaks are marked on its report.
    const OWN = (D.marks || []).slice().sort((a, b) => a - b);
    const OWN_TOLERANCE = Math.max(300, FRAME * 300);

    // The member's peak nearest a time, if one is that close.
    function ownMark(atMs, tolerance) {
        let low = 0, high = OWN.length;
        while (low < high) {
            const mid = (low + high) >> 1;
            if (OWN[mid] < atMs) low = mid + 1; else high = mid;
        }
        let best = null;
        for (const i of [low - 1, low]) {
            if (i < 0 || i >= OWN.length) continue;
            if (best === null || Math.abs(OWN[i] - atMs) < Math.abs(best - atMs)) best = OWN[i];
        }
        return best !== null && Math.abs(best - atMs) <= tolerance ? best : null;
    }

    function formatMSS(sec) {
        const m = Math.floor(sec / 60);
        const s = Math.floor(sec % 60);
        return m + ':' + (s < 10 ? '0' : '') + s;
    }

    // The waveform is the take's own envelope, so the player's length is the length
    // the waveform spans; the session's bar timeline can be a different length. A take
    // the player cannot measure still has a known time, so only the length falls back.
    function playedLength() {
        return isFinite(audio.duration) && audio.duration > 0 ? audio.duration : TOTAL;
    }

    function currentMs() {
        return isFinite(audio.currentTime) && audio.currentTime > 0 ? audio.currentTime * 1000 : fallbackMs;
    }

    function seek(ms) {
        const target = Math.max(0, Math.min(Math.max(0, playedLength() * 1000 - 1), ms));
        fallbackMs = target;
        if (audio.currentSrc) audio.currentTime = target / 1000;
        renderAll();
    }

    function barAt(ms) {
        if (!BARS.length) return 1000;
        const i = Math.max(0, Math.min(BARS.length - 1, Math.floor(ms / STEP)));
        return BARS[i] || 1000;
    }

    function ratingAt(ms) {
        if (!RATINGS.length) return 0;
        const i = Math.max(0, Math.min(RATINGS.length - 1, Math.floor(ms / STEP)));
        return RATINGS[i] || 0;
    }

    function ratingBetween(startMs, endMs) {
        if (!RATINGS.length || endMs <= startMs) return 0;
        const first = Math.max(0, Math.floor(startMs / STEP));
        const last = Math.min(RATINGS.length - 1, Math.floor((endMs - 1) / STEP));
        let sum = 0, count = 0;
        for (let i = first; i <= last; i++) { sum += RATINGS[i]; count++; }
        return count ? sum / count : 0;
    }

    function snapshotAt(ms) {
        const times = B.times || [];
        let low = 0, high = times.length - 1, found = 0;
        while (low <= high) {
            const mid = (low + high) >> 1;
            if (times[mid] <= ms) { found = mid; low = mid + 1; } else high = mid - 1;
        }
        return found;
    }

    function drawWaveform() {
        const W = canvas.width, H = canvas.height;
        ctx.clearRect(0, 0, W, H);
        ctx.fillStyle = '#f8f9fa'; ctx.fillRect(0, 0, W, H);
        const centerY = (H - 25) / 2;
        const numPts = MAP_MIN.length;
        if (numPts) {
            ctx.lineWidth = 1.2; ctx.strokeStyle = 'rgba(44, 62, 80, 0.45)'; ctx.beginPath();
            for (let i = 0; i < numPts; i++) {
                const x = (i / numPts) * W;
                ctx.moveTo(x, centerY - (MAP_MIN[i] * ((H - 25) * 0.42)));
                ctx.lineTo(x, centerY - (MAP_MAX[i] * ((H - 25) * 0.42)));
            }
            ctx.stroke();
            const bar = barAt(currentMs());
            ctx.strokeStyle = 'rgba(52, 152, 219, 0.28)'; ctx.setLineDash([4, 4]);
            for (let t = 0; t < TOTAL && bar > 0; t += bar / 1000) {
                const x = (t / TOTAL) * W;
                ctx.beginPath(); ctx.moveTo(x, 0); ctx.lineTo(x, H - 25); ctx.stroke();
            }
            ctx.setLineDash([]);
        }
        ctx.strokeStyle = '#7f8c8d'; ctx.lineWidth = 1;
        ctx.beginPath(); ctx.moveTo(0, H - 25); ctx.lineTo(W, H - 25); ctx.stroke();
        ctx.fillStyle = '#7f8c8d'; ctx.font = '11px Segoe UI, sans-serif';
        for (let i = 0; i <= 10; i++) {
            const frac = i / 10, x = frac * W;
            ctx.beginPath(); ctx.moveTo(x, H - 25); ctx.lineTo(x, H - 20); ctx.stroke();
            ctx.textAlign = i === 0 ? 'left' : (i === 10 ? 'right' : 'center');
            ctx.fillText(formatMSS(frac * TOTAL), x, H - 8);
        }
        const dur = playedLength();
        if (dur > 0) {
            const cursorX = Math.min(1, currentMs() / 1000 / dur) * W;
            ctx.strokeStyle = '#e67e22'; ctx.lineWidth = 2.5;
            ctx.beginPath(); ctx.moveTo(cursorX, 0); ctx.lineTo(cursorX, H); ctx.stroke();
        }
    }

    function drawSegmentBox(spec, index, current) {
        const c = document.getElementById(spec.canvas);
        const title = document.getElementById(spec.title);
        const rating = document.getElementById(spec.rating);
        const box = document.getElementById(spec.box);
        if (!c) return;
        const g = c.getContext('2d');
        const W = c.width, H = c.height;
        g.clearRect(0, 0, W, H);

        const bar = barAt(current);
        const startMs = index * bar;
        const endMs = Math.min(startMs + bar, TOTAL * 1000);
        if (index < 0 || startMs >= TOTAL * 1000 || endMs <= startMs) {
            c.dataset.startMs = ''; c.dataset.endMs = '';
            title.textContent = spec.label + ' Segment (Out of Range)';
            rating.textContent = 'Average Rating: N/A';
            box.style.borderColor = ''; box.style.borderWidth = '';
            g.fillStyle = '#f8f9fa'; g.fillRect(0, 0, W, H);
            return;
        }
        c.dataset.startMs = startMs; c.dataset.endMs = endMs;
        title.textContent = spec.label + ' Segment (Seg ' + index + ' : ' +
            Math.round(startMs) + ' - ' + Math.round(endMs) + ' ms)';
        rating.textContent = 'Average Rating: ' + ratingBetween(startMs, endMs).toFixed(4);
        box.style.borderColor = ''; box.style.borderWidth = '';

        g.fillStyle = '#ffffff'; g.fillRect(0, 0, W, H);
        const padT = 10, padB = 22, graphW = W, graphH = H - padT - padB;
        const centerY = padT + graphH / 2;
        g.strokeStyle = '#dcdde1'; g.lineWidth = 1; g.strokeRect(0, padT, graphW, graphH);

        // Every column of the segment takes the range of the points it covers, so a
        // short transient is not stepped over.
        const span = playedLength() > 0 ? playedLength() : 1, scale = WF_MIN.length / span;
        const from = Math.max(0, Math.floor(startMs / 1000 * scale));
        const to = Math.min(WF_MIN.length, Math.max(from + 1, Math.ceil(endMs / 1000 * scale)));
        // The box draws the take, so its marks and cursor belong on the take's axis.
        const atX = (ms) => WF_MIN.length
            ? ((ms / 1000 * scale) - from) / Math.max(1, to - from) * graphW
            : ((ms - startMs) / (endMs - startMs)) * graphW;
        if (WF_MIN.length) {
            const columns = Math.min(300, to - from);
            const width = (to - from) / columns;
            g.lineWidth = 1.0; g.strokeStyle = '#34495e'; g.beginPath();
            for (let i = 0; i < columns; i++) {
                const a = from + Math.floor(i * width);
                const b = Math.max(a + 1, Math.min(to, from + Math.floor((i + 1) * width)));
                let low = WF_MIN[a], high = WF_MAX[a];
                for (let j = a + 1; j < b; j++) {
                    if (WF_MIN[j] < low) low = WF_MIN[j];
                    if (WF_MAX[j] > high) high = WF_MAX[j];
                }
                const x = ((i + 0.5) / columns) * graphW;
                g.moveTo(x, centerY - low * graphH * 0.42);
                g.lineTo(x, centerY - high * graphH * 0.42);
            }
            g.stroke();
        }
        g.strokeStyle = 'rgba(189, 195, 199, 0.6)';
        g.beginPath(); g.moveTo(0, centerY); g.lineTo(graphW, centerY); g.stroke();

        const marks = marksIn(startMs, endMs);
        const latest = markBehind(current);
        for (const mark of marks) {
            const x = atX(mark.at);
            const strong = mark === latest;
            g.strokeStyle = getQualifierColor(mark.val, strong ? 0.9 : 0.55);
            g.lineWidth = strong ? 2.5 : 1.8; g.setLineDash([4, 4]);
            g.beginPath(); g.moveTo(x, padT); g.lineTo(x, padT + graphH); g.stroke();
            g.setLineDash([]);
            const frac = Math.min(1, Math.abs(mark.val));
            const scoreY = mark.val > 0 ? centerY - frac * (centerY - padT)
                                        : centerY + frac * (padT + graphH - centerY);
            g.fillStyle = getQualifierColor(mark.val, 1.0);
            g.font = strong ? 'bold 11px Segoe UI, sans-serif' : '10px Segoe UI, sans-serif';
            g.textAlign = x > graphW - 40 ? 'right' : 'left';
            g.fillText((mark.val >= 0 ? '+' : '') + mark.val.toFixed(2),
                x > graphW - 40 ? x - 4 : x + 4,
                Math.max(padT + 10, Math.min(padT + graphH - 4, scoreY)));
        }

        g.fillStyle = '#7f8c8d'; g.font = '9px Segoe UI, sans-serif';
        for (let i = 0; i <= 5; i++) {
            const frac = i / 5, x = frac * graphW;
            g.beginPath(); g.moveTo(x, padT + graphH); g.lineTo(x, padT + graphH + 3); g.stroke();
            g.textAlign = i === 0 ? 'left' : (i === 5 ? 'right' : 'center');
            g.fillText(((startMs + frac * (endMs - startMs)) / 1000).toFixed(1) + 's',
                i === 0 ? x + 2 : (i === 5 ? x - 2 : x), H - 2);
        }
        if (current >= startMs && current <= endMs) {
            const cursorX = atX(current);
            g.strokeStyle = '#e67e22'; g.lineWidth = 2.5;
            g.beginPath(); g.moveTo(cursorX, padT); g.lineTo(cursorX, padT + graphH); g.stroke();
        }
    }

    const SEGMENTS = [
        { box: 'boxPrev', canvas: 'canvasPrev', title: 'titlePrev', rating: 'ratingPrev', offset: -1, label: 'Previous' },
        { box: 'boxCurr', canvas: 'canvasCurr', title: 'titleCurr', rating: 'ratingCurr', offset: 0, label: 'Current Playing' },
        { box: 'boxNext', canvas: 'canvasNext', title: 'titleNext', rating: 'ratingNext', offset: 1, label: 'Next' }
    ];

    const views = {
        history: { canvas: 'historyBufferCanvas', source: HISTORY, zoom: [-WINDOW_MS, 0],
                   title: 'Accumulated Historical Buffer' },
        lag: { canvas: 'lagBufferCanvas', source: LAG, zoom: [-WINDOW_MS, 0],
               title: 'Average Lag Buffer' }
    };

    function getQualifierColor(val, alpha) {
        if (val === 0) return 'rgba(128, 128, 128, ' + alpha + ')';
        let r = 128, g = 128, b = 128;
        if (val < 0) {
            const t = Math.max(0, Math.min(1, val / -1));
            r = Math.round(128 + (255 - 128) * t);
            g = Math.round(128 + (0 - 128) * t);
            b = Math.round(128 + (0 - 128) * t);
        } else {
            const t = Math.max(0, Math.min(1, val / 1));
            r = Math.round(128 + (0 - 128) * t);
            g = Math.round(128 + (255 - 128) * t);
            b = Math.round(128 + (0 - 128) * t);
        }
        return 'rgba(' + r + ', ' + g + ', ' + b + ', ' + alpha + ')';
    }

    // The buffer's mean, its high point and the qualifiers the analyzer marks on it:
    // the peaks inside the settled window, snapped within the tolerance and scored
    // against the mean the way analyzer_process_peak scores them.
    function bufferStats(values) {
        const settled = Math.max(1, LEN - 99);
        let sum = 0, maxV = -Infinity, minV = Infinity, high = 0;
        for (let i = 0; i < settled; i++) {
            const v = values[i];
            sum += v;
            if (v > maxV) { maxV = v; high = i; }
            if (v < minV) minV = v;
        }
        const mean = sum / settled, range = maxV - minV;
        const tolIdx = Math.max(1, Math.round((D.tolerance_ms || 9) / FRAME));
        const found = [];
        for (let i = 1; i < settled - 1; i++) {
            const v = values[i];
            if (!(v > values[i - 1] && v >= values[i + 1])) continue;
            let leftMin = v, left = i;
            while (left > 0 && values[left - 1] <= v && i - left < 400) {
                left--;
                if (values[left] < leftMin) leftMin = values[left];
            }
            let rightMin = v, right = i;
            while (right < settled - 1 && values[right + 1] <= v && right - i < 400) {
                right++;
                if (values[right] < rightMin) rightMin = values[right];
            }
            const prominence = v - Math.max(leftMin, rightMin);
            if (!(range > 0) || prominence < 0.08 * range) continue;
            let snap = i, best = v;
            for (let k = Math.max(0, i - tolIdx); k <= Math.min(LEN - 1, i + tolIdx); k++) {
                if (values[k] > best) { best = values[k]; snap = k; }
            }
            let qualifier = 0;
            if (best > mean && maxV > mean) qualifier = (best - mean) / (maxV - mean);
            else if (best < mean && mean > minV) qualifier = (best - mean) / (mean - minV);
            found.push({ index: snap, orig: i, val: Math.max(-1, Math.min(1, qualifier)), prominence });
        }
        found.sort((a, b) => b.prominence - a.prominence);
        // The analyzer only names a bar once the average lag buffer has a sample.
        return { mean, high, barMs: maxV > 0 ? (LEN - 1 - high) * FRAME : 0,
                 marks: found.slice(0, 24).sort((a, b) => a.index - b.index) };
    }

    // Every peak the group buffer showed while the take played, placed at the moment
    // of the recording it belongs to, so a segment outside the buffer on show can be
    // marked too. One peak reaches many snapshots, so the copies are merged.
    function buildMarks() {
        if (!HISTORY || !B.times || !B.times.length) return [];
        const merged = new Map();
        for (let s = 0; s < B.times.length; s += 2) {
            const marks = bufferStats(HISTORY.subarray(s * LEN, (s + 1) * LEN)).marks;
            for (const mark of marks) {
                const at = B.times[s] + lagMs(mark.index);
                const own = at < 0 ? null : ownMark(at, OWN_TOLERANCE);
                if (own === null) continue;
                const key = Math.round(own / 60);
                const held = merged.get(key);
                if (!held || Math.abs(mark.val) > Math.abs(held.val)) {
                    merged.set(key, { at: own, val: mark.val, snap: s });
                }
            }
        }
        return Array.from(merged.values()).sort((a, b) => a.at - b.at);
    }

    // The most recent mark behind a time: the one the segment inspector bolds and
    // the one whose buffer snapshot the history view shows.
    function markBehind(ms) {
        let low = 0, high = MARKS.length;
        while (low < high) {
            const mid = (low + high) >> 1;
            if (MARKS[mid].at <= ms) low = mid + 1; else high = mid;
        }
        return low ? MARKS[low - 1] : null;
    }

    function marksIn(startMs, endMs) {
        let low = 0, high = MARKS.length;
        while (low < high) {
            const mid = (low + high) >> 1;
            if (MARKS[mid].at < startMs) low = mid + 1; else high = mid;
        }
        const found = [];
        for (let i = low; i < MARKS.length && MARKS[i].at < endMs; i++) found.push(MARKS[i]);
        return found;
    }

    const MARKS = buildMarks();

    function drawBuffer(view, current) {
        const c = document.getElementById(view.canvas);
        const g = c.getContext('2d');
        const W = c.width, H = c.height;
        g.clearRect(0, 0, W, H);
        g.fillStyle = '#ffffff'; g.fillRect(0, 0, W, H);
        const padLeft = 70, padRight = 35, padTop = 35, padBottom = 45;
        const graphW = W - padLeft - padRight, graphH = H - padTop - padBottom;
        g.strokeStyle = '#dcdde1'; g.lineWidth = 1; g.strokeRect(padLeft, padTop, graphW, graphH);

        // The history view shows the buffer as it stood at the bold score's own peak,
        // the way the analyzer's does, so the qualifiers on it are that score's.
        const bold = view === views.history ? markBehind(current) : null;
        const index = bold ? bold.snap : snapshotAt(current);
        const values = view.source ? view.source.subarray(index * LEN, (index + 1) * LEN) : null;
        const zoomStart = view.zoom[0], zoomEnd = view.zoom[1];
        const span = Math.max(1, zoomEnd - zoomStart);
        const lagOf = lagMs;

        if (!values) {
            g.fillStyle = '#7f8c8d'; g.font = '13px Segoe UI, sans-serif'; g.textAlign = 'center';
            g.fillText('No ' + view.title.toLowerCase() + ' data available.', W / 2, H / 2);
            return;
        }

        let ceiling = 0;
        for (let i = 0; i < LEN; i++) {
            const ms = lagOf(i);
            if (ms <= -99 + 1e-5 && ms >= zoomStart && ms <= zoomEnd && values[i] > ceiling)
                ceiling = values[i];
        }
        if (ceiling <= 0) ceiling = 1;
        const yMax = ceiling * 1.1;
        const stats = bufferStats(values);
        const xOf = (ms) => padLeft + ((ms - zoomStart) / span) * graphW;
        const yOf = (v) => padTop + graphH - (v / yMax) * graphH;

        g.fillStyle = '#7f8c8d'; g.font = '11px Segoe UI, sans-serif'; g.textAlign = 'center';
        for (let i = 0; i <= 5; i++) {
            const frac = i / 5, x = padLeft + frac * graphW;
            const ms = zoomStart + frac * span;
            g.strokeStyle = 'rgba(220, 221, 225, 0.8)';
            g.beginPath(); g.moveTo(x, padTop); g.lineTo(x, padTop + graphH); g.stroke();
            g.fillText(Math.abs(ms) < 1e-3 ? '0 ms' : Math.round(ms) + ' ms', x, padTop + graphH + 18);
        }
        g.textAlign = 'right';
        for (const ratio of [0, 0.25, 0.5, 0.75, 1]) {
            const y = padTop + graphH - ratio * graphH;
            g.strokeStyle = 'rgba(220, 221, 225, 0.6)';
            g.beginPath(); g.moveTo(padLeft, y); g.lineTo(padLeft + graphW, y); g.stroke();
            g.fillText((yMax * ratio).toFixed(2), padLeft - 8, y + 4);
        }

        g.save();
        g.beginPath(); g.rect(padLeft, padTop, graphW, graphH); g.clip();
        g.strokeStyle = '#3498db'; g.lineWidth = 2; g.fillStyle = 'rgba(52, 152, 219, 0.15)';
        g.beginPath();
        let first = true, firstX = padLeft, lastX = padLeft;
        for (let i = 0; i < LEN; i++) {
            const ms = lagOf(i);
            if (ms > -99 + 1e-5 || ms < zoomStart || ms > zoomEnd) continue;
            const x = xOf(ms), y = yOf(values[i]);
            if (first) { g.moveTo(x, y); firstX = x; first = false; } else g.lineTo(x, y);
            lastX = x;
        }
        if (!first) {
            g.stroke();
            g.lineTo(lastX, padTop + graphH);
            g.lineTo(firstX, padTop + graphH);
            g.closePath(); g.fill();
        }
        const meanY = yOf(stats.mean);
        g.strokeStyle = '#7f8c8d'; g.lineWidth = 1.2; g.setLineDash([5, 5]);
        g.beginPath(); g.moveTo(padLeft, meanY); g.lineTo(padLeft + graphW, meanY); g.stroke();
        g.setLineDash([]);
        if (view === views.history && bold) {
            const tolW = ((D.tolerance_ms || 9) / span) * graphW;
            for (const mark of stats.marks) {
                const qx = xOf(lagOf(mark.index));
                const origX = xOf(lagOf(mark.orig));
                const colour = getQualifierColor(mark.val, 0.85);
                const spanX1 = Math.max(padLeft, origX - tolW);
                const spanX2 = Math.min(padLeft + graphW, origX + tolW);
                if (spanX2 > spanX1) {
                    g.fillStyle = getQualifierColor(mark.val, 0.18);
                    g.fillRect(spanX1, padTop, spanX2 - spanX1, graphH);
                }
                if (qx < padLeft || qx > padLeft + graphW) continue;
                g.strokeStyle = colour; g.lineWidth = 2; g.setLineDash([3, 3]);
                g.beginPath(); g.moveTo(qx, padTop); g.lineTo(qx, padTop + graphH); g.stroke();
                g.setLineDash([]);
                let scoreY = meanY;
                if (mark.val > 0) scoreY = meanY - Math.min(1, mark.val) * (meanY - padTop);
                else if (mark.val < 0) scoreY = meanY + Math.min(1, Math.abs(mark.val)) * (padTop + graphH - meanY);
                g.fillStyle = colour; g.font = 'bold 11px Segoe UI, sans-serif';
                g.textAlign = (qx > padLeft + graphW - 50) ? 'right' : 'left';
                g.fillText((mark.val >= 0 ? '+' : '') + mark.val.toFixed(2),
                    (qx > padLeft + graphW - 50) ? qx - 5 : qx + 5,
                    Math.max(padTop + 12, Math.min(padTop + graphH - 4, scoreY)));
            }
        }
        if (view === views.lag && stats.barMs > 0) {
            const x = xOf(-stats.barMs);
            if (x >= padLeft && x <= padLeft + graphW) {
                g.strokeStyle = '#f39c12'; g.lineWidth = 2.5; g.setLineDash([4, 4]);
                g.beginPath(); g.moveTo(x, padTop); g.lineTo(x, padTop + graphH); g.stroke();
                g.setLineDash([]);
            }
        }
        g.restore();

        g.save(); g.translate(20, padTop + graphH / 2); g.rotate(-Math.PI / 2);
        g.fillStyle = '#7f8c8d'; g.font = '11px Segoe UI, sans-serif'; g.textAlign = 'center';
        g.fillText(view === views.lag ? 'Average Accumulated Transience' : 'Accumulated Transience', 0, 0);
        g.restore();
        g.fillStyle = '#7f8c8d'; g.font = '11px Segoe UI, sans-serif'; g.textAlign = 'center';
        g.fillText('Historical Window Time (ms)', padLeft + graphW / 2, padTop + graphH + 34);

        const zoomed = Math.abs(zoomStart + WINDOW_MS) > 1e-2 || Math.abs(zoomEnd) > 1e-2;
        g.fillStyle = '#2c3e50'; g.font = 'bold 13px Segoe UI, sans-serif'; g.textAlign = 'left';
        const where = zoomed ? ' [Zoomed: ' + Math.round(zoomStart) + 'ms to ' + Math.round(zoomEnd) + 'ms]' : '';
        const at = (B.times && B.times.length) ? B.times[index] / 1000 : 0;
        g.fillText(view.title + ' at ' + at.toFixed(2) + ' s' + where, padLeft, padTop - 10);
        if (view === views.lag) {
            g.fillStyle = '#2980b9'; g.font = 'bold 13px Segoe UI, sans-serif'; g.textAlign = 'right';
            g.fillText(stats.barMs > 0 ? 'bar ' + Math.round(stats.barMs) + ' ms' : 'bar --',
                padLeft + graphW, padTop - 10);
        }
    }

    function attachZoom(view) {
        const c = document.getElementById(view.canvas);
        if (!c) return;
        let dragging = false, startX = 0, currentX = 0;
        const padLeft = 70, graphW = c.width - 70 - 35;
        const mouseX = (e) => {
            const rect = c.getBoundingClientRect();
            return rect.width ? (e.clientX - rect.left) * (c.width / rect.width) : 0;
        };
        c.addEventListener('contextmenu', (e) => {
            e.preventDefault();
            view.zoom = [-WINDOW_MS, 0];
            dragging = false;
            renderAll();
        });
        c.addEventListener('mousedown', (e) => {
            if (e.button !== 0) return;
            const x = mouseX(e);
            if (x >= padLeft && x <= padLeft + graphW) { dragging = true; startX = currentX = x; }
        });
        c.addEventListener('mousemove', (e) => {
            if (!dragging) return;
            currentX = Math.max(padLeft, Math.min(padLeft + graphW, mouseX(e)));
            const span = view.zoom[1] - view.zoom[0];
            const g = c.getContext('2d');
            drawBuffer(view, currentMs());
            g.fillStyle = 'rgba(52, 152, 219, 0.25)';
            g.fillRect(Math.min(startX, currentX), 35, Math.abs(currentX - startX), 250 - 80);
        });
        c.addEventListener('mouseup', (e) => {
            if (!dragging || e.button !== 0) return;
            dragging = false;
            if (Math.abs(currentX - startX) > 5) {
                const span = view.zoom[1] - view.zoom[0];
                const from = (Math.min(startX, currentX) - padLeft) / graphW;
                const to = (Math.max(startX, currentX) - padLeft) / graphW;
                const start = view.zoom[0] + from * span, end = view.zoom[0] + to * span;
                if (end - start >= 10) view.zoom = [start, end];
            }
            renderAll();
        });
        c.addEventListener('mouseleave', () => {
            if (dragging) { dragging = false; renderAll(); }
        });
    }

    function renderAll() {
        const current = currentMs();
        metricBar.textContent = Math.round(barAt(current)) + ' ms';
        drawWaveform();
        const bar = barAt(current);
        const index = bar > 0 ? Math.floor(current / bar) : 0;
        SEGMENTS.forEach((spec) => drawSegmentBox(spec, index + spec.offset, current));
        drawBuffer(views.history, current);
        drawBuffer(views.lag, current);
    }

    canvas.addEventListener('click', (e) => {
        const rect = canvas.getBoundingClientRect();
        if (!rect.width) return;
        const fraction = Math.max(0, Math.min(1, (e.clientX - rect.left) / rect.width));
        seek(fraction * playedLength() * 1000);
    });

    ['canvasPrev', 'canvasCurr', 'canvasNext'].forEach((id) => {
        const c = document.getElementById(id);
        c.addEventListener('click', (e) => {
            const startMs = parseFloat(c.dataset.startMs), endMs = parseFloat(c.dataset.endMs);
            if (isNaN(startMs) || isNaN(endMs) || endMs <= startMs) return;
            const rect = c.getBoundingClientRect();
            if (!rect.width) return;
            const fraction = Math.max(0, Math.min(1, (e.clientX - rect.left) / rect.width));
            seek(startMs + fraction * (endMs - startMs));
        });
    });

    attachZoom(views.history);
    attachZoom(views.lag);

    audio.addEventListener('timeupdate', renderAll);
    audio.addEventListener('play', renderAll);
    audio.addEventListener('pause', renderAll);
    audio.addEventListener('seeked', renderAll);

    renderAll();
</script>
</body>
</html>
"""


if __name__ == "__main__":
    try:
        status = main()
    except KeyboardInterrupt:
        status = 0
    except BaseException:
        traceback.print_exc()
        status = 1
    if status:
        input("press Enter to close")
