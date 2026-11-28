"""Interactive reports for every running restless_virtuoso.exe.

Double-click this file. It finds every running instance, and every one that starts
while it runs, and reads the group buffer out of each instance's memory while it
plays, at the ratingScores symbol its linked exe carries. When an instance exits it
writes an analyze-style interactive report for each member of that instance's group:
one per stem of a stems instance, one for the instrument itself otherwise. Nothing
in the app changes and nothing is written until the instance has finished.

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
RATING_COPY = 48
TRACK_SIZE = 48
POINTERS = {"own_address": "ratingOwn", "copies_address": "ratingCopies",
            "copy_count_address": "ratingCopyCount", "tracks_address": "stems",
            "stem_files_address": "stemFiles"}
SNAPSHOT_CAP = 1800
BUCKETS = 1500                # the least a report's waveform holds
BUCKETS_PER_SECOND = 500      # one min/max pair every two milliseconds
MAX_BUCKETS = 300000
AUDIO_EXTENSIONS = (".wav", ".wave", ".aif", ".aiff", ".flac", ".mp3", ".ogg", ".oga")

HERE = os.path.dirname(os.path.abspath(__file__))
PAGE = os.path.join(HERE, "report_page.html")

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


def loop_recording(source, seconds, destination):
    """A member's stem looped for the take's length, as the output heard it."""
    try:
        with wave.open(source, "rb") as wav:
            params = wav.getparams()
            frames = wav.readframes(params.nframes)
    except (OSError, EOFError, wave.Error):
        return None, 0

    if params.comptype != "NONE" or params.sampwidth != 2 or not frames:
        return None, 0

    length = int(seconds * params.framerate) * params.nchannels * 2
    data = (frames * (length // len(frames) + 1))[:length]
    try:
        with wave.open(destination, "wb") as wav:
            wav.setnchannels(params.nchannels)
            wav.setsampwidth(2)
            wav.setframerate(params.framerate)
            wav.writeframes(data)
    except (OSError, wave.Error):
        return None, 0
    return envelope(data, seconds), params.framerate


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


def member_names(paths):
    """A folder name per stem, numbered only where two stems share a name."""
    seen = {}
    names = []
    for path in paths:
        name = safe_name(os.path.splitext(os.path.basename(path))[0])
        seen[name] = seen.get(name, 0) + 1
        names.append(name if seen[name] == 1 else "%s-%d" % (name, seen[name]))
    return names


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
        self.stems_instance, self.palette, self.members = False, None, []
        self.name = display_name(handle) or "instrument %d" % pid
        self.written = self.reported_error = False
        self.peak_member, self.peak_seen, self.peak_at = {}, {}, {}

        base = module_base(handle)
        self.group = base + symbol_rva(path, "ratingScores")
        self.bar_address = base + symbol_rva(path, "ratingBar")
        self.rating_address = base + symbol_rva(path, "ratingValue")
        if not (base and self.group and self.bar_address and self.rating_address):
            raise LookupError("the group buffer is not in %s" % path)
        for name, symbol in POINTERS.items():
            setattr(self, name, base + symbol_rva(path, symbol))

    def stem_name(self, track):
        """The file a copy's track was decoded from, by its place in the stem array."""
        if not (self.tracks_address and self.stem_files_address and track):
            return None
        array = pointer(self.handle, self.tracks_address)
        if not array or track < array or (track - array) % TRACK_SIZE:
            return None
        index = (track - array) // TRACK_SIZE
        if index >= QUEUE_FILES:
            return None
        path = pointer(self.handle, self.stem_files_address + index * 8)
        if not path:
            return None
        name = read(self.handle, path, 1024).decode("utf-16-le", "replace").split("\0")[0]
        return os.path.basename(name.replace("\\", "/"))

    def group_analyzers(self):
        """Every analyzer the group runs, with the member whose audio it hears."""
        found = []
        own = pointer(self.handle, self.own_address) if self.own_address else 0
        if own:
            found.append((own, None))
        count = integer(self.handle, self.copy_count_address) if self.copy_count_address else 0
        array = pointer(self.handle, self.copies_address) if self.copies_address else 0
        if self.stems_instance and array and 0 < count <= QUEUE_FILES:
            raw = read(self.handle, array, count * RATING_COPY)
            for i in range(count):
                track, analyzer = struct.unpack_from("<QQ", raw, i * RATING_COPY)
                if analyzer:
                    found.append((analyzer, self.stem_name(track)))
        return found

    def follow_peaks(self, at):
        """Records the exact peaks each member's analyzer has detected by now."""
        for analyzer, member in self.group_analyzers():
            frame_ms = read_double(self.handle, analyzer + ANALYZER_FRAME_MS)
            frames, peaks = analyzer_peaks(self.handle, analyzer)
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

        if now >= self.next_snapshot:
            history, lag = read_group(self.handle, self.group)
            self.snapshots.append((slot * SAMPLE_MS, history, lag))
            self.follow_peaks(slot * SAMPLE_MS)
            interval = SNAPSHOT_MS if len(self.snapshots) < SNAPSHOT_CAP else 5 * SNAPSHOT_MS
            self.next_snapshot = now + interval / 1000.0

    def close(self):
        if self.handle:
            kernel32.CloseHandle(self.handle)
            self.handle = None


