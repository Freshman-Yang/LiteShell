<#
.SYNOPSIS
    Standalone LiteShell Deployment, UIAccess Signing, and Live Shell Activation Script.

.DESCRIPTION
    Deploys a prebuilt LiteShell package (from an extracted LiteShell-win-<arch>.zip archive
    or a local build output payload) onto Windows 11 x64 or ARM64 without requiring Visual Studio:

    1. Relaunches into native 64-bit Windows PowerShell via Sysnative if invoked from 32-bit WOW64
       and verifies the host OS is Windows 11 24H2+ Client (Build >= 26100, x64 or ARM64);
    2. Verifies the ZIP archive was extracted to a regular folder and validates all payload files;
    3. Validates PE binary architecture (x64 / arm64) against the native OS architecture and checks
       embedded Win32 manifest uiAccess="true" consistency before touching machine state;
    4. Stages binaries, Uninstall.ps1, and default TOML configs into "%ProgramFiles%\LiteShell"
       and Authenticode-signs binaries with a local UIAccess certificate (auto-elevating via UAC
       only for machine-level staging/signing when started from a standard user session);
    5. Registers HKCU Winlogon\Shell:
       - Cross-shell switch (Explorer -> LiteShell): keeps the current Explorer session intact and
         prompts the user to save work and sign out / sign back in for a clean LiteShell session;
       - Same-shell hot-upgrade (LiteShell -> LiteShell): cleanly restarts LiteShell.Watchdog.exe
         at standard-user Medium IL, verifies sustained liveness, and rolls back to explorer.exe on failure.

.EXAMPLE
    # Standard deployment after extracting LiteShell-win-x64.zip or LiteShell-win-arm64.zip:
    powershell -ExecutionPolicy Bypass -File .\Deploy.ps1
#>

[CmdletBinding()]
param(
    [string]$DeployDir = "",

    [string]$PayloadDir = "",

    [switch]$NoUIAccess,

    [switch]$NoRegisterWinlogon,

    [string]$InteractiveUser = "",

    [string]$InteractiveUserSid = "",

    [int]$TargetSessionId = -1,

    [switch]$ElevatedStageOnly,

    [switch]$ElevatedRollbackOnly,

    [switch]$PostStageOnly,

    [switch]$Yes
)

$ErrorActionPreference = "Stop"

