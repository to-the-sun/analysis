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
if not "%RC%"=="0" pause
exit /b %RC%

:fail
echo Could not prepare the MIDI helper. Windows PowerShell must be available.
pause
exit /b 1

#PS1_START
# Claims the first three MIDI inputs and any input named DM48X, starts the
# first .exe in the folder of the .bat, and keeps the claims until this window
# is closed.

$ErrorActionPreference = 'Stop'
$ClaimCount = 3
$ExtraInput = 'DM48X'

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

    [DllImport("winmm.dll")] private static extern uint midiInGetNumDevs();
    [DllImport("winmm.dll", CharSet = CharSet.Unicode)] private static extern uint midiInGetDevCaps(UIntPtr id, ref MidiInCaps caps, uint size);
    [DllImport("winmm.dll")] private static extern uint midiInOpen(out IntPtr h, uint id, IntPtr callback, IntPtr instance, uint flags);

    public static int InputCount { get { return (int)midiInGetNumDevs(); } }

    public static string InputName(int id)
    {
        MidiInCaps caps = new MidiInCaps();
        string name = midiInGetDevCaps(new UIntPtr((uint)id), ref caps, (uint)Marshal.SizeOf(typeof(MidiInCaps))) == 0 ? caps.szPname : null;
        return string.IsNullOrEmpty(name) ? "input " + id : name;
    }

    public static bool OpenInput(int id)
    {
        IntPtr h;
        return midiInOpen(out h, (uint)id, IntPtr.Zero, IntPtr.Zero, 0) == 0;
    }
}

public static class Launch
{
    [StructLayout(LayoutKind.Sequential, CharSet = CharSet.Unicode)]
    private struct StartupInfo
    {
        public int cb;
        public string lpReserved, lpDesktop, lpTitle;
        public int dwX, dwY, dwXSize, dwYSize, dwXCountChars, dwYCountChars, dwFillAttribute, dwFlags;
        public short wShowWindow, cbReserved2;
        public IntPtr lpReserved2, hStdInput, hStdOutput, hStdError;
    }

    [StructLayout(LayoutKind.Sequential)]
    private struct ProcessInfo
    {
        public IntPtr hProcess, hThread;
        public int dwProcessId, dwThreadId;
    }

    [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
    private static extern bool CreateProcess(string image, string cmd, IntPtr pa, IntPtr ta, bool inherit, uint flags, IntPtr env, string cwd, ref StartupInfo info, out ProcessInfo process);
    [DllImport("kernel32.dll")] private static extern uint WaitForSingleObject(IntPtr handle, uint ms);
    [DllImport("kernel32.dll")] private static extern bool GetExitCodeProcess(IntPtr handle, out uint code);

    public static bool Start(string exe, string dir, out IntPtr process)
    {
        StartupInfo info = new StartupInfo();
        info.cb = Marshal.SizeOf(typeof(StartupInfo));
        ProcessInfo started;
        process = IntPtr.Zero;
        if (!CreateProcess(exe, "\"" + exe + "\"", IntPtr.Zero, IntPtr.Zero, false, 0x00000010, IntPtr.Zero, dir, ref info, out started)) return false;
        process = started.hProcess;
        return true;
    }

    public static uint Wait(IntPtr process)
    {
        WaitForSingleObject(process, 0xFFFFFFFF);
        uint code;
        GetExitCodeProcess(process, out code);
        return code;
    }
}
'@

$self = $env:CLAIM_SELF
if (-not $self) { $self = $PSCommandPath }
$dir = Split-Path -Parent $self

Write-Host ("Claiming the first {0} MIDI inputs and {1} when it is present." -f $ClaimCount, $ExtraInput)

$claimed = @()
for ($i = 0; $i -lt [Midi]::InputCount -and $claimed.Count -lt $ClaimCount; $i++) {
    $name = [Midi]::InputName($i)
    if ([Midi]::OpenInput($i)) {
        $claimed += $i
        Write-Host ("  claimed input:  {0}" -f $name)
    }
    else {
        Write-Host ("  refused input:  {0}" -f $name)
    }
}

for ($i = 0; $i -lt [Midi]::InputCount; $i++) {
    if ($claimed -contains $i -or [Midi]::InputName($i) -notlike "*$ExtraInput*") { continue }
    if ([Midi]::OpenInput($i)) {
        Write-Host ("  claimed input:  {0}" -f [Midi]::InputName($i))
        break
    }
}

$exe = Get-ChildItem -LiteralPath $dir -Filter '*.exe' -File -ErrorAction SilentlyContinue | Sort-Object Name | Select-Object -First 1
if ($null -eq $exe) {
    Write-Host ("No .exe file found in {0}." -f $dir)
}
else {
    Write-Host ("Starting {0}" -f $exe.Name)
    $handle = [IntPtr]::Zero
    if (-not [Launch]::Start($exe.FullName, $dir, [ref]$handle)) { throw ("Could not start {0}." -f $exe.Name) }
    Write-Host ("{0} exited with code {1}." -f $exe.Name, [Launch]::Wait($handle))
}

Write-Host 'Close this window to release the MIDI devices.'
[void][Console]::ReadLine()