class ProcessGone(Exception):
    pass


def write_report(folder, data, history, lag, times):
    try:
        with open(PAGE, "r", encoding="utf-8") as page:
            text = page.read()
        with open(os.path.join(folder, "report.html"), "w", encoding="utf-8") as file:
            file.write(text)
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
        folder = os.path.join(instance.project or HERE, "[reports]",
                              "%s_%s_%d" % (time.strftime("%Y-%m-%d-%H-%M-%S", started),
                                            kind, instance.pid))

        if instance.stems_instance:
            sources = audio_files(instance.stems) or instance.members
            members = list(zip(member_names(sources), sources))
        else:
            members = [(safe_name(instance.name), instance.palette)]
        if not members:
            print("instance %d: no members to report" % instance.pid)
            return

        # A take that started after the instance did leaves the first samples of the
        # recording without audio, so the series are shifted onto the take's timeline.
        palette_waves, palette_rate, offset = None, 0, 0
        if instance.palette and not instance.stems_instance:
            palette_waves, palette_rate, seconds = read_recording(instance.palette)
            if seconds and seconds < total:
                offset = int(round((total - seconds) * 1000))
                total = seconds

        bars = fill_bars(instance.bars[offset // SAMPLE_MS:])
        ratings = instance.ratings[offset // SAMPLE_MS:]
        snapshots = [(at - offset, history, lag) for at, history, lag in instance.snapshots
                     if at >= offset]
        history = encode([history for _, history, _ in snapshots])
        lag = encode([lag for _, _, lag in snapshots])
        times = [at for at, _, _ in snapshots]

        written = []
        for name, source in members:
            directory = os.path.join(folder, name)
            os.makedirs(directory, exist_ok=True)

            if instance.stems_instance:
                waves, rate = loop_recording(source, total,
                                             os.path.join(directory, "recording.wav"))
                audio = "recording.wav" if waves else ""
            elif source:
                waves, rate = palette_waves, palette_rate
                audio = "/".join(quote(part) for part in
                                 os.path.relpath(source, directory)
                                 .replace("\\", "/").split("/"))
            else:
                waves, rate, audio = None, 0, ""

            member = os.path.basename(source) if instance.stems_instance else None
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
            instance = self.instances[pid]
            if instance.stems:
                instance.members = audio_files(instance.stems)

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
    if not os.path.isfile(PAGE):
        print("%s is missing; keep it next to this script" % os.path.basename(PAGE))
        return 1
    if kernel32 is None:
        print("restless_virtuoso runs on Windows only")
        return 1
    Watcher().run()
    return 0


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