function Clear-TrailingPathSeparator {
    param(
        [string]$PathValue
    )
    if ([string]::IsNullOrWhiteSpace($PathValue)) {
        return $PathValue
    }
    $trimmed = $PathValue.Trim()
    try {
        $root = [System.IO.Path]::GetPathRoot($trimmed)
        if (-not [string]::IsNullOrEmpty($root) -and $trimmed.Length -le $root.Length) {
            return $trimmed
        }
    } catch {
    }
    return $trimmed.TrimEnd('\', '/')
}

# -----------------------------------------------------------------------------
# Defense 1: 64-bit PowerShell Relaunch (Avoid WOW64 Registry & Path Redirection)
# -----------------------------------------------------------------------------

if ([Environment]::Is64BitOperatingSystem -and (-not [Environment]::Is64BitProcess)) {
    $sysnativePs = Join-Path $env:SystemRoot "Sysnative\WindowsPowerShell\v1.0\powershell.exe"
    if (-not (Test-Path -LiteralPath $sysnativePs)) {
        throw "32-bit PowerShell detected on 64-bit Windows, and '$sysnativePs' was not found. Please run Deploy.ps1 from 64-bit Windows PowerShell."
    }

    Write-Host "[Init] 32-bit PowerShell detected on 64-bit Windows; relaunching 64-bit PowerShell..." -ForegroundColor Yellow
    $relaunchArgs = @(
        "-NoProfile",
        "-ExecutionPolicy", "Bypass",
        "-File", $PSCommandPath
    )
    if ($PSBoundParameters.ContainsKey("DeployDir") -and (-not [string]::IsNullOrWhiteSpace($DeployDir))) {
        $relaunchArgs += @("-DeployDir", (Clear-TrailingPathSeparator -PathValue $DeployDir))
    }
    if ($PSBoundParameters.ContainsKey("PayloadDir") -and (-not [string]::IsNullOrWhiteSpace($PayloadDir))) {
        $relaunchArgs += @("-PayloadDir", (Clear-TrailingPathSeparator -PathValue $PayloadDir))
    }
    if ($NoUIAccess) { $relaunchArgs += "-NoUIAccess" }
    if ($NoRegisterWinlogon) { $relaunchArgs += "-NoRegisterWinlogon" }
    if ($PSBoundParameters.ContainsKey("InteractiveUser") -and (-not [string]::IsNullOrWhiteSpace($InteractiveUser))) {
        $relaunchArgs += @("-InteractiveUser", $InteractiveUser)
    }
    if ($PSBoundParameters.ContainsKey("InteractiveUserSid") -and (-not [string]::IsNullOrWhiteSpace($InteractiveUserSid))) {
        $relaunchArgs += @("-InteractiveUserSid", $InteractiveUserSid)
    }
    if ($PSBoundParameters.ContainsKey("TargetSessionId") -and ($TargetSessionId -ge 0)) {
        $relaunchArgs += @("-TargetSessionId", "$TargetSessionId")
    }
    if ($ElevatedStageOnly) { $relaunchArgs += "-ElevatedStageOnly" }
    if ($ElevatedRollbackOnly) { $relaunchArgs += "-ElevatedRollbackOnly" }
    if ($PostStageOnly) { $relaunchArgs += "-PostStageOnly" }
    if ($Yes) { $relaunchArgs += "-Yes" }

    & $sysnativePs @relaunchArgs
    $relaunchExitCode = if ($null -ne $LASTEXITCODE) { [int]$LASTEXITCODE } else { 0 }
    exit $relaunchExitCode
}

# -----------------------------------------------------------------------------
# Win32 Interop Helper (C# 5 compatible for Windows PowerShell 5.1 & pwsh 7+)
# -----------------------------------------------------------------------------

if (-not ("LiteShellDeployWin32" -as [type])) {
    Add-Type -TypeDefinition @"
using System;
using System.Collections.Generic;
using System.Diagnostics;
using System.Runtime.InteropServices;

public static class LiteShellDeployWin32 {
    [StructLayout(LayoutKind.Sequential)]
    public struct RECT {
        public int left;
        public int top;
        public int right;
        public int bottom;
    }

    [StructLayout(LayoutKind.Sequential, CharSet = CharSet.Unicode)]
    public struct MONITORINFO {
        public int cbSize;
        public RECT rcMonitor;
        public RECT rcWork;
        public uint dwFlags;
    }

    public delegate bool MonitorEnumProc(IntPtr hMonitor, IntPtr hdcMonitor, ref RECT lprcMonitor, IntPtr dwData);

    [DllImport("user32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
    private static extern IntPtr FindWindowW(string lpClassName, IntPtr lpWindowName);

    [DllImport("user32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
    private static extern IntPtr FindWindowExW(IntPtr hWndParent, IntPtr hWndChildAfter, string lpszClass, IntPtr lpszWindow);

    [DllImport("user32.dll", SetLastError = true)]
    public static extern IntPtr GetShellWindow();

    [DllImport("user32.dll", SetLastError = true)]
    [return: MarshalAs(UnmanagedType.Bool)]
    public static extern bool IsWindow(IntPtr hWnd);

    [DllImport("user32.dll", SetLastError = true)]
    public static extern uint GetWindowThreadProcessId(IntPtr hWnd, out uint lpdwProcessId);

    [DllImport("user32.dll", SetLastError = true)]
    private static extern IntPtr GetThreadDesktop(uint dwThreadId);

    [DllImport("kernel32.dll")]
    private static extern uint GetCurrentThreadId();

    [DllImport("user32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
    [return: MarshalAs(UnmanagedType.Bool)]
    private static extern bool GetUserObjectInformationW(IntPtr hObj, int nIndex, System.Text.StringBuilder pvInfo, int nLength, out int lpnLengthNeeded);

    [DllImport("user32.dll", SetLastError = true)]
    [return: MarshalAs(UnmanagedType.Bool)]
    private static extern bool EnumDisplayMonitors(IntPtr hdc, IntPtr lprcClip, MonitorEnumProc lpfnEnum, IntPtr dwData);

    [DllImport("user32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
    [return: MarshalAs(UnmanagedType.Bool)]
    private static extern bool GetMonitorInfoW(IntPtr hMonitor, ref MONITORINFO lpmi);

    [DllImport("user32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
    [return: MarshalAs(UnmanagedType.Bool)]
    private static extern bool SystemParametersInfoW(uint uiAction, uint uiParam, ref RECT pvParam, uint fWinIni);

    [DllImport("user32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
    [return: MarshalAs(UnmanagedType.Bool)]
    private static extern bool SendNotifyMessageW(IntPtr hWnd, uint Msg, UIntPtr wParam, IntPtr lParam);

    public static bool IsCurrentThreadOnDefaultDesktop() {
        try {
            IntPtr hDesk = GetThreadDesktop(GetCurrentThreadId());
            if (hDesk == IntPtr.Zero) {
                return false;
            }
            System.Text.StringBuilder sb = new System.Text.StringBuilder(128);
            int needed = 0;
            if (!GetUserObjectInformationW(hDesk, 2, sb, sb.Capacity * 2, out needed)) {
                return false;
            }
            return string.Equals(sb.ToString(), "Default", StringComparison.OrdinalIgnoreCase);
        } catch {
            return false;
        }
    }

    public static void RestoreDefaultWorkAreas() {
        try {
            const uint SPI_SETWORKAREA = 0x002F;
            const uint WM_SETTINGCHANGE = 0x001A;
            MonitorEnumProc callback = delegate(IntPtr hMon, IntPtr hdc, ref RECT rcMon, IntPtr data) {
                MONITORINFO mi = new MONITORINFO();
                mi.cbSize = Marshal.SizeOf(typeof(MONITORINFO));
                if (GetMonitorInfoW(hMon, ref mi)) {
                    RECT fullRc = mi.rcMonitor;
                    SystemParametersInfoW(SPI_SETWORKAREA, 0, ref fullRc, 0);
                }
                return true;
            };
            EnumDisplayMonitors(IntPtr.Zero, IntPtr.Zero, callback, IntPtr.Zero);
            SendNotifyMessageW(new IntPtr(0xFFFF), WM_SETTINGCHANGE, new UIntPtr(SPI_SETWORKAREA), IntPtr.Zero);
        } catch {
        }
    }

    [DllImport("kernel32.dll", SetLastError = true)]
    private static extern IntPtr OpenProcess(uint dwDesiredAccess, [MarshalAs(UnmanagedType.Bool)] bool bInheritHandle, uint dwProcessId);

    [DllImport("kernel32.dll", SetLastError = true)]
    [return: MarshalAs(UnmanagedType.Bool)]
    private static extern bool GetExitCodeProcess(IntPtr hProcess, out uint lpExitCode);

    [DllImport("kernel32.dll", SetLastError = true)]
    [return: MarshalAs(UnmanagedType.Bool)]
    private static extern bool CloseHandle(IntPtr hObject);

    public static IntPtr OpenProcessForQuery(int pid) {
        if (pid <= 0) return IntPtr.Zero;
        return OpenProcess(0x1000 /* PROCESS_QUERY_LIMITED_INFORMATION */, false, (uint)pid);
    }

    public static long GetProcessExitCodeRaw(IntPtr hProcess) {
        if (hProcess == IntPtr.Zero) return -1L;
        uint code = 0;
        if (!GetExitCodeProcess(hProcess, out code)) {
            return -1L;
        }
        return (long)code;
    }

    public static string DescribeProcessExitCode(IntPtr hProcess) {
        if (hProcess == IntPtr.Zero) return "no-handle";
        uint code = 0;
        if (!GetExitCodeProcess(hProcess, out code)) {
            return string.Format("GetExitCodeProcess-err={0}", Marshal.GetLastWin32Error());
        }
        if (code == 259u) return "STILL_ACTIVE(259)";
        return string.Format("{0}(0x{1:X8})", code, code);
    }

    public static void CloseNativeHandle(IntPtr h) {
        if (h != IntPtr.Zero) {
            CloseHandle(h);
        }
    }

    [DllImport("advapi32.dll", SetLastError = true)]
    [return: MarshalAs(UnmanagedType.Bool)]
    private static extern bool OpenProcessToken(IntPtr ProcessHandle, uint DesiredAccess, out IntPtr TokenHandle);

    [DllImport("advapi32.dll", SetLastError = true)]
    [return: MarshalAs(UnmanagedType.Bool)]
    private static extern bool GetTokenInformation(IntPtr TokenHandle, int TokenInformationClass, out int TokenInformation, int TokenInformationLength, out int ReturnLength);

    [DllImport("advapi32.dll", SetLastError = true)]
    [return: MarshalAs(UnmanagedType.Bool)]
    private static extern bool DuplicateTokenEx(IntPtr hExistingToken, uint dwDesiredAccess, IntPtr lpTokenAttributes, int ImpersonationLevel, int TokenType, out IntPtr phNewToken);

    [StructLayout(LayoutKind.Sequential, CharSet = CharSet.Unicode)]
    private struct STARTUPINFOW {
        public int cb;
        public string lpReserved;
        public string lpDesktop;
        public string lpTitle;
        public int dwX;
        public int dwY;
        public int dwXSize;
        public int dwYSize;
        public int dwXCountChars;
        public int dwYCountChars;
        public int dwFillAttribute;
        public int dwFlags;
        public short wShowWindow;
        public short cbReserved2;
        public IntPtr lpReserved2;
        public IntPtr hStdInput;
        public IntPtr hStdOutput;
        public IntPtr hStdError;
    }

    [StructLayout(LayoutKind.Sequential)]
    private struct PROCESS_INFORMATION {
        public IntPtr hProcess;
        public IntPtr hThread;
        public uint dwProcessId;
        public uint dwThreadId;
    }

    [DllImport("advapi32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
    [return: MarshalAs(UnmanagedType.Bool)]
    private static extern bool CreateProcessWithTokenW(
        IntPtr hToken,
        uint dwLogonFlags,
        string lpApplicationName,
        string lpCommandLine,
        uint dwCreationFlags,
        IntPtr lpEnvironment,
        string lpCurrentDirectory,
        ref STARTUPINFOW lpStartupInfo,
        out PROCESS_INFORMATION lpProcessInformation);

    public static IntPtr FindWindowByClass(string lpClassName) {
        return FindWindowW(lpClassName, IntPtr.Zero);
    }

    public static IntPtr[] FindAllWindowsByClass(string lpClassName) {
        List<IntPtr> list = new List<IntPtr>();
        IntPtr cur = IntPtr.Zero;
        while (true) {
            cur = FindWindowExW(IntPtr.Zero, cur, lpClassName, IntPtr.Zero);
            if (cur == IntPtr.Zero) {
                break;
            }
            list.Add(cur);
        }
        return list.ToArray();
    }

    public static bool StartMediumIlViaUserToken(string exePath, string arguments, string workingDir, int sessionId) {
        const uint PROCESS_QUERY_LIMITED_INFORMATION = 0x1000;
        const uint TOKEN_DUPLICATE = 0x0002;
        const uint TOKEN_QUERY = 0x0008;
        const uint TOKEN_ASSIGN_PRIMARY = 0x0001;
        const uint TOKEN_ADJUST_DEFAULT = 0x0080;
        const uint TOKEN_ADJUST_SESSIONID = 0x0100;
        const int TokenElevation = 20;

        string[] donorNames = new string[] { "sihost", "taskhostw", "ctfmon", "RuntimeBroker" };
        foreach (string donor in donorNames) {
            Process[] procs = Process.GetProcessesByName(donor);
            foreach (Process p in procs) {
                try {
                    if (sessionId >= 0 && p.SessionId != sessionId) {
                        continue;
                    }
                    IntPtr hProc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, false, (uint)p.Id);
                    if (hProc == IntPtr.Zero) {
                        continue;
                    }
                    IntPtr hTok;
                    if (OpenProcessToken(hProc, TOKEN_DUPLICATE | TOKEN_QUERY, out hTok)) {
                        int isElev = 1;
                        int retLen = 0;
                        if (GetTokenInformation(hTok, TokenElevation, out isElev, sizeof(int), out retLen) && isElev == 0) {
                            IntPtr hPrimary;
                            if (DuplicateTokenEx(
                                    hTok,
                                    TOKEN_QUERY | TOKEN_DUPLICATE | TOKEN_ASSIGN_PRIMARY | TOKEN_ADJUST_DEFAULT | TOKEN_ADJUST_SESSIONID,
                                    IntPtr.Zero,
                                    2,
                                    1,
                                    out hPrimary)) {
                                STARTUPINFOW si = new STARTUPINFOW();
                                si.cb = Marshal.SizeOf(typeof(STARTUPINFOW));
                                si.lpDesktop = "winsta0\\default";
                                PROCESS_INFORMATION pi;
                                string cmdLine = string.IsNullOrWhiteSpace(arguments)
                                    ? ("\"" + exePath + "\"")
                                    : ("\"" + exePath + "\" " + arguments);
                                bool started = CreateProcessWithTokenW(
                                    hPrimary,
                                    0,
                                    exePath,
                                    cmdLine,
                                    0,
                                    IntPtr.Zero,
                                    string.IsNullOrWhiteSpace(workingDir) ? null : workingDir,
                                    ref si,
                                    out pi);
                                CloseHandle(hPrimary);
                                if (started) {
                                    CloseHandle(pi.hThread);
                                    CloseHandle(pi.hProcess);
                                    CloseHandle(hTok);
                                    CloseHandle(hProc);
                                    return true;
                                }
                            }
                        }
                        CloseHandle(hTok);
                    }
                    CloseHandle(hProc);
                } catch {
                }
            }
        }
        return false;
    }
    [DllImport("kernel32.dll", SetLastError = true, CharSet = CharSet.Unicode)]
    private static extern bool MoveFileExW(string lpExistingFileName, string lpNewFileName, uint dwFlags);

    public static bool ScheduleDeleteOnReboot(string path) {
        if (string.IsNullOrWhiteSpace(path)) return false;
        const uint MOVEFILE_DELAY_UNTIL_REBOOT = 0x00000004;
        return MoveFileExW(path, null, MOVEFILE_DELAY_UNTIL_REBOOT);
    }
}
"@
}

# -----------------------------------------------------------------------------
# Helper Functions
# -----------------------------------------------------------------------------

function Get-ProgramFiles64Path {
    if (-not [string]::IsNullOrWhiteSpace($env:ProgramW6432)) {
        return $env:ProgramW6432
    }
    if (-not [string]::IsNullOrWhiteSpace($env:ProgramFiles)) {
        return $env:ProgramFiles
    }
    return "C:\Program Files"
}

function Get-NativeOsArch {
    if (-not [Environment]::Is64BitOperatingSystem) {
        return "x86"
    }
    try {
        $regPath = "HKLM:\SYSTEM\CurrentControlSet\Control\Session Manager\Environment"
        $rawArch = (Get-ItemProperty -LiteralPath $regPath -Name "PROCESSOR_ARCHITECTURE" -ErrorAction Stop).PROCESSOR_ARCHITECTURE
        if ($rawArch -match "ARM64") { return "arm64" }
        if ($rawArch -match "AMD64|x86_64") { return "x64" }
    } catch {
        # Fallback to environment variables
    }
    if ($env:PROCESSOR_ARCHITEW6432 -match "ARM64" -or $env:PROCESSOR_ARCHITECTURE -match "ARM64") {
        return "arm64"
    }
    if ($env:PROCESSOR_ARCHITEW6432 -match "AMD64|x86_64" -or $env:PROCESSOR_ARCHITECTURE -match "AMD64|x86_64") {
        return "x64"
    }
    return "unknown"
}

function Get-DeployUiLanguage {
    try {
        $cultureName = [System.Globalization.CultureInfo]::CurrentUICulture.Name
        if ($cultureName -imatch '^zh-(TW|HK|MO|Hant)\b') {
            return "zh-TW"
        }
        if ($cultureName -imatch '^zh\b') {
            return "zh-CN"
        }
    } catch {
    }
    return "en-US"
}

function Assert-SupportedWindows11Environment {
    $lang = Get-DeployUiLanguage

    if (-not [Environment]::Is64BitOperatingSystem) {
        switch ($lang) {
            "zh-CN" { throw "不支持当前系统：LiteShell 仅支持 64 位 Windows 11 (x64 / ARM64)。" }
            "zh-TW" { throw "不支援目前系統：LiteShell 僅支援 64 位元 Windows 11 (x64 / ARM64)。" }
            default { throw "Unsupported OS: LiteShell only supports 64-bit Windows 11 (x64 / ARM64)." }
        }
    }

    $nativeArch = Get-NativeOsArch
    if ($nativeArch -notin @("x64", "arm64")) {
        switch ($lang) {
            "zh-CN" { throw "不支持当前系统架构 '$nativeArch'：LiteShell 仅支持 Windows 11 x64 / ARM64。" }
            "zh-TW" { throw "不支援目前系統架構 '$nativeArch'：LiteShell 僅支援 Windows 11 x64 / ARM64。" }
            default { throw "Unsupported architecture '$nativeArch': LiteShell only supports Windows 11 x64 / ARM64." }
        }
    }

    $buildNumber = 0
    $ubr = 0
    $displayVersion = ""
    $installationType = ""
    try {
        $cv = Get-ItemProperty -LiteralPath "HKLM:\SOFTWARE\Microsoft\Windows NT\CurrentVersion" -ErrorAction Stop
        if ($null -ne $cv.CurrentBuildNumber) {
            [void][int]::TryParse([string]$cv.CurrentBuildNumber, [ref]$buildNumber)
        }
        if ($null -ne $cv.UBR) {
            [void][int]::TryParse([string]$cv.UBR, [ref]$ubr)
        }
        if (-not [string]::IsNullOrWhiteSpace([string]$cv.DisplayVersion)) {
            $displayVersion = [string]$cv.DisplayVersion
        } elseif (-not [string]::IsNullOrWhiteSpace([string]$cv.ReleaseId)) {
            $displayVersion = [string]$cv.ReleaseId
        }
        if (-not [string]::IsNullOrWhiteSpace([string]$cv.InstallationType)) {
            $installationType = [string]$cv.InstallationType
        }
    } catch {
        # Fallback to CLR OSVersion below
    }

    if ($buildNumber -le 0) {
        $buildNumber = [int][Environment]::OSVersion.Version.Build
    }

    $verSummary = if (-not [string]::IsNullOrWhiteSpace($displayVersion)) {
        "$displayVersion (Build $buildNumber.$ubr)"
    } else {
        "Build $buildNumber.$ubr"
    }

    if (-not [string]::IsNullOrWhiteSpace($installationType) -and ($installationType -ine "Client")) {
        switch ($lang) {
            "zh-CN" { throw "不支持 Windows Server ($verSummary)：LiteShell 仅支持 Windows 11 桌面客户端版。" }
            "zh-TW" { throw "不支援 Windows Server ($verSummary)：LiteShell 僅支援 Windows 11 桌面用戶端版。" }
            default { throw "Unsupported edition '$installationType' ($verSummary): LiteShell only supports Windows 11 Client editions." }
        }
    }

    if ($buildNumber -lt 26100) {
        switch ($lang) {
            "zh-CN" { throw "不支持当前 Windows 版本 ($verSummary)：LiteShell 仅支持 Windows 11 24H2 (Build 26100) 及以上版本。" }
            "zh-TW" { throw "不支援目前 Windows 版本 ($verSummary)：LiteShell 僅支援 Windows 11 24H2 (Build 26100) 以上版本。" }
            default { throw "Unsupported Windows version ($verSummary): LiteShell requires Windows 11 24H2 (Build 26100) or later." }
        }
    }

    return $nativeArch
}

function Test-IsAdministrator {
    $identity = [Security.Principal.WindowsIdentity]::GetCurrent()
    $principal = New-Object Security.Principal.WindowsPrincipal($identity)
    return $principal.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)
}

function Test-IsTemporaryArchivePreviewPath {
    param(
        [string]$CandidatePath
    )
    if ([string]::IsNullOrWhiteSpace($CandidatePath)) {
        return $false
    }

    $fullPath = $CandidatePath
    try {
        $fullPath = [System.IO.Path]::GetFullPath($CandidatePath)
    } catch {
    }

    # Unmistakable virtual/single-file archive preview patterns regardless of temp root
    $anywherePatterns = @(
        '(^|[\\/])Temp\d+_.*\.zip([\\/]|$)',
        '\.zip[\\/]',
        '(^|[\\/])7z[OES][0-9A-Fa-f]{6,}([\\/]|$)',
        '(^|[\\/])Rar\$[A-Za-z0-9]',
        '(^|[\\/])BNZ\.[0-9A-Fa-f]+([\\/]|$)'
    )
    foreach ($pat in $anywherePatterns) {
        if ($fullPath -imatch $pat) {
            return $true
        }
    }

    # Check if located inside %TEMP% or browser/shell INetCache
    $isUnderTempOrCache = ($fullPath -imatch '[\\/]INetCache([\\/]|$)') -or
                          ($fullPath -imatch '[\\/]Temporary Internet Files([\\/]|$)') -or
                          ($fullPath -imatch '[\\/]AppData[\\/]Local[\\/]Temp([\\/]|$)')
    if (-not $isUnderTempOrCache) {
        try {
            $sysTemp = [System.IO.Path]::GetFullPath([System.IO.Path]::GetTempPath()).TrimEnd('\', '/')
            if (-not [string]::IsNullOrWhiteSpace($sysTemp)) {
                if (($fullPath.TrimEnd('\', '/') -ieq $sysTemp) -or
                    $fullPath.StartsWith($sysTemp + "\", [System.StringComparison]::OrdinalIgnoreCase)) {
                    $isUnderTempOrCache = $true
                }
            }
        } catch {
        }
    }

    if ($isUnderTempOrCache) {
        $tempArchivePatterns = @(
            '(^|[\\/])Temp\d+_.*\.zip([\\/]|$)',
            '\.zip([\\/]|$)',
            '(^|[\\/])7z[OES][0-9A-Fa-f]+([\\/]|$)',
            '(^|[\\/])Rar\$',
            '(^|[\\/])BNZ\.',
            '(^|[\\/])wz[0-9a-f]{4}([\\/]|$)'
        )
        foreach ($pat in $tempArchivePatterns) {
            if ($fullPath -imatch $pat) {
                return $true
            }
        }
    }

    return $false
}

function Get-PeBinaryArchitecture {
    param(
        [Parameter(Mandatory = $true)]
        [string]$FilePath
    )

    if (-not (Test-Path -LiteralPath $FilePath -PathType Leaf)) {
        throw "Executable not found at '$FilePath'."
    }

    $fs = New-Object System.IO.FileStream(
        $FilePath,
        [System.IO.FileMode]::Open,
        [System.IO.FileAccess]::Read,
        [System.IO.FileShare]::ReadWrite)
    try {
        if ($fs.Length -lt 0x40) {
            throw "File '$FilePath' is too small to be a valid Win32 PE executable."
        }

        $dosHeader = New-Object byte[] 0x40
        $readDos = $fs.Read($dosHeader, 0, 0x40)
        if ($readDos -lt 0x40 -or $dosHeader[0] -ne 0x4D -or $dosHeader[1] -ne 0x5A) {
            throw "File '$FilePath' does not have a valid MZ DOS header."
        }

        $peOffset = [BitConverter]::ToInt32($dosHeader, 0x3C)
        if ($peOffset -lt 0x40 -or ($peOffset + 6) -gt $fs.Length) {
            throw "File '$FilePath' has an invalid PE header offset (0x$($peOffset.ToString('X')))."
        }

        [void]$fs.Seek($peOffset, [System.IO.SeekOrigin]::Begin)
        $peBuf = New-Object byte[] 6
        $readPe = $fs.Read($peBuf, 0, 6)
        if ($readPe -lt 6 -or
            $peBuf[0] -ne 0x50 -or
            $peBuf[1] -ne 0x45 -or
            $peBuf[2] -ne 0x00 -or
            $peBuf[3] -ne 0x00) {
            throw "File '$FilePath' does not have a valid PE00 signature."
        }

        $machine = [BitConverter]::ToUInt16($peBuf, 4)
        switch ($machine) {
            0x8664 { return "x64" }
            0xAA64 { return "arm64" }
            0x014C { return "x86" }
            default { return ("unknown(0x{0:X4})" -f $machine) }
        }
    } finally {
        $fs.Dispose()
    }
}

function Test-PeManifestRequiresUIAccess {
    param(
        [Parameter(Mandatory = $true)]
        [string]$FilePath
    )

    $bytes = [System.IO.File]::ReadAllBytes($FilePath)
    $latin1 = [System.Text.Encoding]::GetEncoding(28591).GetString($bytes)
    if ($latin1 -match '<requestedExecutionLevel[^>]{0,200}uiAccess\s*=\s*["'']true["'']') {
        return $true
    }
    return $false
}

function Test-IsUnderTrustedSystemDirectory {
    param(
        [Parameter(Mandatory = $true)]
        [string]$TargetDir
    )

    $normTarget = [System.IO.Path]::GetFullPath($TargetDir).TrimEnd('\', '/')
    $trustedCandidates = @(
        $env:ProgramW6432,
        $env:ProgramFiles,
        ${env:ProgramFiles(x86)},
        $env:SystemRoot
    )

    foreach ($rootRaw in $trustedCandidates) {
        if ([string]::IsNullOrWhiteSpace($rootRaw)) {
            continue
        }
        try {
            $normRoot = [System.IO.Path]::GetFullPath($rootRaw).TrimEnd('\', '/')
            if (-not [string]::IsNullOrWhiteSpace($normRoot)) {
                if (($normTarget -ieq $normRoot) -or
                    $normTarget.StartsWith($normRoot + "\", [System.StringComparison]::OrdinalIgnoreCase)) {
                    return $true
                }
            }
        } catch {
        }
    }
    return $false
}

function Test-DirectoryRequiresElevationToWrite {
    param(
        [Parameter(Mandatory = $true)]
        [string]$TargetDir
    )

    if (Test-IsUnderTrustedSystemDirectory -TargetDir $TargetDir) {
        return $true
    }

    $fullTarget = [System.IO.Path]::GetFullPath($TargetDir)
    $createdDir = $false
    try {
        if (-not (Test-Path -LiteralPath $fullTarget)) {
            New-Item -ItemType Directory -Path $fullTarget -Force -ErrorAction Stop | Out-Null
            $createdDir = $true
        }
        $probePath = Join-Path $fullTarget (".ls_write_probe_" + [Guid]::NewGuid().ToString("N") + ".tmp")
        $probeStream = [System.IO.File]::Create($probePath, 1, [System.IO.FileOptions]::DeleteOnClose)
        $probeStream.Dispose()
        if ($createdDir) {
            $items = @(Get-ChildItem -LiteralPath $fullTarget -Force -ErrorAction SilentlyContinue)
            if ($items.Count -eq 0) {
                Remove-Item -LiteralPath $fullTarget -Force -ErrorAction SilentlyContinue
            }
        }
        return $false
    } catch {
        return $true
    }
}

function Set-WinlogonAutoRestartShell {
    param(
        [Parameter(Mandatory = $true)]
        [bool]$Enabled
    )

    if (-not (Test-IsAdministrator)) {
        return $false
    }

    try {
        $winlogonKey = "HKLM:\SOFTWARE\Microsoft\Windows NT\CurrentVersion\Winlogon"
        $dwordVal = if ($Enabled) { 1 } else { 0 }
        Set-ItemProperty -LiteralPath $winlogonKey -Name "AutoRestartShell" -Value $dwordVal -Type DWord -ErrorAction Stop
        Write-Host "[Winlogon] Set HKLM Winlogon\AutoRestartShell = $dwordVal" -ForegroundColor Green
        return $true
    } catch {
        Write-Warning "[Winlogon] Failed to update AutoRestartShell: $($_.Exception.Message)"
        return $false
    }
}

function Remove-ManagedShellProgramsRecursive {
    param(
        [Parameter(Mandatory = $true)]
        [Microsoft.Win32.RegistryKey]$ParentKey,
        [Parameter(Mandatory = $true)]
        [string]$SubKeyName,
        [int]$Depth = 0
    )

    if ($Depth -gt 12) {
        return $false
    }
    if ($Depth -eq 0 -and ($SubKeyName -in @("RdpInit.exe", "RdpShell.exe", "ShellAppRuntime.exe"))) {
        return $false
    }

    $childKey = $null
    try {
        $childKey = $ParentKey.OpenSubKey($SubKeyName, $true)
    } catch {
        return $false
    }
    if ($null -eq $childKey) {
        return $false
    }

    $prunedAny = $false
    $hasManagedMarker = $false
    $nameIsLiteShell = ($SubKeyName -match "(?i)LiteShell")
    $remainingChildren = 0
    $valueCount = 0

    try {
        $markerVal = $childKey.GetValue("LiteShellManaged", $null)
        if ($null -ne $markerVal) {
            try {
                if ([int]$markerVal -eq 1) {
                    $hasManagedMarker = $true
                }
            } catch {
            }
        }

        foreach ($grandChild in @($childKey.GetSubKeyNames())) {
            if (Remove-ManagedShellProgramsRecursive -ParentKey $childKey -SubKeyName $grandChild -Depth ($Depth + 1)) {
                $prunedAny = $true
            }
        }

        $remainingChildren = $childKey.SubKeyCount
        $valueCount = $childKey.ValueCount
    } finally {
        $childKey.Dispose()
    }

    if ($remainingChildren -eq 0 -and ($hasManagedMarker -or $nameIsLiteShell -or ($prunedAny -and $valueCount -eq 0))) {
        try {
            $ParentKey.DeleteSubKey($SubKeyName, $false)
            return $true
        } catch {
            return $false
        }
    }
    return $false
}

function Set-WinlogonShellDesktopSwitchHandling {
    param(
        [Parameter(Mandatory = $true)]
        [bool]$Enabled,
        [string]$WatchdogExePath = ""
    )

    if (-not (Test-IsAdministrator)) {
        return $false
    }

    try {
        $hklm64 = [Microsoft.Win32.RegistryKey]::OpenBaseKey(
            [Microsoft.Win32.RegistryHive]::LocalMachine,
            [Microsoft.Win32.RegistryView]::Registry64)
        $shellProgramsBase = "SOFTWARE\Microsoft\Windows NT\CurrentVersion\Winlogon\ShellPrograms"

        if ($Enabled) {
            $cleanPath = if (-not [string]::IsNullOrWhiteSpace($WatchdogExePath)) { $WatchdogExePath.Trim().Trim('"') } else { "" }
            $candidates = New-Object System.Collections.Generic.List[string]
            [void]$candidates.Add("LiteShell.Watchdog.exe")
            if (-not [string]::IsNullOrWhiteSpace($cleanPath)) {
                # userinit.exe interpolates the verbatim Winlogon\Shell string (including quotes/backslashes)
                [void]$candidates.Add(('"' + $cleanPath + '"'))
                [void]$candidates.Add($cleanPath)
            }
            foreach ($rel in $candidates) {
                $subKey = $hklm64.CreateSubKey("$shellProgramsBase\$rel", $true)
                if ($null -ne $subKey) {
                    $subKey.SetValue("HandlesShellDesktopSwitchEvent", [int]1, [Microsoft.Win32.RegistryValueKind]::DWord)
                    $subKey.SetValue("LiteShellManaged", [int]1, [Microsoft.Win32.RegistryValueKind]::DWord)
                    $subKey.Dispose()
                }
            }
            $hklm64.Dispose()
            Write-Host "[Winlogon] Set HKLM Winlogon\ShellPrograms HandlesShellDesktopSwitchEvent = 1" -ForegroundColor Green
            return $true
        } else {
            $progKey = $hklm64.OpenSubKey($shellProgramsBase, $true)
            if ($null -ne $progKey) {
                foreach ($child in @($progKey.GetSubKeyNames())) {
                    [void](Remove-ManagedShellProgramsRecursive -ParentKey $progKey -SubKeyName $child -Depth 0)
                }
                $progKey.Dispose()
            }
            $hklm64.Dispose()
            return $true
        }
    } catch {
        Write-Warning "[Winlogon] Failed to update ShellPrograms HandlesShellDesktopSwitchEvent: $($_.Exception.Message)"
        return $false
    }
}

function Set-LiteShellArpUninstallEntry {
    param(
        [Parameter(Mandatory = $true)]
        [string]$TargetDeployDir,

        [Parameter(Mandatory = $true)]
        [string]$HostExePath,

        [Parameter(Mandatory = $true)]
        [string]$WatchdogExePath,

        [Parameter(Mandatory = $true)]
        [string]$UninstallScriptPath,

        [bool]$UseMachineHive = $true
    )

    $subKeyPath = "SOFTWARE\Microsoft\Windows\CurrentVersion\Uninstall\LiteShell"
    $displayVer = "1.0.0"
    try {
        if (Test-Path -LiteralPath $HostExePath -PathType Leaf) {
            $verInfo = [System.Diagnostics.FileVersionInfo]::GetVersionInfo($HostExePath)
            if ($null -ne $verInfo -and -not [string]::IsNullOrWhiteSpace($verInfo.ProductVersion)) {
                $rawVer = ([string]$verInfo.ProductVersion).Trim()
                if ($rawVer -match '^(\d+\.\d+\.\d+)(?:\.0)?$') {
                    $displayVer = $Matches[1]
                } else {
                    $displayVer = $rawVer
                }
            }
        }
    } catch {}

    $estimatedKb = 10240
    try {
        if (Test-Path -LiteralPath $TargetDeployDir -PathType Container) {
            $totalBytes = (Get-ChildItem -LiteralPath $TargetDeployDir -Recurse -File -ErrorAction SilentlyContinue |
                Measure-Object -Property Length -Sum).Sum
            if ($null -ne $totalBytes -and [double]$totalBytes -gt 0) {
                $estimatedKb = [Math]::Max(1, [int][Math]::Ceiling([double]$totalBytes / 1024.0))
            }
        }
    } catch {}

    $psExe64 = Join-Path $env:SystemRoot "System32\WindowsPowerShell\v1.0\powershell.exe"
    $uninstallCmd = "`"$psExe64`" -NoProfile -ExecutionPolicy Bypass -File `"$UninstallScriptPath`""
    $installDate = (Get-Date).ToString("yyyyMMdd")

    $hiveEnum = if ($UseMachineHive) {
        [Microsoft.Win32.RegistryHive]::LocalMachine
    } else {
        [Microsoft.Win32.RegistryHive]::CurrentUser
    }

    $rootKey = $null
    try {
        $rootKey = [Microsoft.Win32.RegistryKey]::OpenBaseKey($hiveEnum, [Microsoft.Win32.RegistryView]::Registry64)
        $arpKey = $rootKey.CreateSubKey($subKeyPath, $true)
        if ($null -ne $arpKey) {
            try {
                $arpKey.SetValue("DisplayName", "LiteShell", [Microsoft.Win32.RegistryValueKind]::String)
                $arpKey.SetValue("DisplayVersion", $displayVer, [Microsoft.Win32.RegistryValueKind]::String)
                $arpKey.SetValue("Publisher", "LiteShell Project", [Microsoft.Win32.RegistryValueKind]::String)
                $arpKey.SetValue("DisplayIcon", "$WatchdogExePath,0", [Microsoft.Win32.RegistryValueKind]::String)
                $arpKey.SetValue("InstallLocation", $TargetDeployDir, [Microsoft.Win32.RegistryValueKind]::String)
                $arpKey.SetValue("InstallDate", $installDate, [Microsoft.Win32.RegistryValueKind]::String)
                $arpKey.SetValue("UninstallString", $uninstallCmd, [Microsoft.Win32.RegistryValueKind]::String)
                $arpKey.SetValue("EstimatedSize", [int]$estimatedKb, [Microsoft.Win32.RegistryValueKind]::DWord)
                $arpKey.SetValue("NoModify", [int]1, [Microsoft.Win32.RegistryValueKind]::DWord)
                $arpKey.SetValue("NoRepair", [int]1, [Microsoft.Win32.RegistryValueKind]::DWord)
            } finally {
                $arpKey.Dispose()
            }
            $hiveLabel = if ($UseMachineHive) { "HKLM" } else { "HKCU" }
            Write-Host "[ARP] Registered $hiveLabel Uninstall entry (v$displayVer, ~$estimatedKb KB)." -ForegroundColor Green
        }
    } catch {
        Write-Warning "[ARP] Failed to register Uninstall entry: $($_.Exception.Message)"
    } finally {
        if ($null -ne $rootKey) { $rootKey.Dispose() }
    }
}

function Remove-LiteShellArpUninstallEntry {
    param(
        [bool]$UseMachineHive = $true
    )

    $subKeyPath = "SOFTWARE\Microsoft\Windows\CurrentVersion\Uninstall\LiteShell"
    $hiveEnum = if ($UseMachineHive) {
        [Microsoft.Win32.RegistryHive]::LocalMachine
    } else {
        [Microsoft.Win32.RegistryHive]::CurrentUser
    }

    $rootKey = $null
    try {
        $rootKey = [Microsoft.Win32.RegistryKey]::OpenBaseKey($hiveEnum, [Microsoft.Win32.RegistryView]::Registry64)
        $rootKey.DeleteSubKeyTree($subKeyPath, $false)
    } catch {
    } finally {
        if ($null -ne $rootKey) { $rootKey.Dispose() }
    }
}

function Resolve-InteractiveSessionAccount {
    param(
        [Parameter(Mandatory = $true)]
        [int]$SessionId
    )

    $fallbackIdentity = [Security.Principal.WindowsIdentity]::GetCurrent()
    $result = @{
        UserName = $fallbackIdentity.Name
        UserSid  = $fallbackIdentity.User.Value
    }

    try {
        $candidates = @(Get-CimInstance Win32_Process -Filter "SessionId = $SessionId AND (Name = 'sihost.exe' OR Name = 'explorer.exe' OR Name = 'taskhostw.exe')" -ErrorAction Stop)
        foreach ($proc in $candidates) {
            $ownerRes = Invoke-CimMethod -InputObject $proc -MethodName GetOwner -ErrorAction SilentlyContinue
            $sidRes = Invoke-CimMethod -InputObject $proc -MethodName GetOwnerSid -ErrorAction SilentlyContinue
            if ($null -ne $ownerRes -and $ownerRes.ReturnValue -eq 0 -and -not [string]::IsNullOrWhiteSpace($ownerRes.User)) {
                $acctName = if (-not [string]::IsNullOrWhiteSpace($ownerRes.Domain)) {
                    "$($ownerRes.Domain)\$($ownerRes.User)"
                } else {
                    $ownerRes.User
                }
                $result.UserName = $acctName
                if ($null -ne $sidRes -and $sidRes.ReturnValue -eq 0 -and -not [string]::IsNullOrWhiteSpace($sidRes.Sid)) {
                    $result.UserSid = $sidRes.Sid
                }
                break
            }
        }
    } catch {
        # Keep current identity fallback
    }

    return $result
}

function Invoke-WatchdogCli {
    param(
        [Parameter(Mandatory = $true)]
        [string]$WatchdogExe,
        [Parameter(Mandatory = $true)]
        [string]$Arguments
    )

    if (-not (Test-Path -LiteralPath $WatchdogExe)) {
        throw "LiteShell.Watchdog.exe not found at '$WatchdogExe'."
    }

    # LiteShell.Watchdog.exe is a WIN32 GUI subsystem executable.
    # Always use Start-Process -Wait -PassThru so PowerShell blocks until completion and reads ExitCode.
    $proc = Start-Process -FilePath $WatchdogExe -ArgumentList $Arguments -WorkingDirectory "$env:SystemRoot\System32" -Wait -PassThru
    if ($null -eq $proc) {
        throw "Failed to execute '$WatchdogExe $Arguments'."
    }
    return [int]$proc.ExitCode
}

function Clear-DirectoryVerbsAndAppPathsAtRoot {
    param(
        [Parameter(Mandatory = $true)]
        [string]$UserHiveRoot
    )

    if (-not (Test-Path -LiteralPath $UserHiveRoot)) {
        return
    }

    $classVerbSets = @(
        @{ Class = "Directory";        Verbs = @("open", "explore") }
        @{ Class = "Drive";            Verbs = @("open", "explore") }
        @{ Class = "CompressedFolder"; Verbs = @("open", "explore") }
        @{ Class = "Windows.IsoFile";  Verbs = @("mount", "open") }
        @{ Class = "Windows.VhdFile";  Verbs = @("mount", "open") }
    )
    foreach ($entry in $classVerbSets) {
        $cls = $entry.Class
        $shellKey = Join-Path $UserHiveRoot "Software\Classes\$cls\shell"
        $removedAnyCmd = $false
        foreach ($verb in $entry.Verbs) {
            $verbKey = Join-Path $shellKey $verb
            $cmdKey = Join-Path $verbKey "command"
            if (Test-Path -LiteralPath $cmdKey) {
                $managed = Get-ItemProperty -LiteralPath $cmdKey -Name "LiteShellManaged" -ErrorAction SilentlyContinue
                if ($null -ne $managed -and [int]$managed.LiteShellManaged -eq 1) {
                    Remove-Item -LiteralPath $verbKey -Recurse -Force -ErrorAction SilentlyContinue
                    $removedAnyCmd = $true
                }
            }
        }
        if (Test-Path -LiteralPath $shellKey) {
            $shellProps = Get-ItemProperty -LiteralPath $shellKey -ErrorAction SilentlyContinue
            $shellManaged = ($null -ne $shellProps) -and ($null -ne $shellProps.LiteShellManaged) -and ([int]$shellProps.LiteShellManaged -eq 1)
            if ($shellManaged) {
                Remove-ItemProperty -LiteralPath $shellKey -Name "(Default)" -ErrorAction SilentlyContinue
                Remove-ItemProperty -LiteralPath $shellKey -Name "LiteShellManaged" -ErrorAction SilentlyContinue
            }
            if ($removedAnyCmd -or $shellManaged) {
                $kShell = Get-Item -LiteralPath $shellKey -ErrorAction SilentlyContinue
                if ($null -ne $kShell -and $kShell.SubKeyCount -eq 0 -and $kShell.ValueCount -eq 0) {
                    Remove-Item -LiteralPath $shellKey -Force -ErrorAction SilentlyContinue
                }
            }
        }
    }

    $explorerAppPathKey = Join-Path $UserHiveRoot "Software\Microsoft\Windows\CurrentVersion\App Paths\explorer.exe"
    if (Test-Path -LiteralPath $explorerAppPathKey) {
        $apProps = Get-ItemProperty -LiteralPath $explorerAppPathKey -ErrorAction SilentlyContinue
        $apManaged = ($null -ne $apProps) -and ($null -ne $apProps.LiteShellManaged) -and ([int]$apProps.LiteShellManaged -eq 1)
        $apDef = if ($null -ne $apProps) { [string]$apProps.'(default)' } else { "" }
        if ($apManaged -or ($apDef -match "(?i)liteshell")) {
            Remove-Item -LiteralPath $explorerAppPathKey -Recurse -Force -ErrorAction SilentlyContinue
        }
    }
}

function Sync-UserWinlogonShellRegistry {
    param(
        [string]$UserSid,
        [string]$WatchdogExe,
        [string]$HostExe,
        [switch]$DeferDirectoryVerbs
    )

    if ([string]::IsNullOrWhiteSpace($UserSid)) {
        return
    }

    $currentSid = [Security.Principal.WindowsIdentity]::GetCurrent().User.Value
    if ($UserSid -eq $currentSid) {
        return
    }

    $userHiveRoot = "Registry::HKEY_USERS\$UserSid"
    if (-not (Test-Path -LiteralPath $userHiveRoot)) {
        return
    }

    $winlogonPath = Join-Path $userHiveRoot "Software\Microsoft\Windows NT\CurrentVersion\Winlogon"
    if (-not (Test-Path -LiteralPath $winlogonPath)) {
        New-Item -Path $winlogonPath -Force | Out-Null
    }
    Set-ItemProperty -LiteralPath $winlogonPath -Name "Shell" -Value "`"$WatchdogExe`"" -Type String

    if ($DeferDirectoryVerbs) {
        Clear-DirectoryVerbsAndAppPathsAtRoot -UserHiveRoot $userHiveRoot
        return
    }

    $openCmd = "`"$HostExe`" `"%1`""
    foreach ($cls in @("Directory", "Drive", "CompressedFolder")) {
        $shellKey = Join-Path $userHiveRoot "Software\Classes\$cls\shell"
        if (-not (Test-Path -LiteralPath $shellKey)) {
            New-Item -Path $shellKey -Force | Out-Null
        }

        $wroteOpenVerb = $false
        foreach ($verb in @("open", "explore")) {
            $verbKey = Join-Path $shellKey $verb
            $cmdKey = Join-Path $verbKey "command"
            if (Test-Path -LiteralPath $cmdKey) {
                $existingProps = Get-ItemProperty -LiteralPath $cmdKey -ErrorAction SilentlyContinue
                $isManaged = ($null -ne $existingProps) -and ($null -ne $existingProps.LiteShellManaged) -and ([int]$existingProps.LiteShellManaged -eq 1)
                if (-not $isManaged) {
                    $existingDef = if ($null -ne $existingProps) { [string]$existingProps.'(default)' } else { "" }
                    $existingDelegate = if ($null -ne $existingProps) { [string]$existingProps.DelegateExecute } else { "" }
                    if (((-not [string]::IsNullOrWhiteSpace($existingDef)) -and ($existingDef -notmatch "(?i)liteshell")) -or
                        (-not [string]::IsNullOrWhiteSpace($existingDelegate))) {
                        continue
                    }
                }
            } else {
                New-Item -Path $cmdKey -Force | Out-Null
            }
            if ($verb -eq "explore") {
                Set-ItemProperty -LiteralPath $verbKey -Name "ProgrammaticAccessOnly" -Value "" -Type String
                Set-ItemProperty -LiteralPath $verbKey -Name "LiteShellManaged" -Value 1 -Type DWord
            }
            Set-ItemProperty -LiteralPath $cmdKey -Name "(Default)" -Value $openCmd -Type String
            Set-ItemProperty -LiteralPath $cmdKey -Name "LiteShellManaged" -Value 1 -Type DWord
            Set-ItemProperty -LiteralPath $cmdKey -Name "DelegateExecute" -Value "" -Type String
            if ($verb -eq "open") {
                $wroteOpenVerb = $true
            }
        }

        if ($wroteOpenVerb) {
            $shellProps = Get-ItemProperty -LiteralPath $shellKey -ErrorAction SilentlyContinue
            $shellManaged = ($null -ne $shellProps) -and ($null -ne $shellProps.LiteShellManaged) -and ([int]$shellProps.LiteShellManaged -eq 1)
            $shellDef = if ($null -ne $shellProps) { [string]$shellProps.'(default)' } else { "" }
            if ($shellManaged -or [string]::IsNullOrWhiteSpace($shellDef) -or ($shellDef -ieq "none") -or ($shellDef -ieq "open")) {
                Set-ItemProperty -LiteralPath $shellKey -Name "(Default)" -Value "open" -Type String
                Set-ItemProperty -LiteralPath $shellKey -Name "LiteShellManaged" -Value 1 -Type DWord
            }
        }
    }

    foreach ($imgCls in @("Windows.IsoFile", "Windows.VhdFile")) {
        $shellKey = Join-Path $userHiveRoot "Software\Classes\$imgCls\shell"
        if (-not (Test-Path -LiteralPath $shellKey)) {
            New-Item -Path $shellKey -Force | Out-Null
        }
        $wroteMountVerb = $false
        foreach ($verb in @("mount", "open")) {
            $verbKey = Join-Path $shellKey $verb
            $cmdKey = Join-Path $verbKey "command"
            if (Test-Path -LiteralPath $cmdKey) {
                $existingProps = Get-ItemProperty -LiteralPath $cmdKey -ErrorAction SilentlyContinue
                $isManaged = ($null -ne $existingProps) -and ($null -ne $existingProps.LiteShellManaged) -and ([int]$existingProps.LiteShellManaged -eq 1)
                if (-not $isManaged) {
                    $existingDef = if ($null -ne $existingProps) { [string]$existingProps.'(default)' } else { "" }
                    $existingDelegate = if ($null -ne $existingProps) { [string]$existingProps.DelegateExecute } else { "" }
                    if (((-not [string]::IsNullOrWhiteSpace($existingDef)) -and ($existingDef -notmatch "(?i)liteshell")) -or
                        (-not [string]::IsNullOrWhiteSpace($existingDelegate))) {
                        continue
                    }
                }
            } else {
                New-Item -Path $cmdKey -Force | Out-Null
            }
            if ($verb -eq "mount") {
                Set-ItemProperty -LiteralPath $verbKey -Name "ExplorerCommandHandler" -Value "" -Type String
                Set-ItemProperty -LiteralPath $verbKey -Name "LiteShellManaged" -Value 1 -Type DWord
                $wroteMountVerb = $true
            } else {
                Set-ItemProperty -LiteralPath $verbKey -Name "ProgrammaticAccessOnly" -Value "" -Type String
                Set-ItemProperty -LiteralPath $verbKey -Name "LiteShellManaged" -Value 1 -Type DWord
            }
            Set-ItemProperty -LiteralPath $cmdKey -Name "(Default)" -Value $openCmd -Type String
            Set-ItemProperty -LiteralPath $cmdKey -Name "LiteShellManaged" -Value 1 -Type DWord
            Set-ItemProperty -LiteralPath $cmdKey -Name "DelegateExecute" -Value "" -Type String
        }
        if ($wroteMountVerb) {
            $shellProps = Get-ItemProperty -LiteralPath $shellKey -ErrorAction SilentlyContinue
            $shellManaged = ($null -ne $shellProps) -and ($null -ne $shellProps.LiteShellManaged) -and ([int]$shellProps.LiteShellManaged -eq 1)
            $shellDef = if ($null -ne $shellProps) { [string]$shellProps.'(default)' } else { "" }
            if ($shellManaged -or [string]::IsNullOrWhiteSpace($shellDef) -or ($shellDef -ieq "none") -or ($shellDef -ieq "mount")) {
                Set-ItemProperty -LiteralPath $shellKey -Name "(Default)" -Value "mount" -Type String
                Set-ItemProperty -LiteralPath $shellKey -Name "LiteShellManaged" -Value 1 -Type DWord
            }
        }
    }

    $explorerAppPathKey = Join-Path $userHiveRoot "Software\Microsoft\Windows\CurrentVersion\App Paths\explorer.exe"
    $canWriteExplorerAppPath = $true
    if (Test-Path -LiteralPath $explorerAppPathKey) {
        $apProps = Get-ItemProperty -LiteralPath $explorerAppPathKey -ErrorAction SilentlyContinue
        $apManaged = ($null -ne $apProps) -and ($null -ne $apProps.LiteShellManaged) -and ([int]$apProps.LiteShellManaged -eq 1)
        if (-not $apManaged) {
            $apDef = if ($null -ne $apProps) { [string]$apProps.'(default)' } else { "" }
            if ((-not [string]::IsNullOrWhiteSpace($apDef)) -and ($apDef -notmatch "(?i)liteshell")) {
                $canWriteExplorerAppPath = $false
            }
        }
    } else {
        New-Item -Path $explorerAppPathKey -Force | Out-Null
    }
    if ($canWriteExplorerAppPath) {
        Set-ItemProperty -LiteralPath $explorerAppPathKey -Name "(Default)" -Value $HostExe -Type String
        $hostDir = Split-Path -Parent $HostExe
        if (-not [string]::IsNullOrWhiteSpace($hostDir)) {
            Set-ItemProperty -LiteralPath $explorerAppPathKey -Name "Path" -Value $hostDir -Type String
        }
        Set-ItemProperty -LiteralPath $explorerAppPathKey -Name "LiteShellManaged" -Value 1 -Type DWord
    }
}

function Resolve-UserShellFolderPaths {
    param(
        [string]$UserSid = ""
    )

    $desktopDir = ""
    $programsDir = ""
    $currentSid = ""
    try {
        $currentSid = [Security.Principal.WindowsIdentity]::GetCurrent().User.Value
    } catch {
        $currentSid = ""
    }

    if ([string]::IsNullOrWhiteSpace($UserSid) -or ($UserSid -ieq $currentSid)) {
        try { $desktopDir = [Environment]::GetFolderPath("Desktop") } catch {}
        try { $programsDir = [Environment]::GetFolderPath("Programs") } catch {}
        return [PSCustomObject]@{
            Desktop           = $desktopDir
            StartMenuPrograms = $programsDir
        }
    }

    $profileDir = ""
    try {
        $profKey = "HKLM:\SOFTWARE\Microsoft\Windows NT\CurrentVersion\ProfileList\$UserSid"
        if (Test-Path -LiteralPath $profKey) {
            $profProp = Get-ItemProperty -LiteralPath $profKey -Name "ProfileImagePath" -ErrorAction SilentlyContinue
            if ($null -ne $profProp -and -not [string]::IsNullOrWhiteSpace($profProp.ProfileImagePath)) {
                $profileDir = [Environment]::ExpandEnvironmentVariables([string]$profProp.ProfileImagePath)
            }
        }
    } catch {}

    try {
        $usersHive = [Microsoft.Win32.RegistryKey]::OpenBaseKey(
            [Microsoft.Win32.RegistryHive]::Users,
            [Microsoft.Win32.RegistryView]::Registry64
        )
        try {
            $usfKey = $usersHive.OpenSubKey("$UserSid\Software\Microsoft\Windows\CurrentVersion\Explorer\User Shell Folders", $false)
            if ($null -ne $usfKey) {
                try {
                    foreach ($pair in @(@("Desktop", "desktop"), @("Programs", "programs"))) {
                        $raw = $usfKey.GetValue($pair[0], $null, [Microsoft.Win32.RegistryValueOptions]::DoNotExpandEnvironmentNames)
                        if ($null -ne $raw -and -not [string]::IsNullOrWhiteSpace([string]$raw)) {
                            $val = [string]$raw
                            if (-not [string]::IsNullOrWhiteSpace($profileDir)) {
                                $val = $val -ireplace "%USERPROFILE%", $profileDir
                            }
                            $val = [Environment]::ExpandEnvironmentVariables($val)
                            if ($pair[1] -eq "desktop") {
                                $desktopDir = $val
                            } else {
                                $programsDir = $val
                            }
                        }
                    }
                } finally {
                    $usfKey.Dispose()
                }
            }
        } finally {
            $usersHive.Dispose()
        }
    } catch {}

    if ([string]::IsNullOrWhiteSpace($desktopDir) -and -not [string]::IsNullOrWhiteSpace($profileDir)) {
        $desktopDir = Join-Path $profileDir "Desktop"
    }
    if ([string]::IsNullOrWhiteSpace($programsDir) -and -not [string]::IsNullOrWhiteSpace($profileDir)) {
        $programsDir = Join-Path $profileDir "AppData\Roaming\Microsoft\Windows\Start Menu\Programs"
    }

    return [PSCustomObject]@{
        Desktop           = $desktopDir
        StartMenuPrograms = $programsDir
    }
}

function Install-LiteShellSwitchShortcuts {
    param(
        [Parameter(Mandatory = $true)]
        [string]$WatchdogExe,

        [Parameter(Mandatory = $true)]
        [string]$DeployDir,

        [string]$UserSid = "",

        [string]$UiLang = "en-US"
    )

    if (-not (Test-Path -LiteralPath $WatchdogExe -PathType Leaf)) {
        return
    }

    $folders = Resolve-UserShellFolderPaths -UserSid $UserSid
    $desc = switch ($UiLang) {
        "zh-CN" { "切换至 LiteShell 桌面" }
        "zh-TW" { "切換至 LiteShell 桌面" }
        default { "Switch to LiteShell" }
    }

    $targets = New-Object System.Collections.Generic.List[string]
    if (-not [string]::IsNullOrWhiteSpace($folders.StartMenuPrograms) -and (Test-Path -LiteralPath $folders.StartMenuPrograms -PathType Container)) {
        $startMenuDir = Join-Path $folders.StartMenuPrograms "LiteShell"
        if (-not (Test-Path -LiteralPath $startMenuDir -PathType Container)) {
            New-Item -ItemType Directory -Path $startMenuDir -Force | Out-Null
        }
        [void]$targets.Add((Join-Path $startMenuDir "LiteShell.lnk"))
    }

    if ($targets.Count -eq 0) {
        return
    }

    $wsh = $null
    try {
        $wsh = New-Object -ComObject WScript.Shell
        foreach ($lnkPath in $targets) {
            $sc = $null
            try {
                $sc = $wsh.CreateShortcut($lnkPath)
                $sc.TargetPath = $WatchdogExe
                $sc.Arguments = "--switch-to-liteshell"
                $sc.WorkingDirectory = $DeployDir
                $sc.IconLocation = "$WatchdogExe,0"
                $sc.Description = $desc
                $sc.Save()
            } finally {
                if ($null -ne $sc) {
                    [void][System.Runtime.InteropServices.Marshal]::ReleaseComObject($sc)
                }
            }
        }
        Write-Host "[Shortcut] Created/updated LiteShell Start Menu switch shortcut." -ForegroundColor Green
    } catch {
        Write-Warning "[Shortcut] Failed to create LiteShell switch shortcut: $($_.Exception.Message)"
    } finally {
        if ($null -ne $wsh) {
            [void][System.Runtime.InteropServices.Marshal]::ReleaseComObject($wsh)
        }
    }
}

function Restore-UserWinlogonShellAtRoot {
    param(
        [Parameter(Mandatory = $true)]
        [string]$UserHiveRoot
    )

    if (-not (Test-Path -LiteralPath $UserHiveRoot)) {
        return
    }

    $winlogonPath = Join-Path $UserHiveRoot "Software\Microsoft\Windows NT\CurrentVersion\Winlogon"
    if (Test-Path -LiteralPath $winlogonPath) {
        $wlProps = Get-ItemProperty -LiteralPath $winlogonPath -ErrorAction SilentlyContinue
        $wlShell = if ($null -ne $wlProps) { [string]$wlProps.Shell } else { "" }
        if ([string]::IsNullOrWhiteSpace($wlShell) -or ($wlShell -match "(?i)liteshell")) {
            Remove-ItemProperty -LiteralPath $winlogonPath -Name "Shell" -ErrorAction SilentlyContinue
        }
    }

    Clear-DirectoryVerbsAndAppPathsAtRoot -UserHiveRoot $UserHiveRoot

    $imeCompatRoot = Join-Path $UserHiveRoot "Software\LiteShell\ImeCompat"
    if (Test-Path -LiteralPath $imeCompatRoot) {
        $anyTsfRestored = $false
        $anyTkRestored = $false
        $tsfRootHadNoSubKey = $false
        $subkeysToPrune = New-Object System.Collections.Generic.List[string]
        foreach ($entry in @(Get-ChildItem -LiteralPath $imeCompatRoot -ErrorAction SilentlyContinue)) {
            $isTkEntry = ($entry.PSChildName -match "^(?i)TK_")
            $props = Get-ItemProperty -LiteralPath $entry.PSPath -ErrorAction SilentlyContinue
            if ($null -ne $props) {
                $subKey = [string]$props.SubKey
                $valName = [string]$props.ValueName
                $isValidTarget = ($subKey -notmatch "\.\.") -and (
                    (($subKey -match "^(?i)Software\\Microsoft\\Input\\TSF\\Tsf3Override(\\.+)?$") -and ($valName -match "^(?i)NoTsf3Override")) -or
                    (($subKey -ieq "Software\Microsoft\InputMethod\Settings\CHS") -and ($valName -ieq "UseLegacyPinyin")) -or
                    (($subKey -ieq "Software\Microsoft\Input") -and ($valName -in @("IsInputAppPreloadEnabled", "InputAppId"))) -or
                    (($subKey -ieq "Software\Microsoft\Windows\CurrentVersion\TouchKeyboard") -and ($valName -in @("DisableXamlIslandExperience", "DisableNewKeyboardExperience"))) -or
                    (($subKey -ieq "Software\Microsoft\TabletTip\1.7") -and ($valName -in @("DisableXamlIslandExperience", "DisableNewKeyboardExperience", "EnableDesktopModeAutoInvoke", "TouchKeyboardTapInvoke", "TipbandDesiredVisibility")))
                )
                if ($isValidTarget) {
                    $ovrPath = Join-Path $UserHiveRoot $subKey
                    if (Test-Path -LiteralPath $ovrPath) {
                        $hadValue = if ($null -ne $props.HadValue) { [int]$props.HadValue } else { 0 }
                        $valType = if ($null -ne $props.ValueType) { [int]$props.ValueType } else { 4 }
                        if ($hadValue -ne 0) {
                            if ($valType -eq 1) {
                                Set-ItemProperty -LiteralPath $ovrPath -Name $valName -Value ([string]$props.OriginalStrData) -Type String -ErrorAction SilentlyContinue
                            } else {
                                Set-ItemProperty -LiteralPath $ovrPath -Name $valName -Value ([int]$props.OriginalData) -Type DWord -ErrorAction SilentlyContinue
                            }
                        } else {
                            Remove-ItemProperty -LiteralPath $ovrPath -Name $valName -ErrorAction SilentlyContinue
                        }
                        if ($isTkEntry) { $anyTkRestored = $true }
                        if ($valName -match "^(?i)NoTsf3Override") { $anyTsfRestored = $true }
                    }
                    $hadSubKey = if ($null -ne $props.HadSubKey) { [int]$props.HadSubKey } else { 1 }
                    if ($hadSubKey -eq 0) {
                        if ($subKey -ieq "Software\Microsoft\Input\TSF\Tsf3Override") {
                            $tsfRootHadNoSubKey = $true
                        }
                        if (-not ($subkeysToPrune | Where-Object { $_ -ieq $subKey })) {
                            [void]$subkeysToPrune.Add($subKey)
                        }
                    }
                }
            }
        }
        foreach ($pruneSub in @($subkeysToPrune | Sort-Object Length -Descending)) {
            $prunePath = Join-Path $UserHiveRoot $pruneSub
            if (Test-Path -LiteralPath $prunePath) {
                $k = Get-Item -LiteralPath $prunePath -ErrorAction SilentlyContinue
                if ($null -ne $k -and $k.SubKeyCount -eq 0 -and $k.ValueCount -eq 0) {
                    Remove-Item -LiteralPath $prunePath -Force -ErrorAction SilentlyContinue
                }
            }
        }
        Remove-Item -LiteralPath $imeCompatRoot -Recurse -Force -ErrorAction SilentlyContinue
        $lsRoot = Join-Path $UserHiveRoot "Software\LiteShell"
        if (Test-Path -LiteralPath $lsRoot) {
            $kLs = Get-Item -LiteralPath $lsRoot -ErrorAction SilentlyContinue
            if ($null -ne $kLs -and $kLs.SubKeyCount -eq 0 -and $kLs.ValueCount -eq 0) {
                Remove-Item -LiteralPath $lsRoot -Force -ErrorAction SilentlyContinue
            }
        }
        if ($anyTsfRestored) {
            $tsfRoot = Join-Path $UserHiveRoot "Software\Microsoft\Input\TSF\Tsf3Override"
            if (Test-Path -LiteralPath $tsfRoot) {
                $curDummy = (Get-ItemProperty -LiteralPath $tsfRoot -Name "DummyValue" -ErrorAction SilentlyContinue).DummyValue
                $nextDummy = if ($curDummy -eq 1) { 0 } else { 1 }
                Set-ItemProperty -LiteralPath $tsfRoot -Name "DummyValue" -Value $nextDummy -Type DWord -ErrorAction SilentlyContinue
                if ($tsfRootHadNoSubKey) {
                    Remove-ItemProperty -LiteralPath $tsfRoot -Name "DummyValue" -ErrorAction SilentlyContinue
                    $kTsf = Get-Item -LiteralPath $tsfRoot -ErrorAction SilentlyContinue
                    if ($null -ne $kTsf -and $kTsf.SubKeyCount -eq 0 -and $kTsf.ValueCount -eq 0) {
                        Remove-Item -LiteralPath $tsfRoot -Force -ErrorAction SilentlyContinue
                    }
                }
            }
        }
        if ($anyTkRestored) {
            Get-Process -Name "TabTip", "TabTip32" -ErrorAction SilentlyContinue | Stop-Process -Force -ErrorAction SilentlyContinue
        }
    }
}

function Restore-UserWinlogonShellRegistry {
    param(
        [string]$UserSid = ""
    )

    Restore-UserWinlogonShellAtRoot -UserHiveRoot "Registry::HKEY_CURRENT_USER"

    if (-not [string]::IsNullOrWhiteSpace($UserSid)) {
        $currentSid = [Security.Principal.WindowsIdentity]::GetCurrent().User.Value
        if ($UserSid -ine $currentSid) {
            Restore-UserWinlogonShellAtRoot -UserHiveRoot "Registry::HKEY_USERS\$UserSid"
        }
    }
}

function Stop-RunningLiteShellGracefully {
    param(
        [int]$SessionId = -1,
        [switch]$PreserveIme
    )

    $watchdogs = @(Get-Process -Name "LiteShell.Watchdog" -ErrorAction SilentlyContinue |
        Where-Object { $SessionId -lt 0 -or $_.SessionId -eq $SessionId })
    $hosts = @(Get-Process -Name "LiteShell.Host" -ErrorAction SilentlyContinue |
        Where-Object { $SessionId -lt 0 -or $_.SessionId -eq $SessionId })
    $uiAccesses = @(Get-Process -Name "LiteShell.UIAccess" -ErrorAction SilentlyContinue |
        Where-Object { $SessionId -lt 0 -or $_.SessionId -eq $SessionId })
    $workers = @(Get-Process -Name "LiteShell.Worker" -ErrorAction SilentlyContinue |
        Where-Object { $SessionId -lt 0 -or $_.SessionId -eq $SessionId })

    if ($watchdogs.Count -eq 0 -and $hosts.Count -eq 0 -and $uiAccesses.Count -eq 0 -and $workers.Count -eq 0) {
        return $false
    }

    Write-Host "[Deploy] Detected running LiteShell instance (Watchdog=$($watchdogs.Count), Host=$($hosts.Count), UIAccess=$($uiAccesses.Count), Worker=$($workers.Count)). Stopping cleanly..." -ForegroundColor Yellow

    # 1. Request clean IPC exit first so Host flushes state/*.toml and Watchdog exits cleanly without launching Explorer
    if ($watchdogs.Count -gt 0 -or $hosts.Count -gt 0) {
        $pipeNames = New-Object System.Collections.Generic.HashSet[string]
        $selfSessionId = (Get-Process -Id $PID).SessionId
        [void]$pipeNames.Add("LiteShell_Host_CommandPipe_S$selfSessionId")
        if ($SessionId -ge 0) {
            [void]$pipeNames.Add("LiteShell_Host_CommandPipe_S$SessionId")
        }
        foreach ($hp in $hosts) {
            [void]$pipeNames.Add("LiteShell_Host_CommandPipe_S$($hp.SessionId)")
        }
        [void]$pipeNames.Add("LiteShell_Host_CommandPipe")

        $exitCmd = if ($PreserveIme) { "LiteShell.Host.exe --exit --preserve-ime`0" } else { "LiteShell.Host.exe --exit`0" }
        $payload = [System.Text.Encoding]::Unicode.GetBytes($exitCmd)
        foreach ($pn in $pipeNames) {
            try {
                $pipe = New-Object System.IO.Pipes.NamedPipeClientStream(".", $pn, [System.IO.Pipes.PipeDirection]::Out)
                $pipe.Connect(180)
                $pipe.Write($payload, 0, $payload.Length)
                $pipe.Flush()
                $pipe.Dispose()
            } catch {
                # Pipe unavailable; continue to next candidate
            }
        }

        $deadline = (Get-Date).AddMilliseconds(2200)
        while ((Get-Date) -lt $deadline) {
            $remW = @(Get-Process -Name "LiteShell.Watchdog" -ErrorAction SilentlyContinue |
                Where-Object { $SessionId -lt 0 -or $_.SessionId -eq $SessionId })
            $remH = @(Get-Process -Name "LiteShell.Host" -ErrorAction SilentlyContinue |
                Where-Object { $SessionId -lt 0 -or $_.SessionId -eq $SessionId })
            $remUi = @(Get-Process -Name "LiteShell.UIAccess" -ErrorAction SilentlyContinue |
                Where-Object { $SessionId -lt 0 -or $_.SessionId -eq $SessionId })
            if ($remW.Count -eq 0 -and $remH.Count -eq 0 -and $remUi.Count -eq 0) {
                break
            }
            Start-Sleep -Milliseconds 120
        }
    }

    # 2. Force-terminate Watchdog FIRST (prevents Watchdog respawning Host or tripping Explorer fallback), then Host, UIAccess & any Worker
    Get-Process -Name "LiteShell.Watchdog" -ErrorAction SilentlyContinue |
        Where-Object { $SessionId -lt 0 -or $_.SessionId -eq $SessionId } |
        Stop-Process -Force -ErrorAction SilentlyContinue
    Start-Sleep -Milliseconds 100
    Get-Process -Name "LiteShell.Host" -ErrorAction SilentlyContinue |
        Where-Object { $SessionId -lt 0 -or $_.SessionId -eq $SessionId } |
        Stop-Process -Force -ErrorAction SilentlyContinue
    Get-Process -Name "LiteShell.UIAccess" -ErrorAction SilentlyContinue |
        Where-Object { $SessionId -lt 0 -or $_.SessionId -eq $SessionId } |
        Stop-Process -Force -ErrorAction SilentlyContinue
    Get-Process -Name "LiteShell.Worker" -ErrorAction SilentlyContinue |
        Where-Object { $SessionId -lt 0 -or $_.SessionId -eq $SessionId } |
        Stop-Process -Force -ErrorAction SilentlyContinue

    # 3. Wait until kernel releases image file locks
    $lockDeadline = (Get-Date).AddMilliseconds(2500)
    while ((Get-Date) -lt $lockDeadline) {
        $remW = @(Get-Process -Name "LiteShell.Watchdog" -ErrorAction SilentlyContinue |
            Where-Object { $SessionId -lt 0 -or $_.SessionId -eq $SessionId })
        $remH = @(Get-Process -Name "LiteShell.Host" -ErrorAction SilentlyContinue |
            Where-Object { $SessionId -lt 0 -or $_.SessionId -eq $SessionId })
        $remUi = @(Get-Process -Name "LiteShell.UIAccess" -ErrorAction SilentlyContinue |
            Where-Object { $SessionId -lt 0 -or $_.SessionId -eq $SessionId })
        $remWk = @(Get-Process -Name "LiteShell.Worker" -ErrorAction SilentlyContinue |
            Where-Object { $SessionId -lt 0 -or $_.SessionId -eq $SessionId })
        if ($remW.Count -eq 0 -and $remH.Count -eq 0 -and $remUi.Count -eq 0 -and $remWk.Count -eq 0) {
            break
        }
        Start-Sleep -Milliseconds 100
    }
    Start-Sleep -Milliseconds 150
    return $true
}

function Test-IsLiteShellActiveInSession {
    param(
        [Parameter(Mandatory = $true)]
        [int]$SessionId
    )

    $lsWatchdogs = @(Get-Process -Name "LiteShell.Watchdog" -ErrorAction SilentlyContinue |
        Where-Object { $_.SessionId -eq $SessionId })
    $lsHosts = @(Get-Process -Name "LiteShell.Host" -ErrorAction SilentlyContinue |
        Where-Object { $_.SessionId -eq $SessionId })

    if ($lsWatchdogs.Count -eq 0 -and $lsHosts.Count -eq 0) {
        return $false
    }

    $selfSessionId = (Get-Process -Id $PID).SessionId
    $canQueryDesktopWindows = ($SessionId -eq $selfSessionId) -and [LiteShellDeployWin32]::IsCurrentThreadOnDefaultDesktop()
    if ($canQueryDesktopWindows) {
        $explorerPids = New-Object System.Collections.Generic.HashSet[int]
        foreach ($ep in @(Get-Process -Name "explorer" -ErrorAction SilentlyContinue | Where-Object { $_.SessionId -eq $SessionId })) {
            [void]$explorerPids.Add($ep.Id)
        }
        if ($explorerPids.Count -gt 0) {
            foreach ($h in [LiteShellDeployWin32]::FindAllWindowsByClass("Shell_TrayWnd")) {
                [uint32]$wPid = 0
                [void][LiteShellDeployWin32]::GetWindowThreadProcessId($h, [ref]$wPid)
                if ($explorerPids.Contains([int]$wPid)) {
                    # Explorer still owns Shell_TrayWnd
                    return $false
                }
            }
            $shWnd = [LiteShellDeployWin32]::GetShellWindow()
            if ($shWnd -ne [IntPtr]::Zero) {
                [uint32]$sPid = 0
                [void][LiteShellDeployWin32]::GetWindowThreadProcessId($shWnd, [ref]$sPid)
                if ($explorerPids.Contains([int]$sPid)) {
                    return $false
                }
            }
        }
    } else {
        if ($lsWatchdogs.Count -eq 0) {
            $expInSession = @(Get-Process -Name "explorer" -ErrorAction SilentlyContinue | Where-Object { $_.SessionId -eq $SessionId })
            if ($expInSession.Count -gt 0) {
                return $false
            }
        }
    }

    return $true
}

function Invoke-SessionLogoff {
    param(
        [Parameter(Mandatory = $true)]
        [int]$TargetSessionId
    )

    $selfSessionId = (Get-Process -Id $PID).SessionId
    $shutdownExe = Join-Path $env:SystemRoot "System32\shutdown.exe"
    $logoffExe = Join-Path $env:SystemRoot "System32\logoff.exe"

    if (($TargetSessionId -eq $selfSessionId) -and (Test-Path -LiteralPath $shutdownExe -PathType Leaf)) {
        Start-Process -FilePath $shutdownExe -ArgumentList "/l" -WindowStyle Hidden | Out-Null
        return
    }
    if (Test-Path -LiteralPath $logoffExe -PathType Leaf) {
        if ($TargetSessionId -ne $selfSessionId -and $TargetSessionId -ge 0) {
            Start-Process -FilePath $logoffExe -ArgumentList "$TargetSessionId" -WindowStyle Hidden | Out-Null
        } else {
            Start-Process -FilePath $logoffExe -WindowStyle Hidden | Out-Null
        }
        return
    }
    throw "Unable to locate shutdown.exe or logoff.exe under '$env:SystemRoot\System32'. Please sign out manually."
}

function Copy-FileWithRetry {
    param(
        [string]$Source,
        [string]$Destination,
        [int]$MaxAttempts = 10
    )
    if ([System.IO.Path]::GetFullPath($Source) -ieq [System.IO.Path]::GetFullPath($Destination)) {
        return
    }
    for ($attempt = 1; $attempt -le $MaxAttempts; $attempt++) {
        try {
            Copy-Item -LiteralPath $Source -Destination $Destination -Force
            return
        } catch {
            if ($attempt -ge $MaxAttempts) { throw }
            Start-Sleep -Milliseconds 250
        }
    }
}

function Remove-CertificatePrivateKeyMaterial {
    param(
        [Parameter(Mandatory = $true)]
        [System.Security.Cryptography.X509Certificates.X509Certificate2]$Certificate
    )
    if (-not $Certificate.HasPrivateKey) {
        return $true
    }
    try {
        $rsa = [System.Security.Cryptography.X509Certificates.RSACertificateExtensions]::GetRSAPrivateKey($Certificate)
        if ($null -ne $rsa) {
            try {
                if ($rsa -is [System.Security.Cryptography.RSACng]) {
                    $rsa.Key.Delete()
                    return $true
                }
                if ($rsa -is [System.Security.Cryptography.RSACryptoServiceProvider]) {
                    $rsa.PersistKeyInCsp = $false
                    $rsa.Clear()
                    return $true
                }
            } finally {
                try { $rsa.Dispose() } catch {}
            }
        }
    } catch {
    }
    try {
        $pk = $Certificate.PrivateKey
        if ($null -ne $pk -and $pk -is [System.Security.Cryptography.RSACryptoServiceProvider]) {
            $pk.PersistKeyInCsp = $false
            $pk.Clear()
            return $true
        }
    } catch {
    }
    return $false
}

function Remove-UIAccessCertificatesFromStore {
    param(
        [Parameter(Mandatory = $true)]
        [string]$StoreName,
        [string]$CertSubject = "CN=LiteShell Local UIAccess Root",
        [string]$OnlyThumbprint = "",
        [string]$KeepThumbprint = "",
        [switch]$DeletePrivateKey
    )

    $store = $null
    try {
        $store = New-Object System.Security.Cryptography.X509Certificates.X509Store(
            $StoreName,
            [System.Security.Cryptography.X509Certificates.StoreLocation]::LocalMachine
        )
        $store.Open([System.Security.Cryptography.X509Certificates.OpenFlags]::ReadWrite)
        $toRemove = @($store.Certificates | Where-Object {
            if (-not [string]::IsNullOrWhiteSpace($OnlyThumbprint)) {
                $_.Thumbprint -ieq $OnlyThumbprint
            } else {
                ($_.Subject -eq $CertSubject) -and
                ([string]::IsNullOrWhiteSpace($KeepThumbprint) -or ($_.Thumbprint -ine $KeepThumbprint))
            }
        })
        foreach ($item in $toRemove) {
            if ($DeletePrivateKey) {
                [void](Remove-CertificatePrivateKeyMaterial -Certificate $item)
            }
            $store.Remove($item)
        }
    } finally {
        if ($null -ne $store) {
            try { $store.Close() } catch {}
        }
    }
}

function New-EphemeralUIAccessCodeSigningCert {
    $certSubject = "CN=LiteShell Local UIAccess Root"
    $cert = New-SelfSignedCertificate `
        -Type CodeSigningCert `
        -Subject $certSubject `
        -KeyAlgorithm RSA `
        -KeyLength 2048 `
        -HashAlgorithm SHA256 `
        -KeyExportPolicy NonExportable `
        -CertStoreLocation "Cert:\LocalMachine\My" `
        -NotAfter (Get-Date).AddYears(10)
    Write-Host "[Sign] Created ephemeral 10-year UIAccess certificate: $($cert.Thumbprint)" -ForegroundColor Green

    # Import ONLY public certificate bytes into Root & TrustedPublisher (HasPrivateKey = $false)
    $publicCert = $null
    try {
        $publicCert = New-Object System.Security.Cryptography.X509Certificates.X509Certificate2 (,$cert.RawData)
        foreach ($storeName in @("Root", "TrustedPublisher")) {
            $store = $null
            try {
                $store = New-Object System.Security.Cryptography.X509Certificates.X509Store(
                    $storeName,
                    [System.Security.Cryptography.X509Certificates.StoreLocation]::LocalMachine
                )
                $store.Open([System.Security.Cryptography.X509Certificates.OpenFlags]::ReadWrite)
                $existing = @($store.Certificates | Where-Object { $_.Thumbprint -ieq $publicCert.Thumbprint })
                if ($existing.Count -eq 0) {
                    $store.Add($publicCert)
                    Write-Host "[Sign] Trusted public certificate in LocalMachine\$storeName" -ForegroundColor Green
                }
            } finally {
                if ($null -ne $store) {
                    try { $store.Close() } catch {}
                }
            }
        }
    } catch {
        [void](Remove-CertificatePrivateKeyMaterial -Certificate $cert)
        foreach ($cleanupStore in @("My", "Root", "TrustedPublisher")) {
            try { Remove-UIAccessCertificatesFromStore -StoreName $cleanupStore -OnlyThumbprint $cert.Thumbprint } catch {}
        }
        try { $cert.Dispose() } catch {}
        throw
    } finally {
        if ($null -ne $publicCert) {
            try { $publicCert.Dispose() } catch {}
        }
    }
    return $cert
}

function Remove-EphemeralUIAccessPrivateKey {
    param(
        [Parameter(Mandatory = $true)]
        [System.Security.Cryptography.X509Certificates.X509Certificate2]$Certificate
    )
    $thumbprint = $Certificate.Thumbprint
    $keyDeleted = Remove-CertificatePrivateKeyMaterial -Certificate $Certificate
    Remove-UIAccessCertificatesFromStore -StoreName "My" -OnlyThumbprint $thumbprint
    if ($keyDeleted) {
        Write-Host "[Sign] Destroyed ephemeral UIAccess private key ($thumbprint) from LocalMachine\My" -ForegroundColor Green
    } else {
        Write-Warning "[Sign] Removed cert ($thumbprint) from LocalMachine\My, but underlying CNG/CSP private key deletion did not confirm success."
    }
}

function Remove-StaleUIAccessCertificates {
    param(
        [Parameter(Mandatory = $true)]
        [string]$KeepThumbprint
    )
    # Remove any legacy private-key certs left in LocalMachine\My from prior versions
    Remove-UIAccessCertificatesFromStore -StoreName "My" -DeletePrivateKey
    # Prune superseded public certs from Root and TrustedPublisher after swap succeeds
    foreach ($storeName in @("Root", "TrustedPublisher")) {
        Remove-UIAccessCertificatesFromStore -StoreName $storeName -KeepThumbprint $KeepThumbprint -DeletePrivateKey
    }
}

function Start-LiteShellInInteractiveSession {
    param(
        [Parameter(Mandatory = $true)]
        [string]$ExePath,
        [string]$Arguments = "",
        [string]$TargetUser = "",
        [int]$SessionId = -1
    )

    $procBaseName = [System.IO.Path]::GetFileNameWithoutExtension($ExePath)
    $workDir = if ($procBaseName -ieq "explorer") {
        $env:SystemRoot
    } else {
        "$env:SystemRoot\System32"
    }
    $requiresShellExecWrapper = ($procBaseName -ieq "LiteShell.UIAccess")

    # Standard (non-elevated) interactive user path:
    # - For UIAccess-enabled LiteShell.UIAccess.exe, Start-Process invokes ShellExecuteExW
    #   so Windows AppInfo mints the Medium+UIAccess token cleanly.
    # - For LiteShell.Watchdog.exe / LiteShell.Host.exe / explorer.exe (uiAccess="false"),
    #   prefer WMI Win32_Process.Create to break out of any caller Job Object, falling back to Start-Process.
    if (-not (Test-IsAdministrator)) {
        if (-not $requiresShellExecWrapper) {
            $cmdLine = if ([string]::IsNullOrWhiteSpace($Arguments)) { "`"$ExePath`"" } else { "`"$ExePath`" $Arguments" }
            try {
                $cimRes = Invoke-CimMethod -ClassName Win32_Process -MethodName Create -Arguments @{
                    CommandLine      = $cmdLine
                    CurrentDirectory = $workDir
                } -ErrorAction Stop
                if ($null -ne $cimRes -and $cimRes.ReturnValue -eq 0) {
                    return
                }
            } catch {
                # Fall back to Start-Process below
            }
        }
        if ([string]::IsNullOrWhiteSpace($Arguments)) {
            Start-Process -FilePath $ExePath -WorkingDirectory $workDir | Out-Null
        } else {
            Start-Process -FilePath $ExePath -ArgumentList $Arguments -WorkingDirectory $workDir | Out-Null
        }
        return
    }

    # Elevated path: NEVER run Start-Process directly from High-IL Administrator PowerShell unless all
    # de-elevation mechanisms fail, otherwise Watchdog/Explorer would run at High IL and break standard-user Drag & Drop.
    $taskName = "LiteShell_InteractiveLaunch_${PID}_$([Environment]::TickCount)"
    $effectiveUser = if (-not [string]::IsNullOrWhiteSpace($TargetUser)) { $TargetUser } else { $env:USERNAME }
    $psExe = Join-Path $env:SystemRoot "System32\WindowsPowerShell\v1.0\powershell.exe"
    $psShellExecCmd = ""
    if ($requiresShellExecWrapper) {
        $escapedExe = $ExePath.Replace("'", "''")
        $escapedWd = $workDir.Replace("'", "''")
        $psShellExecCmd = if ([string]::IsNullOrWhiteSpace($Arguments)) {
            "Start-Process -FilePath '$escapedExe' -WorkingDirectory '$escapedWd'"
        } else {
            $escapedArgs = $Arguments.Replace("'", "''")
            "Start-Process -FilePath '$escapedExe' -ArgumentList '$escapedArgs' -WorkingDirectory '$escapedWd'"
        }
    }

    # Primary de-elevation: transient Scheduled Task with Interactive logon & Limited (Medium-IL) run level
    $scheduledTaskRegistered = $false
    try {
        if ($requiresShellExecWrapper) {
            $action = New-ScheduledTaskAction -Execute $psExe -Argument "-NoProfile -NonInteractive -WindowStyle Hidden -Command `"$psShellExecCmd`"" -WorkingDirectory $workDir
        } else {
            if ([string]::IsNullOrWhiteSpace($Arguments)) {
                $action = New-ScheduledTaskAction -Execute $ExePath -WorkingDirectory $workDir
            } else {
                $action = New-ScheduledTaskAction -Execute $ExePath -Argument $Arguments -WorkingDirectory $workDir
            }
        }

        $principal = New-ScheduledTaskPrincipal -UserId $effectiveUser -LogonType Interactive -RunLevel Limited
        # Priority 4 = NORMAL_PRIORITY_CLASS + IoPriorityNormal + MEMORY_PRIORITY_NORMAL
        # (Task Scheduler defaults to Priority 7 = BelowNormal + IoLow + MemoryLow, which poisons the shell & all child apps).
        $settings = New-ScheduledTaskSettingsSet -AllowStartIfOnBatteries -DontStopIfGoingOnBatteries -ExecutionTimeLimit ([TimeSpan]::Zero) -Priority 4

        Register-ScheduledTask -TaskName $taskName -Action $action -Principal $principal -Settings $settings -Force -ErrorAction Stop | Out-Null
        $scheduledTaskRegistered = $true
        Start-ScheduledTask -TaskName $taskName -ErrorAction Stop

        $spawnDeadline = (Get-Date).AddMilliseconds(6000)
        while ((Get-Date) -lt $spawnDeadline) {
            $found = @(Get-Process -Name $procBaseName -ErrorAction SilentlyContinue |
                Where-Object { $SessionId -lt 0 -or $_.SessionId -eq $SessionId })
            if ($found.Count -gt 0) {
                return
            }
            Start-Sleep -Milliseconds 100
        }
        Write-Host "[Launch] ScheduledTask timed out waiting for $procBaseName (6000ms); trying token duplication..." -ForegroundColor Yellow
    } catch {
        Write-Host "[Launch] Register-ScheduledTask de-elevation unavailable ($($_.Exception.Message)); trying token duplication..." -ForegroundColor Yellow
    } finally {
        if ($scheduledTaskRegistered) {
            try {
                Unregister-ScheduledTask -TaskName $taskName -Confirm:$false -ErrorAction SilentlyContinue
            } catch {
            }
        }
    }

    # Secondary de-elevation: duplicate standard Medium-IL interactive token from sihost.exe / taskhostw.exe
    $tokenLaunched = if ($requiresShellExecWrapper) {
        [LiteShellDeployWin32]::StartMediumIlViaUserToken(
            $psExe,
            "-NoProfile -NonInteractive -WindowStyle Hidden -Command `"$psShellExecCmd`"",
            $workDir,
            $SessionId)
    } else {
        [LiteShellDeployWin32]::StartMediumIlViaUserToken($ExePath, $Arguments, $workDir, $SessionId)
    }

    if ($tokenLaunched) {
        $tokenDeadline = (Get-Date).AddMilliseconds(2500)
        while ((Get-Date) -lt $tokenDeadline) {
            $found = @(Get-Process -Name $procBaseName -ErrorAction SilentlyContinue |
                Where-Object { $SessionId -lt 0 -or $_.SessionId -eq $SessionId })
            if ($found.Count -gt 0) {
                return
            }
            Start-Sleep -Milliseconds 100
        }
    }

    # Last-resort fallback if both Task Scheduler and session token duplication are unavailable
    Write-Warning "[Launch] Falling back to direct Start-Process."
    if ([string]::IsNullOrWhiteSpace($Arguments)) {
        Start-Process -FilePath $ExePath -WorkingDirectory $workDir | Out-Null
    } else {
        Start-Process -FilePath $ExePath -ArgumentList $Arguments -WorkingDirectory $workDir | Out-Null
    }
}

function Export-PreSwitchWin11StartLayoutSnapshot {
    param(
        [string]$ExpectedUserSid = ""
    )

    try {
        $currentSid = [Security.Principal.WindowsIdentity]::GetCurrent().User.Value
        if (-not [string]::IsNullOrWhiteSpace($ExpectedUserSid) -and ($currentSid -ine $ExpectedUserSid)) {
            return
        }
        if ([string]::IsNullOrWhiteSpace($env:APPDATA) -or [string]::IsNullOrWhiteSpace($env:LOCALAPPDATA)) {
            return
        }

        $roamingRoot = Join-Path $env:APPDATA "LiteShell"
        $localRoot = Join-Path $env:LOCALAPPDATA "LiteShell"
        $stateDir = Join-Path $localRoot "state"
        $flagPath = Join-Path $stateDir "startmenu_migrated.flag"
        if (Test-Path -LiteralPath $flagPath -PathType Leaf) {
            return
        }

        $pinnedToml = Join-Path (Join-Path $roamingRoot "config") "pinned.toml"
        if (Test-Path -LiteralPath $pinnedToml -PathType Leaf) {
            $pinnedContent = Get-Content -LiteralPath $pinnedToml -Raw -Encoding UTF8 -ErrorAction SilentlyContinue
            if (-not [string]::IsNullOrWhiteSpace($pinnedContent) -and ($pinnedContent -match '(?m)^\s*\[\[start_menu\.items\]\]')) {
                return
            }
        }

        if ($null -eq (Get-Command -Name "Export-StartLayout" -ErrorAction SilentlyContinue)) {
            return
        }

        if (-not (Test-Path -LiteralPath $stateDir -PathType Container)) {
            [void](New-Item -ItemType Directory -Path $stateDir -Force)
        }

        $snapshotPath = Join-Path $stateDir "win11_startlayout_snapshot.json"
        Export-StartLayout -Path $snapshotPath -ErrorAction Stop
    } catch {
        # Best-effort only: LiteShell.Host automatically falls back to offline start2.bin decryption.
        try {
            if (-not [string]::IsNullOrWhiteSpace($env:LOCALAPPDATA)) {
                $partial = Join-Path $env:LOCALAPPDATA "LiteShell\state\win11_startlayout_snapshot.json"
                if (Test-Path -LiteralPath $partial -PathType Leaf) {
                    $fi = Get-Item -LiteralPath $partial -ErrorAction SilentlyContinue
                    if ($null -ne $fi -and $fi.Length -eq 0) {
                        Remove-Item -LiteralPath $partial -Force -ErrorAction SilentlyContinue
                    }
                }
            }
        } catch {
        }
    }
}

function Deploy-And-SignBinaries {
    param(
        [Parameter(Mandatory = $true)]
        [string]$SourcePayloadDir,
        [Parameter(Mandatory = $true)]
        [string]$UninstallSourcePath,
        [Parameter(Mandatory = $true)]
        [string]$TargetDeployDir,
        [Parameter(Mandatory = $true)]
        [bool]$SignForUIAccess,
        [Parameter(Mandatory = $true)]
        [string]$ArchLabel,
        [bool]$SuppressAutoRestartShell = $true,
        [int]$SessionId = -1,
        [string]$SetupSourcePath = "",
        [string]$DeployScriptSourcePath = ""
    )

    Write-Host ""
    Write-Host "======================================================================" -ForegroundColor Cyan
    Write-Host "[Deploy] Staging & signing LiteShell ($ArchLabel) into '$TargetDeployDir'..." -ForegroundColor Cyan
    Write-Host "======================================================================" -ForegroundColor Cyan

    if (-not (Test-Path -LiteralPath $TargetDeployDir)) {
        New-Item -ItemType Directory -Path $TargetDeployDir -Force | Out-Null
    }

    # Best-effort cleanup of stale artifacts from interrupted prior deployments
    $currentScriptFull = [System.IO.Path]::GetFullPath($PSCommandPath)
    $sourcePayloadFull = if ([string]::IsNullOrWhiteSpace($SourcePayloadDir)) { "" } else { [System.IO.Path]::GetFullPath($SourcePayloadDir) }
    foreach ($stalePattern in @(".staging_*", ".rollback_*", ".update_stage_*", "LiteShell.Setup.exe.old_*")) {
        foreach ($staleItem in @(Get-ChildItem -LiteralPath $TargetDeployDir -Filter $stalePattern -Force -ErrorAction SilentlyContinue)) {
            $stalePrefix = $staleItem.FullName.TrimEnd('\') + '\'
            if ($currentScriptFull.StartsWith($stalePrefix, [System.StringComparison]::OrdinalIgnoreCase) -or
                (-not [string]::IsNullOrWhiteSpace($sourcePayloadFull) -and $sourcePayloadFull.StartsWith($stalePrefix, [System.StringComparison]::OrdinalIgnoreCase))) {
                continue
            }
            try {
                Remove-Item -LiteralPath $staleItem.FullName -Recurse -Force -ErrorAction SilentlyContinue
            } catch {
            }
        }
    }

    $hostSrc = Join-Path $SourcePayloadDir "LiteShell.Host.exe"
    $watchdogSrc = Join-Path $SourcePayloadDir "LiteShell.Watchdog.exe"
    $workerSrc = Join-Path $SourcePayloadDir "LiteShell.Worker.exe"
    $uiAccessSrc = Join-Path $SourcePayloadDir "LiteShell.UIAccess.exe"

    $hostDst = Join-Path $TargetDeployDir "LiteShell.Host.exe"
    $watchdogDst = Join-Path $TargetDeployDir "LiteShell.Watchdog.exe"
    $workerDst = Join-Path $TargetDeployDir "LiteShell.Worker.exe"
    $uiAccessDst = Join-Path $TargetDeployDir "LiteShell.UIAccess.exe"
    $uninstallDst = Join-Path $TargetDeployDir "Uninstall.ps1"
    $setupDst = Join-Path $TargetDeployDir "LiteShell.Setup.exe"
    $deployDst = Join-Path $TargetDeployDir "Deploy.ps1"
    $staleRestoreDst = Join-Path $TargetDeployDir "Restore-Explorer.ps1"

    $hasSetupSrc = (-not [string]::IsNullOrWhiteSpace($SetupSourcePath)) -and (Test-Path -LiteralPath $SetupSourcePath -PathType Leaf)
    $hasDeploySrc = (-not [string]::IsNullOrWhiteSpace($DeployScriptSourcePath)) -and (Test-Path -LiteralPath $DeployScriptSourcePath -PathType Leaf)

    # Phase 1: Stage & Authenticode-sign inside a temporary subfolder BEFORE stopping any running
    # LiteShell instance or modifying live binaries, so copy/signing failures leave the desktop intact.
    $stagingDir = Join-Path $TargetDeployDir (".staging_" + $PID)
    $rollbackDir = Join-Path $TargetDeployDir (".rollback_" + $PID)
    if (Test-Path -LiteralPath $stagingDir) {
        Remove-Item -LiteralPath $stagingDir -Recurse -Force -ErrorAction SilentlyContinue
    }
    if (Test-Path -LiteralPath $rollbackDir) {
        Remove-Item -LiteralPath $rollbackDir -Recurse -Force -ErrorAction SilentlyContinue
    }
    New-Item -ItemType Directory -Path $stagingDir -Force | Out-Null

    $hostStaged = Join-Path $stagingDir "LiteShell.Host.exe"
    $watchdogStaged = Join-Path $stagingDir "LiteShell.Watchdog.exe"
    $workerStaged = Join-Path $stagingDir "LiteShell.Worker.exe"
    $uiAccessStaged = Join-Path $stagingDir "LiteShell.UIAccess.exe"
    $uninstallStaged = Join-Path $stagingDir "Uninstall.ps1"
    $setupStaged = Join-Path $stagingDir "LiteShell.Setup.exe"
    $deployStaged = Join-Path $stagingDir "Deploy.ps1"

    $newSigningCertThumbprint = ""
    $swapCompleted = $false
    try {
        Copy-FileWithRetry -Source $hostSrc -Destination $hostStaged
        Copy-FileWithRetry -Source $watchdogSrc -Destination $watchdogStaged
        Copy-FileWithRetry -Source $workerSrc -Destination $workerStaged
        Copy-FileWithRetry -Source $uiAccessSrc -Destination $uiAccessStaged
        Copy-FileWithRetry -Source $UninstallSourcePath -Destination $uninstallStaged
        if ($hasSetupSrc) {
            Copy-FileWithRetry -Source $SetupSourcePath -Destination $setupStaged
        }
        if ($hasDeploySrc) {
            Copy-FileWithRetry -Source $DeployScriptSourcePath -Destination $deployStaged
        }

        # Clear Mark-of-the-Web (Zone.Identifier) inherited from browser-downloaded ZIP archives
        # before Authenticode signing and Winlogon\Shell registration.
        $filesToUnblock = @($hostStaged, $watchdogStaged, $workerStaged, $uiAccessStaged, $uninstallStaged)
        if ($hasSetupSrc) { $filesToUnblock += $setupStaged }
        if ($hasDeploySrc) { $filesToUnblock += $deployStaged }
        foreach ($stagedFile in $filesToUnblock) {
            try {
                Unblock-File -LiteralPath $stagedFile -ErrorAction SilentlyContinue
            } catch {
            }
        }

        # Only Authenticode-sign core runtime executables (Host/Watchdog/Worker/UIAccess).
        # Intentionally do NOT sign LiteShell.Setup.exe (uiAccess="false") or Deploy.ps1 with the
        # local UIAccess root cert so Setup.exe can never be abused as a signed proxy binary.
        # Use an ephemeral non-exportable 10-year key: destroy the private key right after signing
        # while keeping only the public certificate trusted in Root/TrustedPublisher.
        if ($SignForUIAccess) {
            $cert = $null
            $signingSucceeded = $false
            try {
                $cert = New-EphemeralUIAccessCodeSigningCert
                $newSigningCertThumbprint = $cert.Thumbprint
                foreach ($bin in @($hostStaged, $watchdogStaged, $workerStaged, $uiAccessStaged)) {
                    $sig = Set-AuthenticodeSignature -FilePath $bin -Certificate $cert -HashAlgorithm SHA256
                    if ($sig.Status -ne "Valid") {
                        throw "Authenticode signing failed for '$bin': $($sig.StatusMessage)"
                    }
                    $verifySig = Get-AuthenticodeSignature -FilePath $bin
                    if ($verifySig.Status -ne "Valid") {
                        throw "Authenticode verification failed for '$bin': $($verifySig.StatusMessage)"
                    }
                    Write-Host "[Sign] Signed '$(Split-Path -Leaf $bin)' ($($verifySig.Status))" -ForegroundColor Green
                }
                $signingSucceeded = $true
            } finally {
                if ($null -ne $cert) {
                    try {
                        Remove-EphemeralUIAccessPrivateKey -Certificate $cert
                    } catch {
                        Write-Warning "[Sign] Failed to destroy ephemeral UIAccess private key ($($cert.Thumbprint)): $($_.Exception.Message)"
                    }
                    try { $cert.Dispose() } catch {}
                }
                if ((-not $signingSucceeded) -and (-not [string]::IsNullOrWhiteSpace($newSigningCertThumbprint))) {
                    foreach ($storeName in @("Root", "TrustedPublisher")) {
                        try {
                            Remove-UIAccessCertificatesFromStore -StoreName $storeName -OnlyThumbprint $newSigningCertThumbprint
                        } catch {
                        }
                    }
                    $newSigningCertThumbprint = ""
                }
            }
        }

        # Phase 2: Stop running LiteShell in the target session and swap verified binaries with backup/rollback.
        [void](Stop-RunningLiteShellGracefully -SessionId $SessionId -PreserveIme)

        if ($SuppressAutoRestartShell) {
            [void](Set-WinlogonAutoRestartShell -Enabled $false)
            [void](Set-WinlogonShellDesktopSwitchHandling -Enabled $true -WatchdogExePath $watchdogDst)
        }

        $backedUpFiles = @()
        New-Item -ItemType Directory -Path $rollbackDir -Force | Out-Null
        foreach ($liveFile in @($hostDst, $watchdogDst, $workerDst, $uiAccessDst, $uninstallDst, $deployDst)) {
            if (Test-Path -LiteralPath $liveFile -PathType Leaf) {
                $backupTarget = Join-Path $rollbackDir (Split-Path -Leaf $liveFile)
                Copy-FileWithRetry -Source $liveFile -Destination $backupTarget
                $backedUpFiles += @{ Live = $liveFile; Backup = $backupTarget }
            }
        }

        $setupRenamedAside = ""
        try {
            Copy-FileWithRetry -Source $hostStaged -Destination $hostDst
            Copy-FileWithRetry -Source $watchdogStaged -Destination $watchdogDst
            Copy-FileWithRetry -Source $workerStaged -Destination $workerDst
            Copy-FileWithRetry -Source $uiAccessStaged -Destination $uiAccessDst
            Copy-FileWithRetry -Source $uninstallStaged -Destination $uninstallDst
            if ($hasDeploySrc) {
                Copy-FileWithRetry -Source $deployStaged -Destination $deployDst
            }
            if ($hasSetupSrc) {
                # Rename-aside pattern: during hot-update, LiteShell.Setup.exe is actively executing,
                # so Windows rejects in-place overwrite with ERROR_SHARING_VIOLATION, while NTFS
                # permits renaming the running image before placing the upgraded binary.
                if (Test-Path -LiteralPath $setupDst -PathType Leaf) {
                    $setupOldPath = Join-Path $TargetDeployDir ("LiteShell.Setup.exe.old_" + $PID)
                    if (Test-Path -LiteralPath $setupOldPath) {
                        Remove-Item -LiteralPath $setupOldPath -Force -ErrorAction SilentlyContinue
                    }
                    Move-Item -LiteralPath $setupDst -Destination $setupOldPath -Force
                    $setupRenamedAside = $setupOldPath
                }
                Copy-FileWithRetry -Source $setupStaged -Destination $setupDst
                if (-not [string]::IsNullOrWhiteSpace($setupRenamedAside) -and (Test-Path -LiteralPath $setupRenamedAside)) {
                    try {
                        Remove-Item -LiteralPath $setupRenamedAside -Force -ErrorAction Stop
                    } catch {
                        [void][LiteShellDeployWin32]::ScheduleDeleteOnReboot($setupRenamedAside)
                    }
                }
            }
            $swapCompleted = $true
        } catch {
            Write-Warning "[Deploy] Failed to swap staged binaries into '$TargetDeployDir'; restoring previous binaries..."
            if (-not [string]::IsNullOrWhiteSpace($setupRenamedAside) -and (Test-Path -LiteralPath $setupRenamedAside)) {
                try {
                    if (Test-Path -LiteralPath $setupDst) {
                        Remove-Item -LiteralPath $setupDst -Force -ErrorAction SilentlyContinue
                    }
                    Move-Item -LiteralPath $setupRenamedAside -Destination $setupDst -Force -ErrorAction SilentlyContinue
                } catch {
                }
            }
            foreach ($entry in $backedUpFiles) {
                try {
                    Copy-FileWithRetry -Source $entry.Backup -Destination $entry.Live
                } catch {
                }
            }
            throw
        }

        # Swap succeeded: prune superseded local UIAccess certs (and any legacy LocalMachine\My private keys)
        if (-not [string]::IsNullOrWhiteSpace($newSigningCertThumbprint)) {
            try {
                Remove-StaleUIAccessCertificates -KeepThumbprint $newSigningCertThumbprint
            } catch {
                Write-Warning "[Sign] Failed to prune superseded UIAccess certificates: $($_.Exception.Message)"
            }
        }

        if ((Test-Path -LiteralPath $staleRestoreDst) -and
            ([System.IO.Path]::GetFullPath($staleRestoreDst) -ine [System.IO.Path]::GetFullPath($UninstallSourcePath))) {
            Remove-Item -LiteralPath $staleRestoreDst -Force -ErrorAction SilentlyContinue
        }

        $cfgSrcDir = Join-Path $SourcePayloadDir "resources\config_defaults"
        $cfgDstDir = Join-Path $TargetDeployDir "resources\config_defaults"
        if ((Test-Path -LiteralPath $cfgSrcDir) -and
            ([System.IO.Path]::GetFullPath($cfgSrcDir) -ine [System.IO.Path]::GetFullPath($cfgDstDir))) {
            if (-not (Test-Path -LiteralPath $cfgDstDir)) {
                New-Item -ItemType Directory -Path $cfgDstDir -Force | Out-Null
            }
            $srcTomlNames = New-Object System.Collections.Generic.HashSet[string]([System.StringComparer]::OrdinalIgnoreCase)
            foreach ($srcToml in @(Get-ChildItem -Path (Join-Path $cfgSrcDir "*.toml") -File -ErrorAction SilentlyContinue)) {
                [void]$srcTomlNames.Add($srcToml.Name)
                Copy-Item -LiteralPath $srcToml.FullName -Destination (Join-Path $cfgDstDir $srcToml.Name) -Force
            }
            foreach ($dstToml in @(Get-ChildItem -Path (Join-Path $cfgDstDir "*.toml") -File -ErrorAction SilentlyContinue)) {
                if (-not $srcTomlNames.Contains($dstToml.Name)) {
                    Remove-Item -LiteralPath $dstToml.FullName -Force -ErrorAction SilentlyContinue
                }
            }
        }
    } finally {
        if ((-not $swapCompleted) -and (-not [string]::IsNullOrWhiteSpace($newSigningCertThumbprint))) {
            foreach ($storeName in @("Root", "TrustedPublisher")) {
                try {
                    Remove-UIAccessCertificatesFromStore -StoreName $storeName -OnlyThumbprint $newSigningCertThumbprint
                } catch {
                }
            }
        }
        if (Test-Path -LiteralPath $stagingDir) {
            Remove-Item -LiteralPath $stagingDir -Recurse -Force -ErrorAction SilentlyContinue
        }
        if (Test-Path -LiteralPath $rollbackDir) {
            Remove-Item -LiteralPath $rollbackDir -Recurse -Force -ErrorAction SilentlyContinue
        }
    }

    Set-LiteShellArpUninstallEntry `
        -TargetDeployDir $TargetDeployDir `
        -HostExePath $hostDst `
        -WatchdogExePath $watchdogDst `
        -UninstallScriptPath $uninstallDst `
        -UseMachineHive (Test-IsAdministrator)
}

function Invoke-MachineRegistryRollback {
    param(
        [bool]$DidModifyMachineRegistry = $true
    )

    if (-not $DidModifyMachineRegistry) {
        return
    }

    if (Test-IsAdministrator) {
        [void](Set-WinlogonAutoRestartShell -Enabled $true)
        [void](Set-WinlogonShellDesktopSwitchHandling -Enabled $false)
        Remove-LiteShellArpUninstallEntry -UseMachineHive $true
        return
    }

    try {
        $ps64Exe = Join-Path $env:SystemRoot "System32\WindowsPowerShell\v1.0\powershell.exe"
        if (-not (Test-Path -LiteralPath $ps64Exe)) {
            $ps64Exe = "powershell.exe"
        }
        $rbArgs = @(
            "-NoProfile",
            "-ExecutionPolicy", "Bypass",
            "-File", "`"$PSCommandPath`"",
            "-ElevatedRollbackOnly"
        )
        $rbProc = Start-Process -FilePath $ps64Exe -ArgumentList ($rbArgs -join " ") -Verb RunAs -Wait -PassThru
        if ($null -eq $rbProc -or $rbProc.ExitCode -ne 0) {
            Write-Warning "[Rollback] Elevated HKLM Winlogon rollback exited with error; AutoRestartShell may need manual reset."
        }
    } catch {
        Write-Warning "[Rollback] Unable to elevate for HKLM Winlogon rollback ($($_.Exception.Message))."
    }
}

function Test-LiteShellSustainedLiveness {
    param(
        [Parameter(Mandatory = $true)]
        [int]$SessionId,
        [bool]$RequireWatchdog = $true,
        [int]$AppearTimeoutMs = 20000,
        [int]$SustainMs = 1500
    )

    $selfSessionId = (Get-Process -Id $PID).SessionId
    $canQueryDesktopWindows = ($SessionId -eq $selfSessionId) -and [LiteShellDeployWin32]::IsCurrentThreadOnDefaultDesktop()
    $tStart = Get-Date
    $appearDeadline = $tStart.AddMilliseconds($AppearTimeoutMs)
    $trackedHostPid = -1
    $trackedWatchdogPid = -1
    $hHost = [IntPtr]::Zero
    $hWatchdog = [IntPtr]::Zero

    try {
        # Phase 1: Wait for Watchdog + Host to appear (and own desktop/tray windows when on Default desktop)
        while ((Get-Date) -lt $appearDeadline) {
            $wProcs = @(Get-Process -Name "LiteShell.Watchdog" -ErrorAction SilentlyContinue |
                Where-Object { $_.SessionId -eq $SessionId })
            $hProcs = @(Get-Process -Name "LiteShell.Host" -ErrorAction SilentlyContinue |
                Where-Object { $_.SessionId -eq $SessionId })

            if ($hWatchdog -eq [IntPtr]::Zero -and $wProcs.Count -gt 0) {
                $trackedWatchdogPid = [int]$wProcs[0].Id
                $hWatchdog = [LiteShellDeployWin32]::OpenProcessForQuery($trackedWatchdogPid)
            }

            $wOk = (-not $RequireWatchdog) -or ($wProcs.Count -gt 0)
            $hOk = $hProcs.Count -gt 0

            if ($wOk -and $hOk) {
                if ($canQueryDesktopWindows) {
                    $ctrlWnd = [LiteShellDeployWin32]::FindWindowByClass("LiteShell_HostControlWnd")
                    $desktopWnd = [LiteShellDeployWin32]::FindWindowByClass("LiteShell_DesktopHostWnd")
                    $trayWnd = [LiteShellDeployWin32]::FindWindowByClass("Shell_TrayWnd")

                    $windowsReady = ($ctrlWnd -ne [IntPtr]::Zero) -and ($desktopWnd -ne [IntPtr]::Zero) -and ($trayWnd -ne [IntPtr]::Zero)
                    $readyPid = -1
                    if ($windowsReady) {
                        [uint32]$trayOwnerPid = 0
                        [void][LiteShellDeployWin32]::GetWindowThreadProcessId($trayWnd, [ref]$trayOwnerPid)
                        $ownerMatch = @($hProcs | Where-Object { [uint32]$_.Id -eq $trayOwnerPid })
                        if ($ownerMatch.Count -eq 0 -or [LiteShellDeployWin32]::FindAllWindowsByClass("Progman").Length -gt 0) {
                            $windowsReady = $false
                        } else {
                            $readyPid = [int]$trayOwnerPid
                        }
                    }

                    if ($windowsReady -and $readyPid -gt 0) {
                        if ($hHost -ne [IntPtr]::Zero) {
                            [LiteShellDeployWin32]::CloseNativeHandle($hHost)
                            $hHost = [IntPtr]::Zero
                        }
                        $trackedHostPid = $readyPid
                        $hHost = [LiteShellDeployWin32]::OpenProcessForQuery($trackedHostPid)
                        break
                    }
                } else {
                    $candidate = $hProcs | Sort-Object StartTime -Descending -ErrorAction SilentlyContinue | Select-Object -First 1
                    if ($null -eq $candidate) { $candidate = $hProcs[0] }
                    if ($hHost -ne [IntPtr]::Zero) {
                        [LiteShellDeployWin32]::CloseNativeHandle($hHost)
                        $hHost = [IntPtr]::Zero
                    }
                    $trackedHostPid = [int]$candidate.Id
                    $hHost = [LiteShellDeployWin32]::OpenProcessForQuery($trackedHostPid)
                    break
                }
            }
            Start-Sleep -Milliseconds 200
        }

        if ($trackedHostPid -lt 0) {
            $elapsed = [int]((Get-Date) - $tStart).TotalMilliseconds
            $wCode = [LiteShellDeployWin32]::DescribeProcessExitCode($hWatchdog)
            $hCode = [LiteShellDeployWin32]::DescribeProcessExitCode($hHost)
            Write-Host "[Liveness] Phase1 timeout after ${elapsed}ms (canQueryDesktop=$canQueryDesktopWindows) Watchdog=$trackedWatchdogPid($wCode) Host=$trackedHostPid($hCode)" -ForegroundColor Yellow
            return $false
        }

        $tSustainStart = Get-Date
        $appearMs = [int]($tSustainStart - $tStart).TotalMilliseconds

        # Phase 2: Verify the exact same Host PID stays alive continuously for $SustainMs and retains Single-Shell Sovereignty
        $sustainDeadline = $tSustainStart.AddMilliseconds($SustainMs)
        while ((Get-Date) -lt $sustainDeadline) {
            $wProcs = @(Get-Process -Name "LiteShell.Watchdog" -ErrorAction SilentlyContinue |
                Where-Object { $_.SessionId -eq $SessionId })
            $hAllProcs = @(Get-Process -Name "LiteShell.Host" -ErrorAction SilentlyContinue |
                Where-Object { $_.SessionId -eq $SessionId })
            $hProcs = @($hAllProcs | Where-Object { $_.Id -eq $trackedHostPid })

            $wOk = (-not $RequireWatchdog) -or ($wProcs.Count -gt 0)
            if (-not $wOk -or $hProcs.Count -eq 0) {
                $sustainMs = [int]((Get-Date) - $tSustainStart).TotalMilliseconds
                $wCode = [LiteShellDeployWin32]::DescribeProcessExitCode($hWatchdog)
                $hCode = [LiteShellDeployWin32]::DescribeProcessExitCode($hHost)
                Write-Host "[Liveness] Phase2 failed at +${sustainMs}ms (Phase1=${appearMs}ms, canQueryDesktop=$canQueryDesktopWindows): WatchdogAlive=$($wProcs.Count)[PID=$trackedWatchdogPid,Exit=$wCode] HostTrackedAlive=$($hProcs.Count)[PID=$trackedHostPid,Exit=$hCode] AllHostPIDs=($($hAllProcs.Id -join ','))" -ForegroundColor Yellow
                return $false
            }
            if ($canQueryDesktopWindows) {
                $progmCount = [LiteShellDeployWin32]::FindAllWindowsByClass("Progman").Length
                if ($progmCount -gt 0) {
                    $sustainMs = [int]((Get-Date) - $tSustainStart).TotalMilliseconds
                    Write-Host "[Liveness] Phase2 failed at +${sustainMs}ms: Progman reappeared (count=$progmCount)" -ForegroundColor Yellow
                    return $false
                }
            }
            Start-Sleep -Milliseconds 200
        }

        return $true
    } finally {
        [LiteShellDeployWin32]::CloseNativeHandle($hHost)
        [LiteShellDeployWin32]::CloseNativeHandle($hWatchdog)
    }
}

function Confirm-LiteShellDeployment {
    param(
        [Parameter(Mandatory = $true)]
        [string]$TargetDeployDir,
        [Parameter(Mandatory = $true)]
        [string]$ArchLabel,
        [bool]$IsCrossShellSwitch = $true
    )

    $lang = Get-DeployUiLanguage
    $uninstallPath = Join-Path $TargetDeployDir "Uninstall.ps1"

    Write-Host ""
    switch ($lang) {
        "zh-CN" {
            Write-Host "============================================================" -ForegroundColor Yellow
            Write-Host " LiteShell 部署确认 ($ArchLabel)" -ForegroundColor Yellow
            Write-Host "============================================================" -ForegroundColor Yellow
            Write-Host "* 安装路径 : $TargetDeployDir" -ForegroundColor White
            if ($IsCrossShellSwitch) {
                Write-Host "* 生效方式 : 需注销并重新登录生效（请先保存所有工作）" -ForegroundColor Yellow
            } else {
                Write-Host "* 生效方式 : 自动重启 LiteShell 完成更新（无需注销）" -ForegroundColor White
            }
            Write-Host "* 部署提醒 : 替换后 Win11 系统设置与微软商店不可用，请先完成常用设置" -ForegroundColor White
            Write-Host "* 紧急恢复 : Ctrl+Alt+Shift+E 切回原桌面 | 卸载: $uninstallPath" -ForegroundColor Green
            Write-Host "* 详情与注意事项请参阅项目 README" -ForegroundColor Gray
            Write-Host "============================================================" -ForegroundColor Yellow
            $promptText = "是否继续部署？[Y/N]（默认 N）"
        }
        "zh-TW" {
            Write-Host "============================================================" -ForegroundColor Yellow
            Write-Host " LiteShell 部署確認 ($ArchLabel)" -ForegroundColor Yellow
            Write-Host "============================================================" -ForegroundColor Yellow
            Write-Host "* 安裝路徑 : $TargetDeployDir" -ForegroundColor White
            if ($IsCrossShellSwitch) {
                Write-Host "* 生效方式 : 需登出並重新登入生效（請先儲存所有工作）" -ForegroundColor Yellow
            } else {
                Write-Host "* 生效方式 : 自動重啟 LiteShell 完成更新（無需登出）" -ForegroundColor White
            }
            Write-Host "* 部署提醒 : 替換後 Win11 系統設定與 Microsoft Store 無法使用，請先完成常用設定" -ForegroundColor White
            Write-Host "* 緊急還原 : Ctrl+Alt+Shift+E 切回原生桌面 | 移除: $uninstallPath" -ForegroundColor Green
            Write-Host "* 詳細說明與注意事項請參閱專案 README" -ForegroundColor Gray
            Write-Host "============================================================" -ForegroundColor Yellow
            $promptText = "是否繼續部署？[Y/N]（預設 N）"
        }
        default {
            Write-Host "============================================================" -ForegroundColor Yellow
            Write-Host " LiteShell Deployment Confirmation ($ArchLabel)" -ForegroundColor Yellow
            Write-Host "============================================================" -ForegroundColor Yellow
            Write-Host "* Install Dir : $TargetDeployDir" -ForegroundColor White
            if ($IsCrossShellSwitch) {
                Write-Host "* Activation  : Sign out and sign back in to apply (save your work first)" -ForegroundColor Yellow
            } else {
                Write-Host "* Activation  : Restarts LiteShell in place (no sign-out required)" -ForegroundColor White
            }
            Write-Host "* Notice      : Windows Settings & Microsoft Store will be unavailable; finish common settings first" -ForegroundColor White
            Write-Host "* Recovery    : Ctrl+Alt+Shift+E to restore Explorer | Uninstall: $uninstallPath" -ForegroundColor Green
            Write-Host "* See the project README for full notes and limitations" -ForegroundColor Gray
            Write-Host "============================================================" -ForegroundColor Yellow
            $promptText = "Continue deployment? [Y/N] (default N)"
        }
    }

    try {
        $reply = Read-Host -Prompt $promptText
    } catch {
        return $false
    }

    if ([string]::IsNullOrWhiteSpace($reply)) {
        return $false
    }
    return ($reply.Trim() -imatch "^(Y|YES)$")
}

# -----------------------------------------------------------------------------
# Main Execution Flow
# -----------------------------------------------------------------------------

try {
    # -------------------------------------------------------------------------
    # Elevated Child Rollback Mode (-ElevatedRollbackOnly)
    # -------------------------------------------------------------------------
    if ($ElevatedRollbackOnly) {
        if (-not (Test-IsAdministrator)) {
            throw "ElevatedRollbackOnly mode requires Administrator privileges."
        }
        [void](Set-WinlogonAutoRestartShell -Enabled $true)
        [void](Set-WinlogonShellDesktopSwitchHandling -Enabled $false)
        Remove-LiteShellArpUninstallEntry -UseMachineHive $true
        exit 0
    }

    # -------------------------------------------------------------------------
    # Defense 1.5: Windows 11 Environment Check (Win11 Client x64/ARM64 Only)
    # -------------------------------------------------------------------------
    $nativeOsArch = Assert-SupportedWindows11Environment

    if ([string]::IsNullOrWhiteSpace($DeployDir)) {
        $DeployDir = Join-Path (Get-ProgramFiles64Path) "LiteShell"
    }
    $DeployDir = Clear-TrailingPathSeparator -PathValue ([System.IO.Path]::GetFullPath($DeployDir))

    $explicitPayloadDir = (-not [string]::IsNullOrWhiteSpace($PayloadDir))
    $isRepoScriptsDir = Test-Path -LiteralPath (Join-Path $PSScriptRoot "..\CMakeLists.txt") -PathType Leaf

    # Security Guard: When Deploy.ps1 is located inside an installed directory (co-located
    # LiteShell.Host.exe without a release payload\ folder), only allow -PostStageOnly or
    # -ElevatedRollbackOnly (handled above). Never allow arbitrary -PayloadDir elevation/signing.
    $isInstalledDeployDir = (-not $isRepoScriptsDir) -and
        (Test-Path -LiteralPath (Join-Path $PSScriptRoot "LiteShell.Host.exe") -PathType Leaf) -and
        (-not (Test-Path -LiteralPath (Join-Path $PSScriptRoot "payload") -PathType Container))
    if ($isInstalledDeployDir -and (-not $PostStageOnly)) {
        throw "Installed Deploy.ps1 only supports -PostStageOnly or -ElevatedRollbackOnly. Refusing arbitrary payload deployment from an installed directory."
    }
    if ($isInstalledDeployDir -and $PostStageOnly) {
        $DeployDir = $PSScriptRoot
    }

    $uiLang = Get-DeployUiLanguage
    $setupPayloadExe = ""
    $useUIAccess = (-not $NoUIAccess)
    $suppressAutoRestart = (-not $NoRegisterWinlogon)

    if (-not $PostStageOnly) {
    # -------------------------------------------------------------------------
    # Defense 2: Must-Extract-First Guard & Payload Resolution
    # -------------------------------------------------------------------------
    if (-not $explicitPayloadDir) {
        if ((Test-IsTemporaryArchivePreviewPath -CandidatePath $PSScriptRoot) -or
            (Test-IsTemporaryArchivePreviewPath -CandidatePath $PSCommandPath)) {
            switch ($uiLang) {
                "zh-CN" { throw "检测到脚本正在临时压缩包预览目录（'$PSScriptRoot'）中运行。请先将整个 ZIP 压缩包完整解压到普通文件夹（保持 Deploy.ps1 与 payload 目录在同一目录下）后再运行安装。" }
                "zh-TW" { throw "偵測到指令碼正在暫存壓縮檔預覽目錄（'$PSScriptRoot'）中執行。請先將整個 ZIP 壓縮檔完整解壓縮到一般資料夾（保持 Deploy.ps1 與 payload 目錄在同一目錄下）後再執行安裝。" }
                default {
                    throw ("Deploy.ps1 appears to be running from inside a temporary ZIP/archive preview folder ('$PSScriptRoot'). " +
                           "Please extract the ENTIRE ZIP archive to a regular folder (keeping Deploy.ps1 and the 'payload' directory together) before running Deploy.ps1.")
                }
            }
        }

        $bundledPayload = Join-Path $PSScriptRoot "payload"
        if (Test-Path -LiteralPath $bundledPayload -PathType Container) {
            $PayloadDir = [System.IO.Path]::GetFullPath($bundledPayload)
        } elseif ($isRepoScriptsDir) {
            $repoPkgPayload = [System.IO.Path]::GetFullPath((Join-Path $PSScriptRoot "..\out\packages\LiteShell-win-$nativeOsArch\payload"))
            if (Test-Path -LiteralPath $repoPkgPayload -PathType Container) {
                $PayloadDir = $repoPkgPayload
                $repoBuildHost = [System.IO.Path]::GetFullPath((Join-Path $PSScriptRoot "..\out\build\$nativeOsArch-release\bin\LiteShell.Host.exe"))
                $repoPkgHost = Join-Path $repoPkgPayload "LiteShell.Host.exe"
                if ((Test-Path -LiteralPath $repoBuildHost -PathType Leaf) -and (Test-Path -LiteralPath $repoPkgHost -PathType Leaf)) {
                    $buildMtime = (Get-Item -LiteralPath $repoBuildHost).LastWriteTimeUtc
                    $pkgMtime = (Get-Item -LiteralPath $repoPkgHost).LastWriteTimeUtc
                    if ($buildMtime -gt $pkgMtime.AddSeconds(2)) {
                        Write-Warning ("[Deploy] '$repoBuildHost' is newer than packaged '$repoPkgHost'. " +
                                       "Run '.\scripts\Build-Package.ps1 -TargetArch native' first if you want to deploy the latest build.")
                    }
                }
            } else {
                throw ("Running from repository 'scripts\' directory, but packaged payload was not found at '$repoPkgPayload'. " +
                       "Please run '.\scripts\Build-Package.ps1' first (or pass -PayloadDir explicitly).")
            }
        } else {
            switch ($uiLang) {
                "zh-CN" { throw "未找到 payload 目录（'$PSScriptRoot\payload'）。请先将整个 ZIP 压缩包完整解压（保持 Deploy.ps1 与 payload 目录在同一目录下）后再运行安装。" }
                "zh-TW" { throw "找不到 payload 目錄（'$PSScriptRoot\payload'）。請先將整個 ZIP 壓縮檔完整解壓縮（保持 Deploy.ps1 與 payload 目錄在同一目錄下）後再執行安裝。" }
                default {
                    throw ("Payload directory not found at '$PSScriptRoot\payload'. " +
                           "Please extract the entire ZIP archive (keeping Deploy.ps1 and the 'payload' folder together) before running Deploy.ps1.")
                }
            }
        }
    } else {
        $PayloadDir = Clear-TrailingPathSeparator -PathValue ([System.IO.Path]::GetFullPath($PayloadDir))
        if (-not (Test-Path -LiteralPath $PayloadDir -PathType Container)) {
            throw "Specified PayloadDir '$PayloadDir' does not exist."
        }
    }

    $PayloadDir = Clear-TrailingPathSeparator -PathValue $PayloadDir

    $hostPayloadExe = Join-Path $PayloadDir "LiteShell.Host.exe"
    $watchdogPayloadExe = Join-Path $PayloadDir "LiteShell.Watchdog.exe"
    $workerPayloadExe = Join-Path $PayloadDir "LiteShell.Worker.exe"
    $uiAccessPayloadExe = Join-Path $PayloadDir "LiteShell.UIAccess.exe"
    $uninstallPayloadPs1 = Join-Path $PayloadDir "Uninstall.ps1"
    $cfgDefaultsDir = Join-Path $PayloadDir "resources\config_defaults"
    $cfgDefaultMain = Join-Path $cfgDefaultsDir "config.toml"

    # Locate co-packaged LiteShell.Setup.exe (lives at package root next to Deploy.ps1)
    $setupCandidates = @(
        (Join-Path (Split-Path -Parent $PayloadDir) "LiteShell.Setup.exe"),
        (Join-Path $PSScriptRoot "LiteShell.Setup.exe"),
        (Join-Path $PayloadDir "LiteShell.Setup.exe")
    )
    foreach ($cand in $setupCandidates) {
        if ((-not [string]::IsNullOrWhiteSpace($cand)) -and (Test-Path -LiteralPath $cand -PathType Leaf)) {
            $setupPayloadExe = [System.IO.Path]::GetFullPath($cand)
            break
        }
    }

    foreach ($requiredBin in @($hostPayloadExe, $watchdogPayloadExe, $workerPayloadExe, $uiAccessPayloadExe)) {
        if (-not (Test-Path -LiteralPath $requiredBin -PathType Leaf)) {
            switch ($uiLang) {
                "zh-CN" { throw "缺少必需的安装文件：'$requiredBin'。请确认已完整解压整个 ZIP 压缩包后再运行安装。" }
                "zh-TW" { throw "缺少必要的安裝檔案：'$requiredBin'。請確認已完整解壓縮整個 ZIP 壓縮檔後再執行安裝。" }
                default { throw "Required payload binary missing: '$requiredBin'. Please extract the entire ZIP archive intact before running Deploy.ps1." }
            }
        }
    }
    if (-not (Test-Path -LiteralPath $uninstallPayloadPs1 -PathType Leaf)) {
        $repoUninstallFallback = Join-Path $PSScriptRoot "Uninstall.ps1"
        if ($explicitPayloadDir -and $isRepoScriptsDir -and (Test-Path -LiteralPath $repoUninstallFallback -PathType Leaf)) {
            $uninstallPayloadPs1 = [System.IO.Path]::GetFullPath($repoUninstallFallback)
        } else {
            switch ($uiLang) {
                "zh-CN" { throw "缺少必需的卸载脚本：'$uninstallPayloadPs1'。请确认已完整解压整个 ZIP 压缩包后再运行安装。" }
                "zh-TW" { throw "缺少必要的解除安裝指令碼：'$uninstallPayloadPs1'。請確認已完整解壓縮整個 ZIP 壓縮檔後再執行安裝。" }
                default { throw "Required payload script missing: '$uninstallPayloadPs1'. Please extract the entire ZIP archive intact before running Deploy.ps1." }
            }
        }
    }
    $tomlFiles = @(Get-ChildItem -Path (Join-Path $cfgDefaultsDir "*.toml") -File -ErrorAction SilentlyContinue)
    if ((-not (Test-Path -LiteralPath $cfgDefaultMain -PathType Leaf)) -or ($tomlFiles.Count -lt 1)) {
        switch ($uiLang) {
            "zh-CN" { throw "缺少默认配置文件：'$cfgDefaultMain'。请确认已完整解压整个 ZIP 压缩包后再运行安装。" }
            "zh-TW" { throw "缺少預設設定檔：'$cfgDefaultMain'。請確認已完整解壓縮整個 ZIP 壓縮檔後再執行安裝。" }
            default { throw "Required default configuration missing at '$cfgDefaultMain'. Please extract the entire ZIP archive intact before running Deploy.ps1." }
        }
    }

    # -------------------------------------------------------------------------
    # Defense 3: Binary PE Architecture & UIAccess Manifest Consistency
    # -------------------------------------------------------------------------
    foreach ($binPath in @($hostPayloadExe, $watchdogPayloadExe, $workerPayloadExe, $uiAccessPayloadExe)) {
        $binArch = Get-PeBinaryArchitecture -FilePath $binPath
        if ($binArch -ne $nativeOsArch) {
            $binName = [System.IO.Path]::GetFileName($binPath)
            switch ($uiLang) {
                "zh-CN" { throw "安装包架构不匹配：'$binName' 为 '$binArch' 版本，但当前 Windows 为原生 '$nativeOsArch' 架构。请改用 'LiteShell-win-$nativeOsArch.zip' 安装包。" }
                "zh-TW" { throw "安裝包架構不符：'$binName' 為 '$binArch' 版本，但目前 Windows 為原生 '$nativeOsArch' 架構。請改用 'LiteShell-win-$nativeOsArch.zip' 安裝包。" }
                default {
                    throw ("Binary architecture mismatch: '$binName' targets '$binArch', " +
                           "but this Windows installation is native '$nativeOsArch'. " +
                           "Please use the 'LiteShell-win-$nativeOsArch.zip' package instead.")
                }
            }
        }
    }

    $binaryRequiresUIAccess = Test-PeManifestRequiresUIAccess -FilePath $uiAccessPayloadExe
    if ($binaryRequiresUIAccess) {
        if ($NoUIAccess) {
            throw ("Cannot specify -NoUIAccess: '$uiAccessPayloadExe' was built with uiAccess=`"true`" embedded in its Win32 manifest. " +
                   "Windows AppInfo blocks unsigned uiAccess=`"true`" binaries from starting. " +
                   "Omit -NoUIAccess to sign and deploy into '%ProgramFiles%\LiteShell', or rebuild from source with -NoUIAccess for unsigned testing.")
        }
        if (-not (Test-IsUnderTrustedSystemDirectory -TargetDir $DeployDir)) {
            throw ("Invalid DeployDir '$DeployDir' for UIAccess binary: '$uiAccessPayloadExe' has uiAccess=`"true`" embedded in its Win32 manifest. " +
                   "Windows AppInfo requires uiAccess=`"true`" executables to be Authenticode-signed and installed under a trusted system location " +
                   "(such as '%ProgramFiles%\LiteShell'). Use the default DeployDir or rebuild from source with -NoUIAccess.")
        }
    }

    # -------------------------------------------------------------------------
    # Elevated Child Stage Mode (-ElevatedStageOnly)
    # -------------------------------------------------------------------------
    if ($ElevatedStageOnly) {
        if (-not (Test-IsAdministrator)) {
            throw "ElevatedStageOnly mode requires Administrator privileges."
        }
        Deploy-And-SignBinaries `
            -SourcePayloadDir $PayloadDir `
            -UninstallSourcePath $uninstallPayloadPs1 `
            -TargetDeployDir $DeployDir `
            -SignForUIAccess $useUIAccess `
            -ArchLabel $nativeOsArch `
            -SuppressAutoRestartShell $suppressAutoRestart `
            -SessionId $TargetSessionId `
            -SetupSourcePath $setupPayloadExe `
            -DeployScriptSourcePath $PSCommandPath
        exit 0
    }
    } else {
        # -PostStageOnly: Binaries were already verified, staged, and signed by elevated
        # LiteShell.Setup.exe. Verify installed targets exist before Medium-IL activation.
        if ((-not (Test-Path -LiteralPath (Join-Path $DeployDir "LiteShell.Host.exe") -PathType Leaf)) -or
            (-not (Test-Path -LiteralPath (Join-Path $DeployDir "LiteShell.Watchdog.exe") -PathType Leaf))) {
            throw "PostStageOnly failed: LiteShell binaries not found in '$DeployDir'."
        }
    }

    # -------------------------------------------------------------------------
    # Resolve Interactive Session & Determine Cross-Shell vs Hot-Upgrade Mode
    # -------------------------------------------------------------------------
    $selfSessionId = (Get-Process -Id $PID).SessionId
    $resolvedSessionId = if ($TargetSessionId -ge 0) { $TargetSessionId } else { $selfSessionId }
    if ($resolvedSessionId -eq 0) {
        $anyExplorer = @(Get-Process -Name "explorer" -ErrorAction SilentlyContinue | Select-Object -First 1)
        if ($anyExplorer.Count -gt 0) {
            $resolvedSessionId = $anyExplorer[0].SessionId
        }
    }
    $targetSessionId = $resolvedSessionId

    $sessionAccount = Resolve-InteractiveSessionAccount -SessionId $targetSessionId
    if ([string]::IsNullOrWhiteSpace($InteractiveUser) -and (-not [string]::IsNullOrWhiteSpace($sessionAccount.UserName))) {
        $InteractiveUser = $sessionAccount.UserName
    }
    if ([string]::IsNullOrWhiteSpace($InteractiveUserSid) -and (-not [string]::IsNullOrWhiteSpace($sessionAccount.UserSid))) {
        $InteractiveUserSid = $sessionAccount.UserSid
    }

    if ($PostStageOnly) {
        # Elevated hot-update staging already stopped the previous LiteShell instance before swapping binaries.
        $isLiteShellActive = $true
        $isCrossShellSwitch = $false
    } else {
        $isLiteShellActive = Test-IsLiteShellActiveInSession -SessionId $targetSessionId
        $isCrossShellSwitch = (-not $isLiteShellActive)
    }
    $uiLang = Get-DeployUiLanguage

    if ($isCrossShellSwitch -and $NoRegisterWinlogon) {
        switch ($uiLang) {
            "zh-CN" { throw "从原版桌面切换至 LiteShell 需注册 Winlogon\Shell 并重新登录，无法与 -NoRegisterWinlogon 同时使用。" }
            "zh-TW" { throw "從原生桌面切換至 LiteShell 需註冊 Winlogon\Shell 並重新登入，無法與 -NoRegisterWinlogon 同時使用。" }
            default { throw "Switching from Explorer to LiteShell requires registering Winlogon\Shell and signing out/in, so -NoRegisterWinlogon cannot be used." }
        }
    }

    # -------------------------------------------------------------------------
    # Interactive Deployment Confirmation (Production Shell Mode)
    # -------------------------------------------------------------------------
    if (-not $Yes) {
        $confirmed = Confirm-LiteShellDeployment `
            -TargetDeployDir $DeployDir `
            -ArchLabel $nativeOsArch `
            -IsCrossShellSwitch $isCrossShellSwitch
        if (-not $confirmed) {
            switch ($uiLang) {
                "zh-CN" { Write-Host "[已取消] 部署已取消，未修改系统设置。" -ForegroundColor Yellow }
                "zh-TW" { Write-Host "[已取消] 部署已取消，未修改系統設定。" -ForegroundColor Yellow }
                default { Write-Host "[Cancelled] Deployment cancelled. No changes were made." -ForegroundColor Yellow }
            }
            exit 0
        }
    }

    if ($isCrossShellSwitch) {
        Export-PreSwitchWin11StartLayoutSnapshot -ExpectedUserSid $InteractiveUserSid
    }

    $didModifyMachineRegistry = $false
    if ($PostStageOnly) {
        $didModifyMachineRegistry = $suppressAutoRestart
    } else {
    $isAdminNow = Test-IsAdministrator
    $needsElevationForStage = $useUIAccess -or $suppressAutoRestart
    if ((-not $isAdminNow) -and (-not $needsElevationForStage)) {
        $needsElevationForStage = Test-DirectoryRequiresElevationToWrite -TargetDir $DeployDir
    }

    if ((-not $isAdminNow) -and $needsElevationForStage) {
        Write-Host "[UAC] Requesting Administrator privileges to stage & sign LiteShell in '$DeployDir'..." -ForegroundColor Yellow
        $ps64Exe = Join-Path $env:SystemRoot "System32\WindowsPowerShell\v1.0\powershell.exe"
        if (-not (Test-Path -LiteralPath $ps64Exe)) {
            $ps64Exe = "powershell.exe"
        }

        $argList = @(
            "-NoProfile",
            "-ExecutionPolicy", "Bypass",
            "-File", "`"$PSCommandPath`"",
            "-ElevatedStageOnly",
            "-PayloadDir", "`"$PayloadDir`"",
            "-DeployDir", "`"$DeployDir`"",
            "-TargetSessionId", "$targetSessionId"
        )
        if (-not [string]::IsNullOrWhiteSpace($InteractiveUser)) {
            $argList += @("-InteractiveUser", "`"$InteractiveUser`"")
        }
        if (-not [string]::IsNullOrWhiteSpace($InteractiveUserSid)) {
            $argList += @("-InteractiveUserSid", "`"$InteractiveUserSid`"")
        }
        if ($NoUIAccess) { $argList += "-NoUIAccess" }
        if ($NoRegisterWinlogon) { $argList += "-NoRegisterWinlogon" }
        if ($Yes) { $argList += "-Yes" }

        $elevatedProc = $null
        try {
            $elevatedProc = Start-Process -FilePath $ps64Exe -ArgumentList ($argList -join " ") -Verb RunAs -Wait -PassThru
        } catch {
            throw "Administrator elevation was canceled or failed to start: $($_.Exception.Message)"
        }

        if ($null -eq $elevatedProc -or $elevatedProc.ExitCode -ne 0) {
            $exitLabel = if ($null -ne $elevatedProc) { $elevatedProc.ExitCode } else { "unknown" }
            throw "Elevated machine staging/signing failed (exit code $exitLabel)."
        }
        $didModifyMachineRegistry = $suppressAutoRestart
        Write-Host "[UAC] Machine staging and signing completed in '$DeployDir'." -ForegroundColor Green
    } else {
        Deploy-And-SignBinaries `
            -SourcePayloadDir $PayloadDir `
            -UninstallSourcePath $uninstallPayloadPs1 `
            -TargetDeployDir $DeployDir `
            -SignForUIAccess $useUIAccess `
            -ArchLabel $nativeOsArch `
            -SuppressAutoRestartShell $suppressAutoRestart `
            -SessionId $targetSessionId `
            -SetupSourcePath $setupPayloadExe `
            -DeployScriptSourcePath $PSCommandPath
        $didModifyMachineRegistry = $suppressAutoRestart -and $isAdminNow
    }
    }

    # -------------------------------------------------------------------------
    # Interactive Session Live Shell Activation / Hot-Upgrade Phase
    # -------------------------------------------------------------------------
    $hostDst = Join-Path $DeployDir "LiteShell.Host.exe"
    $watchdogDst = Join-Path $DeployDir "LiteShell.Watchdog.exe"
    $uninstallDst = Join-Path $DeployDir "Uninstall.ps1"

    # Production Shell Mode:
    # 1. Synchronously register HKCU Winlogon\Shell.
    #    For cross-shell switches (Explorer -> LiteShell), defer Directory/Drive/CompressedFolder
    #    and App Paths\explorer.exe takeover until Watchdog starts at next logon so Explorer
    #    folder opening keeps working cleanly until the user signs out.
    if (-not $NoRegisterWinlogon) {
        Write-Host "[Register] Registering HKCU Winlogon\Shell -> '$watchdogDst'..." -ForegroundColor Cyan
        $installArgs = if ($isCrossShellSwitch) { "--install --defer-directory-verbs" } else { "--install" }
        try {
            $installExitCode = Invoke-WatchdogCli -WatchdogExe $watchdogDst -Arguments $installArgs
            if ($installExitCode -ne 0) {
                throw "LiteShell.Watchdog.exe $installArgs failed with exit code $installExitCode."
            }
            Sync-UserWinlogonShellRegistry `
                -UserSid $InteractiveUserSid `
                -WatchdogExe $watchdogDst `
                -HostExe $hostDst `
                -DeferDirectoryVerbs:$isCrossShellSwitch
        } catch {
            if ($isCrossShellSwitch) {
                Invoke-MachineRegistryRollback -DidModifyMachineRegistry $didModifyMachineRegistry
                Restore-UserWinlogonShellRegistry -UserSid $InteractiveUserSid
            }
            throw
        }
    }

    # Create/refresh idempotent Start Menu shortcut as a persistent fallback entry.
    # Desktop\LiteShell.lnk is created on-demand by Watchdog when exiting via Ctrl+Alt+Shift+E
    # and automatically removed once LiteShell starts again.
    Install-LiteShellSwitchShortcuts `
        -WatchdogExe $watchdogDst `
        -DeployDir $DeployDir `
        -UserSid $InteractiveUserSid `
        -UiLang $uiLang

    # 2. Cross-shell switch (Explorer -> LiteShell): require sign-out & re-login for a clean session
    if ($isCrossShellSwitch) {
        Write-Host ""
        switch ($uiLang) {
            "zh-CN" {
                Write-Host "[完成] LiteShell ($nativeOsArch) 已就绪，注销并重新登录后生效。" -ForegroundColor Green
                Write-Host "  快捷键: Ctrl+Alt+Shift+E 切回原桌面 | Ctrl+Alt+Shift+R 强制重启" -ForegroundColor Green
                Write-Host "  卸载  : $uninstallDst" -ForegroundColor Gray
            }
            "zh-TW" {
                Write-Host "[完成] LiteShell ($nativeOsArch) 已就緒，登出並重新登入後生效。" -ForegroundColor Green
                Write-Host "  快捷鍵: Ctrl+Alt+Shift+E 切回原生桌面 | Ctrl+Alt+Shift+R 強制重啟" -ForegroundColor Green
                Write-Host "  移除  : $uninstallDst" -ForegroundColor Gray
            }
            default {
                Write-Host "[Success] LiteShell ($nativeOsArch) is ready and will activate on next sign-in." -ForegroundColor Green
                Write-Host "  Shortcuts: Ctrl+Alt+Shift+E Restore Explorer | Ctrl+Alt+Shift+R Force Restart" -ForegroundColor Green
                Write-Host "  Uninstall: $uninstallDst" -ForegroundColor Gray
            }
        }

        if (-not $Yes) {
            Write-Host ""
            $logoffPrompt = switch ($uiLang) {
                "zh-CN" { "请先保存所有工作，是否现在注销以切换至 LiteShell？[Y/N]（默认 N）" }
                "zh-TW" { "請先儲存所有工作，是否現在登出以切換至 LiteShell？[Y/N]（預設 N）" }
                default { "Save all work first. Sign out now to switch to LiteShell? [Y/N] (default N)" }
            }
            $logoffReply = ""
            try {
                $logoffReply = Read-Host -Prompt $logoffPrompt
            } catch {
                $logoffReply = ""
            }
            if (-not [string]::IsNullOrWhiteSpace($logoffReply) -and ($logoffReply.Trim() -imatch "^(Y|YES)$")) {
                switch ($uiLang) {
                    "zh-CN" { Write-Host "[注销] 正在注销当前会话，重新登录后将自动进入 LiteShell..." -ForegroundColor Cyan }
                    "zh-TW" { Write-Host "[登出] 正在登出目前工作階段，重新登入後將自動進入 LiteShell..." -ForegroundColor Cyan }
                    default { Write-Host "[Sign Out] Signing out now; LiteShell will start on next sign-in..." -ForegroundColor Cyan }
                }
                Invoke-SessionLogoff -TargetSessionId $targetSessionId
            } else {
                switch ($uiLang) {
                    "zh-CN" { Write-Host "[提示] 已跳过注销，请保存工作后手动注销并重新登录（或重启）生效。" -ForegroundColor Cyan }
                    "zh-TW" { Write-Host "[提示] 已略過登出，請儲存工作後手動登出並重新登入（或重新開機）生效。" -ForegroundColor Cyan }
                    default { Write-Host "[Note] Sign-out skipped. Save your work, then sign out and sign back in to apply." -ForegroundColor Cyan }
                }
            }
        } else {
            switch ($uiLang) {
                "zh-CN" { Write-Host "[提示] 非交互模式 (-Yes) 已跳过自动注销，请保存工作后手动注销并重新登录生效。" -ForegroundColor Yellow }
                "zh-TW" { Write-Host "[提示] 非互動模式 (-Yes) 已略過自動登出，請儲存工作後手動登出並重新登入生效。" -ForegroundColor Yellow }
                default { Write-Host "[Note] Non-interactive (-Yes) mode: automatic sign-out skipped. Save your work and sign out/in to apply." -ForegroundColor Yellow }
            }
        }
        exit 0
    }

    # 3. Same-shell hot-upgrade (LiteShell -> LiteShell): stop lingering instance and launch upgraded Watchdog
    [void](Stop-RunningLiteShellGracefully -SessionId $targetSessionId -PreserveIme)
    Write-Host "[Switch] Previous LiteShell stopped -> launching upgraded LiteShell..." -ForegroundColor Cyan

    # 4. Launch LiteShell.Watchdog.exe in the interactive session at standard-user Medium IL
    $existingWatchdog = @(Get-Process -Name "LiteShell.Watchdog" -ErrorAction SilentlyContinue |
        Where-Object { $_.SessionId -eq $targetSessionId })
    if ($existingWatchdog.Count -eq 0) {
        Write-Host "[Launch] Starting LiteShell.Watchdog.exe (Medium IL) in interactive session $targetSessionId..." -ForegroundColor Cyan
        Start-LiteShellInInteractiveSession `
            -ExePath $watchdogDst `
            -TargetUser $InteractiveUser `
            -SessionId $targetSessionId
    }

    # 5. Verify sustained liveness & Single-Shell Sovereignty; automatically roll back to explorer.exe on failure
    $alive = Test-LiteShellSustainedLiveness `
        -SessionId $targetSessionId `
        -RequireWatchdog $true `
        -AppearTimeoutMs 20000 `
        -SustainMs 1500

    if (-not $alive) {
        Write-Host "[Rollback] LiteShell did not pass sustained liveness & sovereignty verification! Rolling back to native explorer.exe..." -ForegroundColor Red
        Invoke-MachineRegistryRollback -DidModifyMachineRegistry $didModifyMachineRegistry
        try {
            [void](Invoke-WatchdogCli -WatchdogExe $watchdogDst -Arguments "--restore-explorer --no-launch")
        } catch {
            Write-Warning "[Rollback] Watchdog --restore-explorer unavailable ($($_.Exception.Message)); continuing pure PowerShell registry cleanup."
        }
        Restore-UserWinlogonShellRegistry -UserSid $InteractiveUserSid
        [void](Stop-RunningLiteShellGracefully -SessionId $targetSessionId)

        $stuckProcs = @(Get-Process -Name "LiteShell.Watchdog", "LiteShell.Host", "LiteShell.UIAccess", "LiteShell.Worker" -ErrorAction SilentlyContinue |
            Where-Object { $_.SessionId -eq $targetSessionId })
        if ($stuckProcs.Count -gt 0 -and (-not (Test-IsAdministrator))) {
            $killArgs = @("/F")
            foreach ($sp in $stuckProcs) {
                $killArgs += @("/PID", "$($sp.Id)")
            }
            Start-Process -FilePath (Join-Path $env:SystemRoot "System32\taskkill.exe") -ArgumentList ($killArgs -join " ") -Verb RunAs -WindowStyle Hidden -Wait -ErrorAction SilentlyContinue | Out-Null
        }

        [LiteShellDeployWin32]::RestoreDefaultWorkAreas()

        $trayCheck = [LiteShellDeployWin32]::FindWindowByClass("Shell_TrayWnd")
        if ($trayCheck -eq [IntPtr]::Zero) {
            $headlessExp = @(Get-Process -Name "explorer" -ErrorAction SilentlyContinue | Where-Object { $_.SessionId -eq $targetSessionId })
            $taskkillExe = Join-Path $env:SystemRoot "System32\taskkill.exe"
            foreach ($he in $headlessExp) {
                Start-Process -FilePath $taskkillExe -ArgumentList @("/F", "/PID", "$($he.Id)") -WindowStyle Hidden -Wait -ErrorAction SilentlyContinue | Out-Null
            }
            Start-Sleep -Milliseconds 250
            Start-LiteShellInInteractiveSession -ExePath (Join-Path $env:SystemRoot "explorer.exe") -TargetUser $InteractiveUser -SessionId $targetSessionId
        }
        throw "LiteShell failed liveness verification; automatically restored native Windows Explorer."
    }

    Write-Host ""
    Write-Host "======================================================================" -ForegroundColor Green
    Write-Host "[Success] LiteShell ($nativeOsArch) is now active!" -ForegroundColor Green
    Write-Host "  - Emergency Fallback (restore Explorer) : Ctrl + Alt + Shift + E" -ForegroundColor Green
    Write-Host "  - Force Restart LiteShell Host          : Ctrl + Alt + Shift + R" -ForegroundColor Green
    Write-Host "  - Uninstall & Restore Explorer          : $uninstallDst" -ForegroundColor Green
    Write-Host "======================================================================" -ForegroundColor Green
} catch {
    if ($ElevatedStageOnly -or $ElevatedRollbackOnly) {
        Write-Host ""
        Write-Host "======================================================================" -ForegroundColor Red
        Write-Host "[Error] Elevated helper operation failed:" -ForegroundColor Red
        Write-Host $_.Exception.Message -ForegroundColor Red
        if (-not [string]::IsNullOrWhiteSpace($_.ScriptStackTrace)) {
            Write-Host $_.ScriptStackTrace -ForegroundColor DarkRed
        }
        Write-Host "======================================================================" -ForegroundColor Red
        if (-not $Yes) {
            Write-Host "Closing elevated helper window in 5 seconds..." -ForegroundColor Yellow
            Start-Sleep -Seconds 5
        }
        exit 1
    }

    Write-Host "[Fatal] $($_.Exception.Message)" -ForegroundColor Red
    if (-not [string]::IsNullOrWhiteSpace($_.ScriptStackTrace)) {
        Write-Host $_.ScriptStackTrace -ForegroundColor DarkRed
    }

    # Prevent stranding the user without any running shell if a hot-upgrade fails mid-way
    if ((-not $ElevatedStageOnly) -and (-not $ElevatedRollbackOnly) -and $isLiteShellActive) {
        try {
            $wdRunning = @(Get-Process -Name "LiteShell.Watchdog" -ErrorAction SilentlyContinue | Where-Object { $_.SessionId -eq $targetSessionId })
            $trayCheck = [LiteShellDeployWin32]::FindWindowByClass("Shell_TrayWnd")
            if ($wdRunning.Count -eq 0 -and $trayCheck -eq [IntPtr]::Zero) {
                Write-Host "[Recovery] No active shell detected after hot-upgrade failure. Restoring native Windows Explorer..." -ForegroundColor Yellow
                Invoke-MachineRegistryRollback -DidModifyMachineRegistry $didModifyMachineRegistry
                Restore-UserWinlogonShellRegistry -UserSid $InteractiveUserSid
                [LiteShellDeployWin32]::RestoreDefaultWorkAreas()
                Start-LiteShellInInteractiveSession -ExePath (Join-Path $env:SystemRoot "explorer.exe") -TargetUser $InteractiveUser -SessionId $targetSessionId
            }
        } catch {}
    }

    exit 1
}
