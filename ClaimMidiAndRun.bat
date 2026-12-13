@echo off
setlocal EnableExtensions
title MIDI claim and launch
set "CLAIM_SELF=%~f0"
set "CLAIM_PS1=%TEMP%\midi_claim_%RANDOM%%RANDOM%.ps1"

where powershell >nul 2>nul
if errorlevel 1 goto :fail

powershell -NoProfile -ExecutionPolicy Bypass -Command "$l=@(Get-Content -LiteralPath $env:CLAIM_SELF); $i=[Array]::IndexOf($l,'#PS1_START'); if($i -lt 0 -or $i -ge $l.Count-1){ exit 2 }; Set-Content -LiteralPath $env:CLAIM_PS1 -Value $l[($i+1)..($l.Count-1)] -Encoding UTF8"
if errorlevel 1 goto :fail

powershell -NoProfile -ExecutionPolicy Bypass -File "%CLAIM_PS1%"
set "RC=%ERRORLEVEL%"
del "%CLAIM_PS1%" >nul 2>&1
echo.
pause
exit /b %RC%

:fail
echo Could not prepare the MIDI helper. Windows PowerShell must be available.
pause
exit /b 1

#PS1_START
# Claims every MIDI device, starts the first .exe in the folder of the .bat,
# waits for it to exit, then releases the devices. Set $ReleaseBeforeStart to
# $true if the program must open the devices itself.

$ErrorActionPreference = 'Stop'
$ReleaseBeforeStart = $false

Add-Type -TypeDefinition @'
using System;
using System.Runtime.InteropServices;

public static class Midi
{
    [StructLayout(LayoutKind.Sequential, CharSet = CharSet.Unicode)]
    private struct MidiInCaps
    {
        public ushort wMid;
        public ushort wPid;
        public uint vDriverVersion;
        [MarshalAs(UnmanagedType.ByValTStr, SizeConst = 32)]
        public string szPname;
    }

    [StructLayout(LayoutKind.Sequential, CharSet = CharSet.Unicode)]
    private struct MidiOutCaps
    {
        public ushort wMid;
        public ushort wPid;
        public uint vDriverVersion;
        [MarshalAs(UnmanagedType.ByValTStr, SizeConst = 32)]
        public string szPname;
        public ushort wTechnology;
        public ushort wVoices;
        public ushort wNotes;
        public ushort wChannelMask;
        public uint dwSupport;
    }

    [DllImport("winmm.dll")] private static extern uint midiInGetNumDevs();
    [DllImport("winmm.dll")] private static extern uint midiOutGetNumDevs();
    [DllImport("winmm.dll", CharSet = CharSet.Unicode)] private static extern uint midiInGetDevCaps(UIntPtr id, ref MidiInCaps caps, uint size);
    [DllImport("winmm.dll", CharSet = CharSet.Unicode)] private static extern uint midiOutGetDevCaps(UIntPtr id, ref MidiOutCaps caps, uint size);
    [DllImport("winmm.dll")] private static extern uint midiInOpen(out IntPtr h, uint id, IntPtr callback, IntPtr instance, uint flags);
    [DllImport("winmm.dll")] private static extern uint midiOutOpen(out IntPtr h, uint id, IntPtr callback, IntPtr instance, uint flags);
    [DllImport("winmm.dll")] private static extern uint midiInClose(IntPtr h);
    [DllImport("winmm.dll")] private static extern uint midiOutClose(IntPtr h);

    public static int InputCount { get { return (int)midiInGetNumDevs(); } }
    public static int OutputCount { get { return (int)midiOutGetNumDevs(); } }

    public static string InputName(int id)
    {
        MidiInCaps caps = new MidiInCaps();
        string name = midiInGetDevCaps(new UIntPtr((uint)id), ref caps, (uint)Marshal.SizeOf(typeof(MidiInCaps))) == 0 ? caps.szPname : null;
        return string.IsNullOrEmpty(name) ? "input " + id : name;
    }

    public static string OutputName(int id)
    {
        MidiOutCaps caps = new MidiOutCaps();
        string name = midiOutGetDevCaps(new UIntPtr((uint)id), ref caps, (uint)Marshal.SizeOf(typeof(MidiOutCaps))) == 0 ? caps.szPname : null;
        return string.IsNullOrEmpty(name) ? "output " + id : name;
    }

    public static IntPtr OpenInput(int id)
    {
        IntPtr h;
        return midiInOpen(out h, (uint)id, IntPtr.Zero, IntPtr.Zero, 0) == 0 ? h : IntPtr.Zero;
    }

    public static IntPtr OpenOutput(int id)
    {
        IntPtr h;
        return midiOutOpen(out h, (uint)id, IntPtr.Zero, IntPtr.Zero, 0) == 0 ? h : IntPtr.Zero;
    }

    public static void CloseInput(IntPtr h) { midiInClose(h); }
    public static void CloseOutput(IntPtr h) { midiOutClose(h); }
}
'@

$self = $env:CLAIM_SELF
if (-not $self) { $self = $PSCommandPath }
$dir = Split-Path -Parent $self
$inDev = @()
$outDev = @()

function Free-Midi {
    if ($script:inDev.Count -eq 0 -and $script:outDev.Count -eq 0) { return }
    foreach ($h in $script:inDev) { [Midi]::CloseInput($h) }
    foreach ($h in $script:outDev) { [Midi]::CloseOutput($h) }
    $script:inDev = @()
    $script:outDev = @()
    Write-Host 'MIDI devices released.'
}

Write-Host ("Claiming {0} MIDI input and {1} MIDI output device(s)." -f [Midi]::InputCount, [Midi]::OutputCount)

for ($i = 0; $i -lt [Midi]::InputCount; $i++) {
    $h = [Midi]::OpenInput($i)
    if ($h.ToInt64() -ne 0) { $inDev += $h; Write-Host ("  claimed input:  {0}" -f [Midi]::InputName($i)) }
    else { Write-Host ("  refused input:  {0}" -f [Midi]::InputName($i)) }
}

for ($i = 0; $i -lt [Midi]::OutputCount; $i++) {
    $h = [Midi]::OpenOutput($i)
    if ($h.ToInt64() -ne 0) { $outDev += $h; Write-Host ("  claimed output: {0}" -f [Midi]::OutputName($i)) }
    else { Write-Host ("  refused output: {0}" -f [Midi]::OutputName($i)) }
}

$exe = Get-ChildItem -LiteralPath $dir -Filter '*.exe' -File -ErrorAction SilentlyContinue | Sort-Object Name | Select-Object -First 1

try {
    if ($null -eq $exe) {
        Write-Host ("No .exe file found in {0}." -f $dir)
        Write-Host 'Press Enter to release the MIDI devices.'
        [void][Console]::ReadLine()
    }
    else {
        if ($ReleaseBeforeStart) { Free-Midi }
        Write-Host ("Starting {0}" -f $exe.Name)
        $proc = Start-Process -FilePath $exe.FullName -WorkingDirectory $dir -PassThru
        $proc.WaitForExit()
        Write-Host ("{0} exited with code {1}." -f $exe.Name, $proc.ExitCode)
    }
}
finally {
    Free-Midi
}
