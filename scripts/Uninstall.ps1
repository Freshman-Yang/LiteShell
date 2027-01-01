<#
.SYNOPSIS
    Completely uninstall LiteShell, clean up all deployment files, user state,
    registry entries, scheduled tasks, and UIAccess certificates, and restore
    the native Windows Explorer shell (explorer.exe) with full taskbar & desktop.

.DESCRIPTION
    1. Immediately unlocks working directory handles ($env:SystemRoot) and ensures
       64-bit Windows PowerShell execution.
    2. Performs a single UAC elevation and self-relocation to %TEMP% when invoked
       without Administrator privileges or from inside $DeployDir, preventing
       double-UAC prompts and self-deletion file locks while preserving the
       interactive desktop user's identity and AppData paths.
    3. Clears HKLM and per-user (HKCU + all loaded HKEY_USERS\S-1-5-21-*) shell
       overrides BEFORE starting explorer.exe so Explorer creates Shell_TrayWnd
       instead of opening a standalone folder window.
    4. Gracefully stops LiteShell.Watchdog.exe and LiteShell.Host.exe, releases
       executable locks, and restores full monitor work areas.
    5. Terminates headless COM-surrogate explorer.exe instances and launches
       native explorer.exe in the interactive desktop user's session at Medium IL.
    6. Cleans up all LiteShell registry keys (Directory/Drive verbs, FileAssociations,
       LiteShell.Assoc.*, VolatileSession, ShellPrograms), scheduled tasks,
       self-signed UIAccess certificates, AppData/Temp traces (preserving user
       TOML configs when -KeepUserConfig is specified), and $DeployDir.
#>

[CmdletBinding()]
param(
    [string]$DeployDir = "",

    [switch]$KeepUserConfig,

    [string]$CallerUser = "",

    [string]$CallerSid = "",

    [string]$CallerRoamingAppData = "",

    [string]$CallerLocalAppData = "",

    [string]$CallerDesktopDir = "",

    [switch]$RelocatedElevated
)

$ErrorActionPreference = "Stop"

# -----------------------------------------------------------------------------
# 1. Immediate Working Directory Unlock + 64-bit PowerShell Check
# -----------------------------------------------------------------------------
$sysRoot = if (-not [string]::IsNullOrWhiteSpace($env:SystemRoot)) {
    $env:SystemRoot
} else {
    "C:\Windows"
}

try {
    Set-Location -LiteralPath $sysRoot -ErrorAction SilentlyContinue
    [System.Environment]::CurrentDirectory = $sysRoot
} catch {
}

function Format-QuotedPsArg {
    param(
        [AllowEmptyString()]
        [string]$Value
    )
    if ($null -eq $Value) {
        return '""'
    }
    $escaped = $Value -replace '"', '\"'
    if ($escaped.EndsWith("\")) {
        $escaped = $escaped -replace '(\\+)$', '$1$1'
    }
    return '"' + $escaped + '"'
}

if ([Environment]::Is64BitOperatingSystem -and -not [Environment]::Is64BitProcess) {
    $sysNativePs = Join-Path $sysRoot "Sysnative\WindowsPowerShell\v1.0\powershell.exe"
    if (Test-Path -LiteralPath $sysNativePs) {
        $relaunchParts = New-Object System.Collections.Generic.List[string]
        [void]$relaunchParts.Add("-NoProfile")
        [void]$relaunchParts.Add("-ExecutionPolicy")
        [void]$relaunchParts.Add("Bypass")
        [void]$relaunchParts.Add("-File")
        [void]$relaunchParts.Add((Format-QuotedPsArg -Value $PSCommandPath))

        if (-not [string]::IsNullOrWhiteSpace($DeployDir)) {
            [void]$relaunchParts.Add("-DeployDir")
            [void]$relaunchParts.Add((Format-QuotedPsArg -Value $DeployDir))
        }
        if ($KeepUserConfig) {
            [void]$relaunchParts.Add("-KeepUserConfig")
        }
        if (-not [string]::IsNullOrWhiteSpace($CallerUser)) {
            [void]$relaunchParts.Add("-CallerUser")
            [void]$relaunchParts.Add((Format-QuotedPsArg -Value $CallerUser))
        }
        if (-not [string]::IsNullOrWhiteSpace($CallerSid)) {
            [void]$relaunchParts.Add("-CallerSid")
            [void]$relaunchParts.Add((Format-QuotedPsArg -Value $CallerSid))
        }
        if (-not [string]::IsNullOrWhiteSpace($CallerRoamingAppData)) {
            [void]$relaunchParts.Add("-CallerRoamingAppData")
            [void]$relaunchParts.Add((Format-QuotedPsArg -Value $CallerRoamingAppData))
        }
        if (-not [string]::IsNullOrWhiteSpace($CallerLocalAppData)) {
            [void]$relaunchParts.Add("-CallerLocalAppData")
            [void]$relaunchParts.Add((Format-QuotedPsArg -Value $CallerLocalAppData))
        }
        if (-not [string]::IsNullOrWhiteSpace($CallerDesktopDir)) {
            [void]$relaunchParts.Add("-CallerDesktopDir")
            [void]$relaunchParts.Add((Format-QuotedPsArg -Value $CallerDesktopDir))
        }
        if ($RelocatedElevated) {
            [void]$relaunchParts.Add("-RelocatedElevated")
        }

        $proc64 = Start-Process -FilePath $sysNativePs -ArgumentList ($relaunchParts -join " ") -WorkingDirectory $sysRoot -NoNewWindow -Wait -PassThru
        $code64 = if ($null -ne $proc64) { [int]$proc64.ExitCode } else { 1 }
        exit $code64
    }
}

# -----------------------------------------------------------------------------
# Path & Privilege Helpers Needed Before Self-Relocation / Elevation
# -----------------------------------------------------------------------------
function Normalize-FullPath {
    param(
        [string]$PathValue
    )
    if ([string]::IsNullOrWhiteSpace($PathValue)) {
        return ""
    }
    try {
        $expanded = [Environment]::ExpandEnvironmentVariables($PathValue.Trim().Trim('"'))
        $full = [System.IO.Path]::GetFullPath($expanded)
        $root = [System.IO.Path]::GetPathRoot($full)
        if (-not [string]::IsNullOrWhiteSpace($root) -and ($full -ieq $root)) {
            return $full
        }
        return $full.TrimEnd('\', '/')
    } catch {
        return ""
    }
}

function Test-IsSubPathOrEqual {
    param(
        [string]$ChildPath,
        [string]$ParentPath
    )
    $normChild = Normalize-FullPath -PathValue $ChildPath
    $normParent = Normalize-FullPath -PathValue $ParentPath
    if ([string]::IsNullOrWhiteSpace($normChild) -or [string]::IsNullOrWhiteSpace($normParent)) {
        return $false
    }
    if ($normChild -ieq $normParent) {
        return $true
    }
    $parentPrefix = if ($normParent.EndsWith("\")) { $normParent } else { $normParent + "\" }
    return $normChild.StartsWith($parentPrefix, [System.StringComparison]::OrdinalIgnoreCase)
}

function Test-IsSourceWorkspaceDirectory {
    param(
        [string]$CandidatePath
    )
    $cur = Normalize-FullPath -PathValue $CandidatePath
    if ([string]::IsNullOrWhiteSpace($cur)) {
        return $false
    }
    try {
        for ($depth = 0; $depth -lt 6 -and -not [string]::IsNullOrWhiteSpace($cur); $depth++) {
            if ((Test-Path -LiteralPath (Join-Path $cur "CMakeLists.txt")) -or
                (Test-Path -LiteralPath (Join-Path $cur ".git"))) {
                return $true
            }
            $parent = Split-Path -Parent $cur
            if ([string]::IsNullOrWhiteSpace($parent) -or ($parent -ieq $cur)) {
                break
            }
            $cur = $parent
        }
    } catch {
        return $true
    }
    return $false
}

function Get-ProgramFiles64Path {
    if (-not [string]::IsNullOrWhiteSpace($env:ProgramW6432)) {
        return $env:ProgramW6432
    }
    if (-not [string]::IsNullOrWhiteSpace($env:ProgramFiles)) {
        return $env:ProgramFiles
    }
    return "C:\Program Files"
}

function Test-IsAdministrator {
    $identity = [Security.Principal.WindowsIdentity]::GetCurrent()
    $principal = New-Object Security.Principal.WindowsPrincipal($identity)
    return $principal.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)
}

# -----------------------------------------------------------------------------
# 2. Resolve $DeployDir & Capture Caller Context
# -----------------------------------------------------------------------------
$tempRootPath = Normalize-FullPath -PathValue ([System.IO.Path]::GetTempPath())
$envTempPath = Normalize-FullPath -PathValue $env:TEMP

if ([string]::IsNullOrWhiteSpace($DeployDir)) {
    $scriptRootNorm = Normalize-FullPath -PathValue $PSScriptRoot
    $scriptInTemp = (Test-IsSubPathOrEqual -ChildPath $scriptRootNorm -ParentPath $tempRootPath) -or
                    ((-not [string]::IsNullOrWhiteSpace($envTempPath)) -and (Test-IsSubPathOrEqual -ChildPath $scriptRootNorm -ParentPath $envTempPath))
    $scriptInSourceRepo = Test-IsSourceWorkspaceDirectory -CandidatePath $scriptRootNorm
    $scriptHasBinaries = (-not [string]::IsNullOrWhiteSpace($scriptRootNorm)) -and (
        (Test-Path -LiteralPath (Join-Path $scriptRootNorm "LiteShell.Host.exe")) -or
        (Test-Path -LiteralPath (Join-Path $scriptRootNorm "LiteShell.Watchdog.exe"))
    )

    if ($scriptHasBinaries -and (-not $scriptInSourceRepo) -and (-not $scriptInTemp)) {
        $DeployDir = $scriptRootNorm
    } else {
        $DeployDir = Join-Path (Get-ProgramFiles64Path) "LiteShell"
    }
}
$DeployDir = Normalize-FullPath -PathValue $DeployDir

if ([string]::IsNullOrWhiteSpace($CallerSid)) {
    try {
        $curId = [Security.Principal.WindowsIdentity]::GetCurrent()
        if ($null -ne $curId) {
            if ([string]::IsNullOrWhiteSpace($CallerUser) -and -not [string]::IsNullOrWhiteSpace($curId.Name)) {
                $CallerUser = [string]$curId.Name
            }
            if ($null -ne $curId.User -and -not [string]::IsNullOrWhiteSpace($curId.User.Value)) {
                $CallerSid = [string]$curId.User.Value
            }
        }
    } catch {
    }
    if ([string]::IsNullOrWhiteSpace($CallerRoamingAppData) -and -not [string]::IsNullOrWhiteSpace($env:APPDATA)) {
        $CallerRoamingAppData = $env:APPDATA
    }
    if ([string]::IsNullOrWhiteSpace($CallerLocalAppData) -and -not [string]::IsNullOrWhiteSpace($env:LOCALAPPDATA)) {
        $CallerLocalAppData = $env:LOCALAPPDATA
    }
    if ([string]::IsNullOrWhiteSpace($CallerDesktopDir)) {
        try {
            $CallerDesktopDir = [Environment]::GetFolderPath("Desktop")
        } catch {}
    }
}

# -----------------------------------------------------------------------------
# 3. Single UAC Elevation & Escape CWD from $DeployDir
# -----------------------------------------------------------------------------
$isAdmin = Test-IsAdministrator
try {
    Set-Location -LiteralPath $sysRoot -ErrorAction SilentlyContinue
    [Environment]::CurrentDirectory = $sysRoot
} catch {}

if (-not $isAdmin) {
    $argParts = New-Object System.Collections.Generic.List[string]
    [void]$argParts.Add("-NoProfile")
    [void]$argParts.Add("-ExecutionPolicy")
    [void]$argParts.Add("Bypass")
    [void]$argParts.Add("-File")
    [void]$argParts.Add((Format-QuotedPsArg -Value $PSCommandPath))
    [void]$argParts.Add("-DeployDir")
    [void]$argParts.Add((Format-QuotedPsArg -Value $DeployDir))

    if (-not [string]::IsNullOrWhiteSpace($CallerUser)) {
        [void]$argParts.Add("-CallerUser")
        [void]$argParts.Add((Format-QuotedPsArg -Value $CallerUser))
    }
    if (-not [string]::IsNullOrWhiteSpace($CallerSid)) {
        [void]$argParts.Add("-CallerSid")
        [void]$argParts.Add((Format-QuotedPsArg -Value $CallerSid))
    }
    if (-not [string]::IsNullOrWhiteSpace($CallerRoamingAppData)) {
        [void]$argParts.Add("-CallerRoamingAppData")
        [void]$argParts.Add((Format-QuotedPsArg -Value $CallerRoamingAppData))
    }
    if (-not [string]::IsNullOrWhiteSpace($CallerLocalAppData)) {
        [void]$argParts.Add("-CallerLocalAppData")
        [void]$argParts.Add((Format-QuotedPsArg -Value $CallerLocalAppData))
    }
    if (-not [string]::IsNullOrWhiteSpace($CallerDesktopDir)) {
        [void]$argParts.Add("-CallerDesktopDir")
        [void]$argParts.Add((Format-QuotedPsArg -Value $CallerDesktopDir))
    }
    [void]$argParts.Add("-RelocatedElevated")
    if ($KeepUserConfig) {
        [void]$argParts.Add("-KeepUserConfig")
    }

    $psExe64 = Join-Path $sysRoot "System32\WindowsPowerShell\v1.0\powershell.exe"
    if (-not (Test-Path -LiteralPath $psExe64)) {
        $psExe64 = "powershell.exe"
    }

    $childExitCode = 1
    try {
        Write-Host "[Uninstall] Requesting Administrator privileges to uninstall LiteShell..." -ForegroundColor Cyan
        $elevProc = Start-Process -FilePath $psExe64 -ArgumentList ($argParts -join " ") -WorkingDirectory $sysRoot -Verb RunAs -Wait -PassThru -ErrorAction Stop
        if ($null -ne $elevProc) {
            $childExitCode = [int]$elevProc.ExitCode
        }
    } catch {
        Write-Host "[Uninstall] Elevation cancelled or failed: $($_.Exception.Message)" -ForegroundColor Red
        $childExitCode = 1
    }

    exit $childExitCode
}

# -----------------------------------------------------------------------------
# Win32 Interop Helper (C# 5 compatible for Windows PowerShell 5.1)
# -----------------------------------------------------------------------------
if (-not ("LiteShellUninstallWin32" -as [type])) {
    Add-Type -TypeDefinition @"
using System;
using System.Collections.Generic;
using System.Diagnostics;
using System.Runtime.InteropServices;
using System.Security.Principal;

public static class LiteShellUninstallWin32 {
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

    [DllImport("user32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
    private static extern IntPtr FindWindowW(string lpClassName, IntPtr lpWindowName);

    [DllImport("user32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
    private static extern IntPtr FindWindowExW(IntPtr hWndParent, IntPtr hWndChildAfter, string lpszClass, IntPtr lpszWindow);

    [DllImport("user32.dll", SetLastError = true)]
    public static extern IntPtr GetShellWindow();

    [DllImport("user32.dll", SetLastError = true)]
    public static extern uint GetWindowThreadProcessId(IntPtr hWnd, out uint lpdwProcessId);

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

    [DllImport("kernel32.dll")]
    public static extern uint WTSGetActiveConsoleSessionId();

    [DllImport("kernel32.dll", SetLastError = true)]
    private static extern IntPtr OpenProcess(uint dwDesiredAccess, [MarshalAs(UnmanagedType.Bool)] bool bInheritHandle, uint dwProcessId);

    [DllImport("kernel32.dll", SetLastError = true)]
    [return: MarshalAs(UnmanagedType.Bool)]
    private static extern bool CloseHandle(IntPtr hObject);

    [DllImport("advapi32.dll", SetLastError = true)]
    [return: MarshalAs(UnmanagedType.Bool)]
    private static extern bool OpenProcessToken(IntPtr ProcessHandle, uint DesiredAccess, out IntPtr TokenHandle);

    [DllImport("advapi32.dll", SetLastError = true)]
    [return: MarshalAs(UnmanagedType.Bool)]
    private static extern bool GetTokenInformation(IntPtr TokenHandle, int TokenInformationClass, out int TokenInformation, int TokenInformationLength, out int ReturnLength);

    [DllImport("advapi32.dll", SetLastError = true)]
    [return: MarshalAs(UnmanagedType.Bool)]
    private static extern bool DuplicateTokenEx(IntPtr hExistingToken, uint dwDesiredAccess, IntPtr lpTokenAttributes, int ImpersonationLevel, int TokenType, out IntPtr phNewToken);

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

    [DllImport("shell32.dll")]
    private static extern void SHChangeNotify(int wEventId, uint uFlags, IntPtr dwItem1, IntPtr dwItem2);

    [DllImport("msctf.dll")]
    private static extern int TF_PostAllThreadMsg(uint dwMsg, uint dwFlags);

    public static void NotifyImeTsf3OverrideChanged() {
        try {
            TF_PostAllThreadMsg(0x17u, 0u);
            TF_PostAllThreadMsg(0x02u, 0u);
        } catch {
        }
    }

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

    public static void RestoreDefaultWorkAreas() {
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
    }

    public static void NotifyAssociationsChanged() {
        const int SHCNE_ASSOCCHANGED = 0x08000000;
        const uint SHCNF_IDLIST = 0x0000;
        try {
            SHChangeNotify(SHCNE_ASSOCCHANGED, SHCNF_IDLIST, IntPtr.Zero, IntPtr.Zero);
        } catch {
        }
    }

    public static bool TryResolveSessionOwnerViaToken(int sessionId, out string accountName, out string sidString) {
        accountName = "";
        sidString = "";
        const uint PROCESS_QUERY_LIMITED_INFORMATION = 0x1000;
        const uint TOKEN_QUERY = 0x0008;

        string[] donorNames = new string[] { "sihost", "taskhostw", "explorer", "ctfmon" };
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
                    try {
                        IntPtr hTok = IntPtr.Zero;
                        if (OpenProcessToken(hProc, TOKEN_QUERY, out hTok) && hTok != IntPtr.Zero) {
                            try {
                                using (WindowsIdentity id = new WindowsIdentity(hTok)) {
                                    if (id.User != null && id.User.Value.StartsWith("S-1-5-21-", StringComparison.OrdinalIgnoreCase)) {
                                        accountName = id.Name ?? "";
                                        sidString = id.User.Value;
                                        return true;
                                    }
                                }
                            } finally {
                                CloseHandle(hTok);
                            }
                        }
                    } finally {
                        CloseHandle(hProc);
                    }
                } catch {
                }
            }
        }
        return false;
    }

    public static bool StartMediumIlViaUserToken(string exePath, string arguments, string workingDir, int sessionId, string preferredSid) {
        const uint PROCESS_QUERY_LIMITED_INFORMATION = 0x1000;
        const uint TOKEN_DUPLICATE = 0x0002;
        const uint TOKEN_QUERY = 0x0008;
        const uint TOKEN_ASSIGN_PRIMARY = 0x0001;
        const uint TOKEN_ADJUST_DEFAULT = 0x0080;
        const uint TOKEN_ADJUST_SESSIONID = 0x0100;
        const int TokenElevation = 20;

        string[] donorNames = new string[] { "sihost", "taskhostw", "ctfmon", "RuntimeBroker" };
        for (int pass = 0; pass < 2; pass++) {
            bool requirePreferredSid = (pass == 0) && !string.IsNullOrWhiteSpace(preferredSid);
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
                        try {
                            IntPtr hTok = IntPtr.Zero;
                            if (OpenProcessToken(hProc, TOKEN_DUPLICATE | TOKEN_QUERY, out hTok) && hTok != IntPtr.Zero) {
                                try {
                                    bool sidOk = true;
                                    if (requirePreferredSid) {
                                        try {
                                            using (WindowsIdentity id = new WindowsIdentity(hTok)) {
                                                sidOk = (id.User != null) &&
                                                        string.Equals(id.User.Value, preferredSid, StringComparison.OrdinalIgnoreCase);
                                            }
                                        } catch {
                                            sidOk = false;
                                        }
                                    }

                                    int isElev = 1;
                                    int retLen = 0;
                                    if (sidOk && GetTokenInformation(hTok, TokenElevation, out isElev, sizeof(int), out retLen) && isElev == 0) {
                                        IntPtr hPrimary = IntPtr.Zero;
                                        if (DuplicateTokenEx(
                                                hTok,
                                                TOKEN_QUERY | TOKEN_DUPLICATE | TOKEN_ASSIGN_PRIMARY | TOKEN_ADJUST_DEFAULT | TOKEN_ADJUST_SESSIONID,
                                                IntPtr.Zero,
                                                2,
                                                1,
                                                out hPrimary)) {
                                            STARTUPINFOW si = new STARTUPINFOW();
                                            si.cb = Marshal.SizeOf(typeof(STARTUPINFOW));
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
                                                return true;
                                            }
                                        }
                                    }
                                } finally {
                                    CloseHandle(hTok);
                                }
                            }
                        } finally {
                            CloseHandle(hProc);
                        }
                    } catch {
                    }
                }
            }
            if (!requirePreferredSid) {
                break;
            }
        }
        return false;
    }
}
"@
}

# -----------------------------------------------------------------------------
# Core Uninstall & Restore Functions
# -----------------------------------------------------------------------------
function Resolve-InteractiveSessionAccount {
    param(
        [int]$SessionId,
        [string]$FallbackUser = "",
        [string]$FallbackSid = ""
    )

    $currentIdentity = [Security.Principal.WindowsIdentity]::GetCurrent()
    $result = @{
        UserName = if ($null -ne $currentIdentity) { [string]$currentIdentity.Name } else { "" }
        UserSid  = if ($null -ne $currentIdentity -and $null -ne $currentIdentity.User) { [string]$currentIdentity.User.Value } else { "" }
    }

    # Prefer the non-system caller identity over an elevated separate-Admin fallback
    if ($FallbackSid -match "^S-1-5-21-[\d-]+$") {
        $result.UserSid = $FallbackSid
        if (-not [string]::IsNullOrWhiteSpace($FallbackUser)) {
            $result.UserName = $FallbackUser
        }
    }

    # Fast Win32 token inspection of interactive session shell host processes (sihost/taskhostw/explorer)
    $tokAccount = ""
    $tokSid = ""
    if ([LiteShellUninstallWin32]::TryResolveSessionOwnerViaToken($SessionId, [ref]$tokAccount, [ref]$tokSid)) {
        if ($tokSid -match "^S-1-5-21-[\d-]+$") {
            $result.UserSid = $tokSid
            if (-not [string]::IsNullOrWhiteSpace($tokAccount)) {
                $result.UserName = $tokAccount
            }
            return $result
        }
    }

    # CIM/WMI fallback for session owner resolution
    try {
        $candidates = @(Get-CimInstance Win32_Process -Filter "SessionId = $SessionId AND (Name = 'sihost.exe' OR Name = 'taskhostw.exe' OR Name = 'explorer.exe')" -ErrorAction Stop)
        foreach ($proc in $candidates) {
            $ownerRes = Invoke-CimMethod -InputObject $proc -MethodName GetOwner -ErrorAction SilentlyContinue
            $sidRes = Invoke-CimMethod -InputObject $proc -MethodName GetOwnerSid -ErrorAction SilentlyContinue
            if ($null -ne $ownerRes -and $ownerRes.ReturnValue -eq 0 -and -not [string]::IsNullOrWhiteSpace($ownerRes.User)) {
                $acctName = if (-not [string]::IsNullOrWhiteSpace($ownerRes.Domain)) {
                    "$($ownerRes.Domain)\$($ownerRes.User)"
                } else {
                    [string]$ownerRes.User
                }
                if ($null -ne $sidRes -and $sidRes.ReturnValue -eq 0 -and ($sidRes.Sid -match "^S-1-5-21-[\d-]+$")) {
                    $result.UserName = $acctName
                    $result.UserSid = [string]$sidRes.Sid
                    break
                }
            }
        }
    } catch {
    }

    return $result
}

function Get-TargetUserHiveSids {
    param(
        [string]$InteractiveSid,
        [string]$OriginalCallerSid
    )
    $sids = New-Object System.Collections.Generic.HashSet[string]([System.StringComparer]::OrdinalIgnoreCase)
    try {
        foreach ($name in @([Microsoft.Win32.Registry]::Users.GetSubKeyNames())) {
            if ($name -match "^S-1-5-21-[\d-]+$") {
                [void]$sids.Add($name)
            }
        }
    } catch {
    }
    foreach ($extraSid in @($InteractiveSid, $OriginalCallerSid)) {
        if (-not [string]::IsNullOrWhiteSpace($extraSid) -and ($extraSid -match "^S-1-5-21-[\d-]+$")) {
            [void]$sids.Add($extraSid)
        }
    }
    return @($sids)
}

function Clear-UserShellOverridesFromRoot {
    param(
        [Microsoft.Win32.RegistryKey]$UserRoot,
        [string]$HiveLabel
    )
    if ($null -eq $UserRoot) {
        return
    }

    foreach ($subPath in @(
        "Software\Microsoft\Windows NT\CurrentVersion\Winlogon",
        "Software\Microsoft\Windows\CurrentVersion\Policies\System"
    )) {
        $subKey = $null
        try {
            $subKey = $UserRoot.OpenSubKey($subPath, $true)
            if ($null -ne $subKey) {
                $shellVal = $subKey.GetValue("Shell", $null)
                if ($null -ne $shellVal -and ([string]$shellVal -match "(?i)liteshell")) {
                    $subKey.DeleteValue("Shell", $false)
                    Write-Host "[Uninstall] Cleared $HiveLabel\$subPath\Shell override." -ForegroundColor Green
                }
            }
        } catch {
        } finally {
            if ($null -ne $subKey) { $subKey.Dispose() }
        }
    }
}

function Clear-LiteShellDirectoryAndDriveVerbs {
    param(
        [Microsoft.Win32.RegistryKey]$UserRoot,
        [string]$HiveLabel,
        [ref]$AnyAssocChanged
    )
    if ($null -eq $UserRoot) {
        return
    }

    $classVerbSets = @(
        @{ Class = "Directory";        Verbs = @("open", "explore"); DefaultVerb = "open" }
        @{ Class = "Drive";            Verbs = @("open", "explore"); DefaultVerb = "open" }
        @{ Class = "CompressedFolder"; Verbs = @("open", "explore"); DefaultVerb = "open" }
        @{ Class = "Windows.IsoFile";  Verbs = @("mount", "open");   DefaultVerb = "mount" }
        @{ Class = "Windows.VhdFile";  Verbs = @("mount", "open");   DefaultVerb = "mount" }
    )
    foreach ($entry in $classVerbSets) {
        $cls = $entry.Class
        $defaultVerb = $entry.DefaultVerb
        $clsKey = $null
        $shellKey = $null
        try {
            $clsKey = $UserRoot.OpenSubKey("Software\Classes\$cls", $true)
            if ($null -eq $clsKey) {
                continue
            }
            $shellKey = $clsKey.OpenSubKey("shell", $true)
            if ($null -eq $shellKey) {
                continue
            }

            $removedAnyVerb = $false
            foreach ($verb in $entry.Verbs) {
                $verbKey = $shellKey.OpenSubKey($verb, $false)
                if ($null -ne $verbKey) {
                    $isVerbManaged = $false
                    try {
                        $verbMarker = $verbKey.GetValue("LiteShellManaged", $null)
                        if ($null -ne $verbMarker -and ([int]$verbMarker -eq 1)) {
                            $isVerbManaged = $true
                        }
                        $cmdKey = $verbKey.OpenSubKey("command", $false)
                        if ($null -ne $cmdKey) {
                            try {
                                $cmdMarker = $cmdKey.GetValue("LiteShellManaged", $null)
                                $cmdDef = $cmdKey.GetValue("", $null)
                                if (($null -ne $cmdMarker -and ([int]$cmdMarker -eq 1)) -or
                                    ($null -ne $cmdDef -and ([string]$cmdDef -match "(?i)liteshell"))) {
                                    $isVerbManaged = $true
                                }
                            } finally {
                                $cmdKey.Dispose()
                            }
                        }
                    } finally {
                        $verbKey.Dispose()
                    }

                    if ($isVerbManaged) {
                        $shellKey.DeleteSubKeyTree($verb, $false)
                        $removedAnyVerb = $true
                        $AnyAssocChanged.Value = $true
                        Write-Host "[Uninstall] Restored $HiveLabel\Software\Classes\$cls\shell\$verb verb." -ForegroundColor Green
                    }
                }
            }

            $valNames = @($shellKey.GetValueNames())
            $hasShellManaged = ($valNames -contains "LiteShellManaged")
            $shellDef = [string]$shellKey.GetValue("", "")

            $remainingDefault = $shellKey.OpenSubKey($defaultVerb, $false)
            $defaultStillExists = ($null -ne $remainingDefault)
            if ($null -ne $remainingDefault) {
                $remainingDefault.Dispose()
            }

            if ($hasShellManaged -or (($shellDef -ieq $defaultVerb) -and (-not $defaultStillExists))) {
                $shellKey.DeleteValue("", $false)
                $shellKey.DeleteValue("LiteShellManaged", $false)
                $AnyAssocChanged.Value = $true
            }

            $remSubKeys = $shellKey.SubKeyCount
            $remValNames = @($shellKey.GetValueNames())
            $onlyEmptyDefault = ($remValNames.Count -eq 1) -and
                                ($remValNames[0] -eq "") -and
                                [string]::IsNullOrEmpty([string]$shellKey.GetValue("", ""))
            $canDeleteShellKey = ($remSubKeys -eq 0) -and (($remValNames.Count -eq 0) -or $onlyEmptyDefault)

            $shellKey.Dispose()
            $shellKey = $null

            if ($canDeleteShellKey -and ($removedAnyVerb -or $hasShellManaged -or ($shellDef -ieq $defaultVerb))) {
                $clsKey.DeleteSubKey("shell", $false)
            }
        } catch {
        } finally {
            if ($null -ne $shellKey) { $shellKey.Dispose() }
            if ($null -ne $clsKey) { $clsKey.Dispose() }
        }
    }

    # Remove LiteShell-managed App Paths\explorer.exe override if present
    $appPathsKey = $null
    try {
        $appPathsKey = $UserRoot.OpenSubKey("Software\Microsoft\Windows\CurrentVersion\App Paths", $true)
        if ($null -ne $appPathsKey) {
            $expKey = $appPathsKey.OpenSubKey("explorer.exe", $false)
            if ($null -ne $expKey) {
                $isManagedExp = $false
                try {
                    $expMarker = $expKey.GetValue("LiteShellManaged", $null)
                    $expDef = $expKey.GetValue("", $null)
                    if (($null -ne $expMarker -and ([int]$expMarker -eq 1)) -or
                        ($null -ne $expDef -and ([string]$expDef -match "(?i)liteshell"))) {
                        $isManagedExp = $true
                    }
                } finally {
                    $expKey.Dispose()
                }
                if ($isManagedExp) {
                    $appPathsKey.DeleteSubKeyTree("explorer.exe", $false)
                    $AnyAssocChanged.Value = $true
                    Write-Host "[Uninstall] Restored $HiveLabel\Software\Microsoft\Windows\CurrentVersion\App Paths\explorer.exe." -ForegroundColor Green
                }
            }
        }
    } catch {
    } finally {
        if ($null -ne $appPathsKey) { $appPathsKey.Dispose() }
    }
}

function Restore-LiteShellManagedImeFromRoot {
    param(
        [Microsoft.Win32.RegistryKey]$UserRoot,
        [string]$HiveLabel
    )
    if ($null -eq $UserRoot) {
        return $false
    }

    $compatKey = $null
    $anyRestored = $false
    $anyTsfRestored = $false
    $anyTkRestored = $false
    $tsfRootHadNoSubKey = $false
    $touchedClsids = New-Object System.Collections.Generic.List[string]
    $subkeysToPrune = New-Object System.Collections.Generic.List[string]
    try {
        $compatKey = $UserRoot.OpenSubKey("Software\LiteShell\ImeCompat", $true)
        if ($null -eq $compatKey) {
            return $false
        }

        foreach ($id in @($compatKey.GetSubKeyNames())) {
            $isTkEntry = ($id -match "^(?i)TK_")
            $entryKey = $null
            try {
                $entryKey = $compatKey.OpenSubKey($id, $false)
                if ($null -ne $entryKey) {
                    $subKey = [string]$entryKey.GetValue("SubKey", "")
                    $valName = [string]$entryKey.GetValue("ValueName", "")
                    $tipClsid = [string]$entryKey.GetValue("TipClsid", "")
                    $hadSubKey = [int]$entryKey.GetValue("HadSubKey", 1)
                    $hadValue = [int]$entryKey.GetValue("HadValue", 0)
                    $valType = [int]$entryKey.GetValue("ValueType", 4) # REG_DWORD = 4, REG_SZ = 1
                    $origData = [int]$entryKey.GetValue("OriginalData", 0)
                    $origStrData = [string]$entryKey.GetValue("OriginalStrData", "")
                    $entryKey.Dispose()
                    $entryKey = $null

                    $isValidTarget = ($subKey -notmatch "\.\.") -and (
                        (($subKey -match "^(?i)Software\\Microsoft\\Input\\TSF\\Tsf3Override(\\.+)?$") -and ($valName -match "^(?i)NoTsf3Override")) -or
                        (($subKey -ieq "Software\Microsoft\InputMethod\Settings\CHS") -and ($valName -ieq "UseLegacyPinyin")) -or
                        (($subKey -ieq "Software\Microsoft\Input") -and ($valName -in @("IsInputAppPreloadEnabled", "InputAppId"))) -or
                        (($subKey -ieq "Software\Microsoft\Windows\CurrentVersion\TouchKeyboard") -and ($valName -in @("DisableXamlIslandExperience", "DisableNewKeyboardExperience"))) -or
                        (($subKey -ieq "Software\Microsoft\TabletTip\1.7") -and ($valName -in @("DisableXamlIslandExperience", "DisableNewKeyboardExperience", "EnableDesktopModeAutoInvoke", "TouchKeyboardTapInvoke", "TipbandDesiredVisibility")))
                    )

                    if ($isValidTarget) {
                        $ovrKey = $null
                        try {
                            $ovrKey = $UserRoot.OpenSubKey($subKey, $true)
                            if ($null -ne $ovrKey) {
                                $entryRestored = $false
                                if ($hadValue -ne 0) {
                                    if ($valType -eq 1) {
                                        $ovrKey.SetValue($valName, $origStrData, [Microsoft.Win32.RegistryValueKind]::String)
                                    } else {
                                        $ovrKey.SetValue($valName, $origData, [Microsoft.Win32.RegistryValueKind]::DWord)
                                    }
                                    $entryRestored = $true
                                } else {
                                    if (@($ovrKey.GetValueNames()) -contains $valName) {
                                        $ovrKey.DeleteValue($valName, $false)
                                        $entryRestored = $true
                                    }
                                }
                                if ($entryRestored) {
                                    $anyRestored = $true
                                    if ($isTkEntry) { $anyTkRestored = $true }
                                    if ($valName -match "^(?i)NoTsf3Override") { $anyTsfRestored = $true }
                                }
                            }
                        } finally {
                            if ($null -ne $ovrKey) { $ovrKey.Dispose() }
                        }
                        if ($hadSubKey -eq 0) {
                            if ($subKey -ieq "Software\Microsoft\Input\TSF\Tsf3Override") {
                                $tsfRootHadNoSubKey = $true
                            }
                            if (-not ($subkeysToPrune | Where-Object { $_ -ieq $subKey })) {
                                [void]$subkeysToPrune.Add($subKey)
                            }
                        }
                        if (-not [string]::IsNullOrWhiteSpace($tipClsid)) {
                            [void]$touchedClsids.Add($tipClsid)
                        }
                    }
                }
            } catch {
            } finally {
                if ($null -ne $entryKey) { $entryKey.Dispose() }
            }
            try { $compatKey.DeleteSubKeyTree($id, $false) } catch {}
        }
    } catch {
    } finally {
        if ($null -ne $compatKey) { $compatKey.Dispose() }
    }

    foreach ($prunePath in @($subkeysToPrune | Sort-Object Length -Descending)) {
        $pKey = $null
        $canDelete = $false
        try {
            $pKey = $UserRoot.OpenSubKey($prunePath, $false)
            if ($null -ne $pKey -and $pKey.SubKeyCount -eq 0 -and $pKey.ValueCount -eq 0) {
                $canDelete = $true
            }
        } catch {
        } finally {
            if ($null -ne $pKey) { $pKey.Dispose() }
        }
        if ($canDelete) {
            try { $UserRoot.DeleteSubKey($prunePath, $false) } catch {}
        }
    }

    try { $UserRoot.DeleteSubKeyTree("Software\LiteShell\ImeCompat", $false) } catch {}
    $lsKey = $null
    $canDeleteLs = $false
    try {
        $lsKey = $UserRoot.OpenSubKey("Software\LiteShell", $false)
        if ($null -ne $lsKey -and $lsKey.SubKeyCount -eq 0 -and $lsKey.ValueCount -eq 0) {
            $canDeleteLs = $true
        }
    } catch {
    } finally {
        if ($null -ne $lsKey) { $lsKey.Dispose() }
    }
    if ($canDeleteLs) {
        try { $UserRoot.DeleteSubKey("Software\LiteShell", $false) } catch {}
    }

    if ($anyTsfRestored) {
        foreach ($notifyPath in @("Software\Microsoft\Input\TSF\Tsf3Override") + @($touchedClsids | ForEach-Object { "Software\Microsoft\CTF\TIP\$_" })) {
            $nKey = $null
            try {
                $nKey = $UserRoot.OpenSubKey($notifyPath, $true)
                if ($null -ne $nKey) {
                    $curDummy = [int]$nKey.GetValue("DummyValue", 0)
                    $nextDummy = if ($curDummy -eq 0) { 1 } else { 0 }
                    $nKey.SetValue("DummyValue", $nextDummy, [Microsoft.Win32.RegistryValueKind]::DWord)
                }
            } catch {
            } finally {
                if ($null -ne $nKey) { $nKey.Dispose() }
            }
        }
        if ($tsfRootHadNoSubKey) {
            $tKey = $null
            $canDelTsf = $false
            try {
                $tKey = $UserRoot.OpenSubKey("Software\Microsoft\Input\TSF\Tsf3Override", $true)
                if ($null -ne $tKey) {
                    try { $tKey.DeleteValue("DummyValue", $false) } catch {}
                    if ($tKey.SubKeyCount -eq 0 -and $tKey.ValueCount -eq 0) {
                        $canDelTsf = $true
                    }
                }
            } catch {
            } finally {
                if ($null -ne $tKey) { $tKey.Dispose() }
            }
            if ($canDelTsf) {
                try { $UserRoot.DeleteSubKey("Software\Microsoft\Input\TSF\Tsf3Override", $false) } catch {}
            }
        }
    }

    if ($anyTkRestored) {
        Get-Process -Name "TabTip", "TabTip32" -ErrorAction SilentlyContinue | Stop-Process -Force -ErrorAction SilentlyContinue
    }

    if ($anyRestored) {
        Write-Host "[Uninstall] Restored Win11 Microsoft IME / Touch Keyboard settings in $HiveLabel." -ForegroundColor Green
    }

    return $anyRestored
}

function Clear-LiteShellUserHiveFull {
    param(
        [Microsoft.Win32.RegistryKey]$UserRoot,
        [string]$HiveLabel,
        [ref]$AnyAssocChanged
    )
    if ($null -eq $UserRoot) {
        return
    }

    # 1. Winlogon\Shell and Policies\System\Shell
    Clear-UserShellOverridesFromRoot -UserRoot $UserRoot -HiveLabel $HiveLabel

    # 2. Run / RunOnce values referencing LiteShell
    foreach ($runSub in @(
        "Software\Microsoft\Windows\CurrentVersion\Run",
        "Software\Microsoft\Windows\CurrentVersion\RunOnce"
    )) {
        $runKey = $null
        try {
            $runKey = $UserRoot.OpenSubKey($runSub, $true)
            if ($null -ne $runKey) {
                foreach ($vName in @($runKey.GetValueNames())) {
                    $vData = [string]$runKey.GetValue($vName, "")
                    if (($vName -match "(?i)liteshell") -or ($vData -match "(?i)liteshell")) {
                        $runKey.DeleteValue($vName, $false)
                        Write-Host "[Uninstall] Removed startup value '$vName' from '$HiveLabel\$runSub'." -ForegroundColor Green
                    }
                }
            }
        } catch {
        } finally {
            if ($null -ne $runKey) { $runKey.Dispose() }
        }
    }

    # 2b. Per-user ARP Uninstall entry (if installed in non-elevated user directory)
    try {
        $uArp = $UserRoot.OpenSubKey("Software\Microsoft\Windows\CurrentVersion\Uninstall\LiteShell", $false)
        if ($null -ne $uArp) {
            $uArp.Dispose()
            $UserRoot.DeleteSubKeyTree("Software\Microsoft\Windows\CurrentVersion\Uninstall\LiteShell", $false)
            Write-Host "[Uninstall] Removed '$HiveLabel\Software\Microsoft\Windows\CurrentVersion\Uninstall\LiteShell'." -ForegroundColor Green
        }
    } catch {}

    # 3. Directory\shell & Drive\shell verbs
    Clear-LiteShellDirectoryAndDriveVerbs -UserRoot $UserRoot -HiveLabel $HiveLabel -AnyAssocChanged $AnyAssocChanged

    # 4. Software\Classes\LiteShell.Assoc.* & Software\Classes\.* extension references
    $classesKey = $null
    try {
        $classesKey = $UserRoot.OpenSubKey("Software\Classes", $true)
        if ($null -ne $classesKey) {
            foreach ($subName in @($classesKey.GetSubKeyNames())) {
                if ($subName -match "^(?i)LiteShell\.Assoc\.") {
                    try {
                        $classesKey.DeleteSubKeyTree($subName, $false)
                        $AnyAssocChanged.Value = $true
                        Write-Host "[Uninstall] Removed ProgId '$HiveLabel\Software\Classes\$subName'." -ForegroundColor Green
                    } catch {
                    }
                } elseif ($subName.StartsWith(".")) {
                    $extKey = $null
                    try {
                        $extKey = $classesKey.OpenSubKey($subName, $true)
                        if ($null -ne $extKey) {
                            $extDef = $extKey.GetValue("", $null)
                            if ($null -ne $extDef -and ([string]$extDef -match "^(?i)LiteShell\.Assoc\.")) {
                                $extKey.SetValue("", "", [Microsoft.Win32.RegistryValueKind]::String)
                                $AnyAssocChanged.Value = $true
                            }
                            $owpKey = $null
                            try {
                                $owpKey = $extKey.OpenSubKey("OpenWithProgids", $true)
                                if ($null -ne $owpKey) {
                                    foreach ($owpVal in @($owpKey.GetValueNames())) {
                                        if ($owpVal -match "^(?i)LiteShell\.Assoc\.") {
                                            $owpKey.DeleteValue($owpVal, $false)
                                            $AnyAssocChanged.Value = $true
                                        }
                                    }
                                }
                            } finally {
                                if ($null -ne $owpKey) { $owpKey.Dispose() }
                            }
                        }
                    } catch {
                    } finally {
                        if ($null -ne $extKey) { $extKey.Dispose() }
                    }
                }
            }
        }
    } catch {
    } finally {
        if ($null -ne $classesKey) { $classesKey.Dispose() }
    }

    # 4b. Restore Win11 Microsoft IME settings if managed by LiteShell BEFORE deleting Software\LiteShell*
    [void](Restore-LiteShellManagedImeFromRoot -UserRoot $UserRoot -HiveLabel $HiveLabel)

    # 5. Software\LiteShell* (LiteShell, VolatileSession, FileAssociations, etc.)
    $swKey = $null
    try {
        $swKey = $UserRoot.OpenSubKey("Software", $true)
        if ($null -ne $swKey) {
            foreach ($swChild in @($swKey.GetSubKeyNames())) {
                if ($swChild -match "^(?i)LiteShell") {
                    try {
                        $swKey.DeleteSubKeyTree($swChild, $false)
                        Write-Host "[Uninstall] Removed registry key '$HiveLabel\Software\$swChild'." -ForegroundColor Green
                    } catch {
                    }
                }
            }
        }
    } catch {
    } finally {
        if ($null -ne $swKey) { $swKey.Dispose() }
    }
}

function Remove-ShellProgramsPathChain {
    param(
        [Microsoft.Win32.RegistryKey]$ShellProgramsKey,
        [string]$RelativePath
    )
    if ($null -eq $ShellProgramsKey -or [string]::IsNullOrWhiteSpace($RelativePath)) {
        return
    }

    $segments = @($RelativePath -split '[\\/]+' | Where-Object { -not [string]::IsNullOrEmpty($_) })
    if ($segments.Count -eq 0) {
        return
    }

    if ($segments[0] -in @("RdpInit.exe", "RdpShell.exe", "ShellAppRuntime.exe")) {
        return
    }

    # Verify target leaf exists and looks LiteShell-related before deleting
    $fullRel = $segments -join "\"
    $leafKey = $null
    $shouldDeleteLeaf = $false
    try {
        $leafKey = $ShellProgramsKey.OpenSubKey($fullRel, $false)
        if ($null -ne $leafKey) {
            $leafName = $segments[$segments.Count - 1]
            $markerVal = $leafKey.GetValue("LiteShellManaged", $null)
            if (($leafName -match "(?i)liteshell") -or ($null -ne $markerVal -and ([int]$markerVal -eq 1))) {
                $shouldDeleteLeaf = $true
            }
        }
    } catch {
    } finally {
        if ($null -ne $leafKey) { $leafKey.Dispose() }
    }

    if (-not $shouldDeleteLeaf) {
        return
    }

    try {
        $ShellProgramsKey.DeleteSubKeyTree($fullRel, $false)
    } catch {
        return
    }

    # Prune empty intermediate ancestor keys upward (only while SubKeyCount == 0 and ValueCount == 0)
    for ($idx = $segments.Count - 2; $idx -ge 0; $idx--) {
        $ancestorRel = ($segments[0..$idx]) -join "\"
        $ancKey = $null
        $isEmpty = $false
        try {
            $ancKey = $ShellProgramsKey.OpenSubKey($ancestorRel, $false)
            if ($null -ne $ancKey) {
                $isEmpty = ($ancKey.SubKeyCount -eq 0) -and ($ancKey.ValueCount -eq 0)
            }
        } catch {
        } finally {
            if ($null -ne $ancKey) { $ancKey.Dispose() }
        }

        if ($isEmpty) {
            try {
                $ShellProgramsKey.DeleteSubKey($ancestorRel, $false)
            } catch {
                break
            }
        } else {
            break
        }
    }
}

function Remove-ManagedShellProgramsRecursive {
    param(
        [Microsoft.Win32.RegistryKey]$ParentKey,
        [string]$SubKeyName,
        [int]$Depth = 0
    )
    if ($null -eq $ParentKey -or [string]::IsNullOrEmpty($SubKeyName) -or ($Depth -gt 16)) {
        return $false
    }
    if (($Depth -eq 0) -and ($SubKeyName -in @("RdpInit.exe", "RdpShell.exe", "ShellAppRuntime.exe"))) {
        return $false
    }

    $childKey = $null
    try {
        $childKey = $ParentKey.OpenSubKey($SubKeyName, $true)
        if ($null -eq $childKey) {
            return $false
        }

        $grandChildren = @($childKey.GetSubKeyNames())
        $prunedAny = $false
        foreach ($gc in $grandChildren) {
            if (Remove-ManagedShellProgramsRecursive -ParentKey $childKey -SubKeyName $gc -Depth ($Depth + 1)) {
                $prunedAny = $true
            }
        }

        $markerVal = $childKey.GetValue("LiteShellManaged", $null)
        $hasManagedMarker = ($null -ne $markerVal) -and ([int]$markerVal -eq 1)
        $nameIsLiteShell = ($SubKeyName -match "(?i)liteshell")
        $remSubKeys = $childKey.SubKeyCount
        $remValues = $childKey.ValueCount

        $childKey.Dispose()
        $childKey = $null

        if (($remSubKeys -eq 0) -and ($hasManagedMarker -or $nameIsLiteShell -or ($prunedAny -and ($remValues -eq 0)))) {
            $ParentKey.DeleteSubKey($SubKeyName, $false)
            return $true
        }
    } catch {
    } finally {
        if ($null -ne $childKey) { $childKey.Dispose() }
    }
    return $false
}

function Clear-MachineShellPrograms {
    param(
        [string]$TargetDeployDir
    )
    $hklm64 = $null
    $progKey = $null
    try {
        $hklm64 = [Microsoft.Win32.RegistryKey]::OpenBaseKey(
            [Microsoft.Win32.RegistryHive]::LocalMachine,
            [Microsoft.Win32.RegistryView]::Registry64)
        $progKey = $hklm64.OpenSubKey("SOFTWARE\Microsoft\Windows NT\CurrentVersion\Winlogon\ShellPrograms", $true)
        if ($null -eq $progKey) {
            return
        }

        $candidateDirs = New-Object System.Collections.Generic.List[string]
        if (-not [string]::IsNullOrWhiteSpace($TargetDeployDir)) {
            [void]$candidateDirs.Add($TargetDeployDir)
        }
        $defaultPfDeploy = Normalize-FullPath -PathValue (Join-Path (Get-ProgramFiles64Path) "LiteShell")
        if (-not [string]::IsNullOrWhiteSpace($defaultPfDeploy)) {
            [void]$candidateDirs.Add($defaultPfDeploy)
        }

        $relChains = New-Object System.Collections.Generic.List[string]
        [void]$relChains.Add("LiteShell.Watchdog.exe")
        [void]$relChains.Add('"LiteShell.Watchdog.exe"')
        foreach ($dir in $candidateDirs) {
            $wdFull = Join-Path $dir "LiteShell.Watchdog.exe"
            [void]$relChains.Add($wdFull)
            [void]$relChains.Add(('"' + $wdFull + '"'))
        }

        foreach ($chain in $relChains) {
            Remove-ShellProgramsPathChain -ShellProgramsKey $progKey -RelativePath $chain
        }

        # Also prune any other custom path trees carrying LiteShell.Watchdog.exe or LiteShellManaged = 1
        foreach ($topSub in @($progKey.GetSubKeyNames())) {
            [void](Remove-ManagedShellProgramsRecursive -ParentKey $progKey -SubKeyName $topSub -Depth 0)
        }
    } catch {
    } finally {
        if ($null -ne $progKey) { $progKey.Dispose() }
        if ($null -ne $hklm64) { $hklm64.Dispose() }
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

function Remove-LiteShellCertificates {
    $certSubject = "CN=LiteShell Local UIAccess Root"
    foreach ($location in @(
        [System.Security.Cryptography.X509Certificates.StoreLocation]::LocalMachine,
        [System.Security.Cryptography.X509Certificates.StoreLocation]::CurrentUser
    )) {
        $locName = $location.ToString()
        foreach ($storeName in @("My", "Root", "TrustedPublisher")) {
            $store = $null
            try {
                $store = New-Object System.Security.Cryptography.X509Certificates.X509Store($storeName, $location)
                $store.Open([System.Security.Cryptography.X509Certificates.OpenFlags]::ReadWrite)
                $toRemove = @($store.Certificates | Where-Object { $_.Subject -eq $certSubject })
                foreach ($cert in $toRemove) {
                    [void](Remove-CertificatePrivateKeyMaterial -Certificate $cert)
                    $store.Remove($cert)
                    Write-Host "[Uninstall] Removed UIAccess certificate ($($cert.Thumbprint)) from $locName\$storeName." -ForegroundColor Green
                }
            } catch {
                $psStorePath = "Cert:\$locName\$storeName"
                if (Test-Path -LiteralPath $psStorePath) {
                    Get-ChildItem -LiteralPath $psStorePath -ErrorAction SilentlyContinue |
                        Where-Object { $_.Subject -eq $certSubject } |
                        ForEach-Object {
                            [void](Remove-CertificatePrivateKeyMaterial -Certificate $_)
                            Remove-Item -LiteralPath $_.PSPath -Force -ErrorAction SilentlyContinue
                        }
                }
            } finally {
                if ($null -ne $store) {
                    try { $store.Close() } catch {}
                }
            }
        }
    }
}

function Test-IsExplorerPidInSession {
    param(
        [uint32]$ProcessId,
        [int]$SessionId
    )
    if ($ProcessId -eq 0) {
        return $false
    }
    $proc = Get-Process -Id ([int]$ProcessId) -ErrorAction SilentlyContinue
    if ($null -eq $proc) {
        return $false
    }
    return ($proc.Name -ieq "explorer") -and ($proc.SessionId -eq $SessionId)
}

function Test-HasHealthyExplorerTaskbar {
    param(
        [int]$SessionId
    )
    $trayWindows = [LiteShellUninstallWin32]::FindAllWindowsByClass("Shell_TrayWnd")
    foreach ($hwnd in $trayWindows) {
        if ($hwnd -eq [IntPtr]::Zero) {
            continue
        }
        [uint32]$trayPid = 0
        [void][LiteShellUninstallWin32]::GetWindowThreadProcessId($hwnd, [ref]$trayPid)
        if (Test-IsExplorerPidInSession -ProcessId $trayPid -SessionId $SessionId) {
            return $true
        }
    }
    return $false
}

function Test-FileUnlocked {
    param(
        [string]$FilePath
    )
    if ([string]::IsNullOrWhiteSpace($FilePath) -or -not (Test-Path -LiteralPath $FilePath)) {
        return $true
    }
    $fs = $null
    try {
        $fs = [System.IO.File]::Open(
            $FilePath,
            [System.IO.FileMode]::Open,
            [System.IO.FileAccess]::ReadWrite,
            [System.IO.FileShare]::None)
        return $true
    } catch {
        return $false
    } finally {
        if ($null -ne $fs) {
            $fs.Dispose()
        }
    }
}

function Start-ExplorerForInteractiveUser {
    param(
        [int]$SessionId,
        [string]$InteractiveAccount,
        [string]$InteractiveSid,
        [bool]$PreferTokenFirst = $false
    )

    $explorerPath = Join-Path $sysRoot "explorer.exe"
    if (-not (Test-IsAdministrator)) {
        Start-Process -FilePath $explorerPath -WorkingDirectory $sysRoot | Out-Null
        return
    }

    if ($PreferTokenFirst) {
        if ([LiteShellUninstallWin32]::StartMediumIlViaUserToken($explorerPath, "", $sysRoot, $SessionId, $InteractiveSid)) {
            $tokDeadline = (Get-Date).AddMilliseconds(1500)
            while ((Get-Date) -lt $tokDeadline) {
                $foundTok = @(Get-Process -Name "explorer" -ErrorAction SilentlyContinue |
                    Where-Object { $_.SessionId -eq $SessionId })
                if ($foundTok.Count -gt 0) {
                    return
                }
                Start-Sleep -Milliseconds 100
            }
        }
    }

    # 1. Transient Scheduled Task with -UserId $InteractiveAccount -LogonType Interactive -RunLevel Limited
    $tickId = [uint32]([Environment]::TickCount -band 0x7FFFFFFF)
    $taskName = "LiteShell_RestoreExplorer_${PID}_${tickId}"
    $effectiveUser = if (-not [string]::IsNullOrWhiteSpace($InteractiveAccount)) {
        $InteractiveAccount
    } else {
        $env:USERNAME
    }

    $registeredCmdletTask = $false
    $startedExplorerViaTask = $false
    try {
        $action = New-ScheduledTaskAction -Execute $explorerPath -WorkingDirectory $sysRoot
        $principal = New-ScheduledTaskPrincipal -UserId $effectiveUser -LogonType Interactive -RunLevel Limited
        # Priority 4 = NORMAL_PRIORITY_CLASS + IoPriorityNormal + MEMORY_PRIORITY_NORMAL (avoid default Priority 7).
        $settings = New-ScheduledTaskSettingsSet -AllowStartIfOnBatteries -DontStopIfGoingOnBatteries -ExecutionTimeLimit ([TimeSpan]::Zero) -Priority 4
        Register-ScheduledTask -TaskName $taskName -Action $action -Principal $principal -Settings $settings -Force -ErrorAction Stop | Out-Null
        $registeredCmdletTask = $true
        Start-ScheduledTask -TaskName $taskName -ErrorAction Stop

        $deadline = (Get-Date).AddMilliseconds(1800)
        while ((Get-Date) -lt $deadline) {
            $found = @(Get-Process -Name "explorer" -ErrorAction SilentlyContinue |
                Where-Object { $_.SessionId -eq $SessionId })
            if ($found.Count -gt 0) {
                $startedExplorerViaTask = $true
                break
            }
            Start-Sleep -Milliseconds 100
        }
    } catch {
    } finally {
        if ($registeredCmdletTask) {
            try {
                Unregister-ScheduledTask -TaskName $taskName -Confirm:$false -ErrorAction SilentlyContinue
            } catch {
            }
        }
    }

    if ($startedExplorerViaTask) {
        return
    }

    # 2. Fallback: Medium-IL primary token duplication from sihost.exe / taskhostw.exe
    if ([LiteShellUninstallWin32]::StartMediumIlViaUserToken($explorerPath, "", $sysRoot, $SessionId, $InteractiveSid)) {
        $tokDeadline2 = (Get-Date).AddMilliseconds(1800)
        while ((Get-Date) -lt $tokDeadline2) {
            $foundTok2 = @(Get-Process -Name "explorer" -ErrorAction SilentlyContinue |
                Where-Object { $_.SessionId -eq $SessionId })
            if ($foundTok2.Count -gt 0) {
                return
            }
            Start-Sleep -Milliseconds 100
        }
    }

    # 3. Fallback: Schedule.Service COM
    $rootFolder = $null
    $comTaskCreated = $false
    try {
        $service = New-Object -ComObject "Schedule.Service"
        $service.Connect()
        $rootFolder = $service.GetFolder("\")
        $taskDef = $service.NewTask(0)

        $taskDef.Settings.Enabled = $true
        $taskDef.Settings.AllowDemandStart = $true
        $taskDef.Settings.StartWhenAvailable = $false
        $taskDef.Settings.DisallowStartIfOnBatteries = $false
        $taskDef.Settings.StopIfGoingOnBatteries = $false
        $taskDef.Settings.ExecutionTimeLimit = "PT0S"
        $taskDef.Settings.Priority = 4

        $taskDef.Principal.UserId = $effectiveUser
        $taskDef.Principal.LogonType = 3 # TASK_LOGON_INTERACTIVE_TOKEN
        $taskDef.Principal.RunLevel = 0  # TASK_RUNLEVEL_LUA

        $comAction = $taskDef.Actions.Create(0)
        $comAction.Path = $explorerPath
        $comAction.WorkingDirectory = $sysRoot

        $registeredCom = $rootFolder.RegisterTaskDefinition($taskName, $taskDef, 6, $effectiveUser, $null, 3)
        $comTaskCreated = $true
        [void]$registeredCom.Run($null)

        $comDeadline = (Get-Date).AddMilliseconds(1800)
        while ((Get-Date) -lt $comDeadline) {
            $foundCom = @(Get-Process -Name "explorer" -ErrorAction SilentlyContinue |
                Where-Object { $_.SessionId -eq $SessionId })
            if ($foundCom.Count -gt 0) {
                break
            }
            Start-Sleep -Milliseconds 100
        }
    } catch {
        Start-Process -FilePath $explorerPath -WorkingDirectory $sysRoot -ErrorAction SilentlyContinue | Out-Null
    } finally {
        if ($comTaskCreated -and ($null -ne $rootFolder)) {
            try {
                $rootFolder.DeleteTask($taskName, 0)
            } catch {
            }
        }
    }
}

function Clear-ReadOnlyAttributesRecursively {
    param(
        [string]$PathToClear
    )
    if ([string]::IsNullOrWhiteSpace($PathToClear) -or -not (Test-Path -LiteralPath $PathToClear)) {
        return
    }
    try {
        $rootItem = Get-Item -LiteralPath $PathToClear -Force -ErrorAction SilentlyContinue
        if ($null -ne $rootItem -and (($rootItem.Attributes -band [System.IO.FileAttributes]::ReadOnly) -ne 0)) {
            $rootItem.Attributes = $rootItem.Attributes -band (-bnot [System.IO.FileAttributes]::ReadOnly)
        }
        Get-ChildItem -LiteralPath $PathToClear -Recurse -Force -ErrorAction SilentlyContinue | ForEach-Object {
            if (($_.Attributes -band [System.IO.FileAttributes]::ReadOnly) -ne 0) {
                try {
                    $_.Attributes = $_.Attributes -band (-bnot [System.IO.FileAttributes]::ReadOnly)
                } catch {
                }
            }
        }
    } catch {
    }
}

function Remove-DeployDirectorySafely {
    param(
        [string]$TargetDir,
        [bool]$PreserveConfig,
        [bool]$InitialHadInstallMarkers,
        [string[]]$ExtraProtectedPaths = @()
    )

    $fullDeploy = Normalize-FullPath -PathValue $TargetDir
    if ([string]::IsNullOrWhiteSpace($fullDeploy)) {
        return
    }
    if (-not (Test-Path -LiteralPath $fullDeploy)) {
        return
    }

    $pathRoot = [System.IO.Path]::GetPathRoot($fullDeploy)
    if (-not [string]::IsNullOrWhiteSpace($pathRoot) -and ($fullDeploy -ieq $pathRoot)) {
        Write-Warning "[Uninstall] Refusing to delete filesystem root '$fullDeploy'."
        return
    }

    $protectedDirs = New-Object System.Collections.Generic.HashSet[string]([System.StringComparer]::OrdinalIgnoreCase)
    foreach ($rawProt in @(
        $env:SystemRoot,
        (Join-Path $sysRoot "System32"),
        $env:ProgramFiles,
        ${env:ProgramFiles(x86)},
        $env:ProgramW6432,
        $env:USERPROFILE,
        $env:PUBLIC,
        ([System.IO.Path]::GetTempPath())
    ) + $ExtraProtectedPaths) {
        $normProt = Normalize-FullPath -PathValue $rawProt
        if (-not [string]::IsNullOrWhiteSpace($normProt)) {
            [void]$protectedDirs.Add($normProt)
        }
    }

    if ($protectedDirs.Contains($fullDeploy)) {
        Write-Warning "[Uninstall] Refusing to delete protected system/user directory '$fullDeploy'."
        return
    }

    if ((Test-Path -LiteralPath (Join-Path $fullDeploy "CMakeLists.txt")) -or
        (Test-Path -LiteralPath (Join-Path $fullDeploy ".git")) -or
        (Test-IsSourceWorkspaceDirectory -CandidatePath $fullDeploy)) {
        Write-Warning "[Uninstall] Refusing to delete source workspace directory '$fullDeploy'."
        return
    }

    $leafName = Split-Path -Leaf $fullDeploy
    $looksLikeLiteShellDir = $InitialHadInstallMarkers -or
        ($leafName -ieq "LiteShell") -or
        (Test-Path -LiteralPath (Join-Path $fullDeploy "LiteShell.Host.exe")) -or
        (Test-Path -LiteralPath (Join-Path $fullDeploy "LiteShell.Watchdog.exe")) -or
        (Test-Path -LiteralPath (Join-Path $fullDeploy "Uninstall.ps1"))

    if (-not $looksLikeLiteShellDir) {
        Write-Warning "[Uninstall] Skipping '$fullDeploy' because it does not appear to be a LiteShell installation directory."
        return
    }

    $portableFlagPath = Join-Path $fullDeploy "portable.flag"
    $portableConfigPath = Join-Path $fullDeploy "config"
    if ($PreserveConfig -and (Test-Path -LiteralPath $portableFlagPath) -and (Test-Path -LiteralPath $portableConfigPath)) {
        Get-ChildItem -LiteralPath $fullDeploy -Force -ErrorAction SilentlyContinue | ForEach-Object {
            if (($_.Name -ine "portable.flag") -and ($_.Name -ine "config")) {
                Clear-ReadOnlyAttributesRecursively -PathToClear $_.FullName
                Remove-Item -LiteralPath $_.FullName -Recurse -Force -ErrorAction SilentlyContinue
            }
        }
        Write-Host "[Uninstall] Preserved portable configuration in '$portableConfigPath' (-KeepUserConfig)." -ForegroundColor Cyan
        return
    }

    # Remove all files and subdirectories inside $DeployDir first
    Clear-ReadOnlyAttributesRecursively -PathToClear $fullDeploy
    Get-ChildItem -LiteralPath $fullDeploy -Force -ErrorAction SilentlyContinue | ForEach-Object {
        Remove-Item -LiteralPath $_.FullName -Recurse -Force -ErrorAction SilentlyContinue
    }

    # Retry deleting $DeployDir itself up to 10 attempts x 250ms
    for ($attempt = 1; $attempt -le 10; $attempt++) {
        if (-not (Test-Path -LiteralPath $fullDeploy)) {
            break
        }
        Remove-Item -LiteralPath $fullDeploy -Recurse -Force -ErrorAction SilentlyContinue
        if (-not (Test-Path -LiteralPath $fullDeploy)) {
            break
        }
        Start-Sleep -Milliseconds 250
    }

    if (Test-Path -LiteralPath $fullDeploy) {
        $cmdExe = Join-Path $sysRoot "System32\cmd.exe"
        $delayedCmd = "for /L %i in (1,1,15) do @(timeout /t 1 /nobreak >nul & rmdir /s /q `"$fullDeploy`" 2>nul & if not exist `"$fullDeploy`" exit /b 0)"
        Start-Process -FilePath $cmdExe -ArgumentList "/d /c $delayedCmd" -WorkingDirectory $sysRoot -WindowStyle Hidden -ErrorAction SilentlyContinue | Out-Null
        Write-Host "[Uninstall] Note: All program files were removed; the empty directory '$fullDeploy' will be removed once any open terminal inside it closes." -ForegroundColor Yellow
    } else {
        Write-Host "[Uninstall] Removed deployment directory '$fullDeploy'." -ForegroundColor Green
    }
}

# -----------------------------------------------------------------------------
# Main Elevated Execution Block (Wrapped with Self-Cleanup for Temp Helper)
# -----------------------------------------------------------------------------
$isTempRelocatedScript = $RelocatedElevated -and
    (-not [string]::IsNullOrWhiteSpace($PSCommandPath)) -and
    (Test-IsSubPathOrEqual -ChildPath $PSCommandPath -ParentPath $tempRootPath) -and
    (-not (Test-IsSourceWorkspaceDirectory -CandidatePath $PSScriptRoot))

try {
    Write-Host "[Uninstall] Starting LiteShell uninstallation and native Windows Explorer restoration..." -ForegroundColor Cyan

    $selfSessionId = (Get-Process -Id $PID).SessionId
    $targetSessionId = $selfSessionId
    if ($targetSessionId -eq 0) {
        $consoleSess = [LiteShellUninstallWin32]::WTSGetActiveConsoleSessionId()
        if ($consoleSess -ne 0xFFFFFFFF) {
            $targetSessionId = [int]$consoleSess
        }
    }

    $interactiveInfo = Resolve-InteractiveSessionAccount -SessionId $targetSessionId -FallbackUser $CallerUser -FallbackSid $CallerSid
    $interactiveUser = [string]$interactiveInfo.UserName
    $interactiveSid = [string]$interactiveInfo.UserSid

    $deployDirHadMarkers = (-not [string]::IsNullOrWhiteSpace($DeployDir)) -and (Test-Path -LiteralPath $DeployDir) -and (
        ((Split-Path -Leaf $DeployDir) -ieq "LiteShell") -or
        (Test-Path -LiteralPath (Join-Path $DeployDir "LiteShell.Host.exe")) -or
        (Test-Path -LiteralPath (Join-Path $DeployDir "LiteShell.Watchdog.exe")) -or
        (Test-Path -LiteralPath (Join-Path $DeployDir "Uninstall.ps1"))
    )

    $taskkillExe = Join-Path $sysRoot "System32\taskkill.exe"
    $watchdogExe = if (-not [string]::IsNullOrWhiteSpace($DeployDir)) { Join-Path $DeployDir "LiteShell.Watchdog.exe" } else { "" }
    $hostExe = if (-not [string]::IsNullOrWhiteSpace($DeployDir)) { Join-Path $DeployDir "LiteShell.Host.exe" } else { "" }
    $anyAssocChanged = $false

    # =========================================================================
    # Step 1: Clear Shell Overrides BEFORE Starting Explorer
    # (If HKEY_USERS\<InteractiveSid>\...\Winlogon\Shell still points to
    #  LiteShell when explorer.exe starts, Explorer opens a folder window
    #  instead of creating Shell_TrayWnd.)
    # =========================================================================
    $hklm64 = $null
    try {
        $hklm64 = [Microsoft.Win32.RegistryKey]::OpenBaseKey(
            [Microsoft.Win32.RegistryHive]::LocalMachine,
            [Microsoft.Win32.RegistryView]::Registry64)

        $lmWinlogon = $hklm64.OpenSubKey("SOFTWARE\Microsoft\Windows NT\CurrentVersion\Winlogon", $true)
        if ($null -ne $lmWinlogon) {
            try {
                $lmWinlogon.SetValue("Shell", "explorer.exe", [Microsoft.Win32.RegistryValueKind]::String)
                $lmWinlogon.SetValue("AutoRestartShell", [int]1, [Microsoft.Win32.RegistryValueKind]::DWord)
                Write-Host "[Uninstall] Restored HKLM Winlogon\Shell = 'explorer.exe' and AutoRestartShell = 1." -ForegroundColor Green
            } finally {
                $lmWinlogon.Dispose()
            }
        }

        $lmPolicies = $hklm64.OpenSubKey("SOFTWARE\Microsoft\Windows\CurrentVersion\Policies\System", $true)
        if ($null -ne $lmPolicies) {
            try {
                $polShell = $lmPolicies.GetValue("Shell", $null)
                if ($null -ne $polShell -and ([string]$polShell -match "(?i)liteshell")) {
                    $lmPolicies.DeleteValue("Shell", $false)
                    Write-Host "[Uninstall] Cleared LiteShell entry from HKLM Policies\System\Shell." -ForegroundColor Green
                }
            } finally {
                $lmPolicies.Dispose()
            }
        }
    } catch {
        Write-Warning "[Uninstall] Failed to update HKLM Winlogon/Policies keys: $($_.Exception.Message)"
    } finally {
        if ($null -ne $hklm64) { $hklm64.Dispose() }
    }

    # Clear HKCU + all loaded HKEY_USERS\S-1-5-21-* shell overrides and Directory/Drive verbs early
    Clear-UserShellOverridesFromRoot -UserRoot ([Microsoft.Win32.Registry]::CurrentUser) -HiveLabel "HKCU"
    Clear-LiteShellDirectoryAndDriveVerbs -UserRoot ([Microsoft.Win32.Registry]::CurrentUser) -HiveLabel "HKCU" -AnyAssocChanged ([ref]$anyAssocChanged)

    $targetSids = Get-TargetUserHiveSids -InteractiveSid $interactiveSid -OriginalCallerSid $CallerSid
    foreach ($sid in $targetSids) {
        $uKey = $null
        try {
            $uKey = [Microsoft.Win32.Registry]::Users.OpenSubKey($sid, $true)
            if ($null -ne $uKey) {
                Clear-UserShellOverridesFromRoot -UserRoot $uKey -HiveLabel "HKU\$sid"
                Clear-LiteShellDirectoryAndDriveVerbs -UserRoot $uKey -HiveLabel "HKU\$sid" -AnyAssocChanged ([ref]$anyAssocChanged)
            }
        } catch {
        } finally {
            if ($null -ne $uKey) { $uKey.Dispose() }
        }
    }

    # =========================================================================
    # Step 2: Stop LiteShell & Restore Monitor Work Areas
    # =========================================================================
    # 2a. Terminate LiteShell.Watchdog first so it cannot respawn Host
    $wdProcs = @(Get-Process -Name "LiteShell.Watchdog" -ErrorAction SilentlyContinue)
    foreach ($wp in $wdProcs) {
        Stop-Process -Id $wp.Id -Force -ErrorAction SilentlyContinue
        if (Test-Path -LiteralPath $taskkillExe) {
            Start-Process -FilePath $taskkillExe -ArgumentList "/F /PID $($wp.Id)" -WorkingDirectory $sysRoot -WindowStyle Hidden -Wait -ErrorAction SilentlyContinue | Out-Null
        }
    }

    # 2b. Send graceful --exit over Named Pipe and wait up to 2.5s
    $hostProcs = @(Get-Process -Name "LiteShell.Host" -ErrorAction SilentlyContinue)
    if ($hostProcs.Count -gt 0) {
        $pipeNames = New-Object System.Collections.Generic.HashSet[string]([System.StringComparer]::OrdinalIgnoreCase)
        [void]$pipeNames.Add("LiteShell_Host_CommandPipe_S$targetSessionId")
        [void]$pipeNames.Add("LiteShell_Host_CommandPipe_S$selfSessionId")
        foreach ($hp in $hostProcs) {
            [void]$pipeNames.Add("LiteShell_Host_CommandPipe_S$($hp.SessionId)")
        }
        [void]$pipeNames.Add("LiteShell_Host_CommandPipe")

        $exitBytes = [System.Text.Encoding]::Unicode.GetBytes("LiteShell.Host.exe --exit`0")
        foreach ($pn in $pipeNames) {
            $pipe = $null
            try {
                $pipe = New-Object System.IO.Pipes.NamedPipeClientStream(".", $pn, [System.IO.Pipes.PipeDirection]::Out)
                $pipe.Connect(150)
                $pipe.Write($exitBytes, 0, $exitBytes.Length)
                $pipe.Flush()
            } catch {
            } finally {
                if ($null -ne $pipe) { $pipe.Dispose() }
            }
        }

        $hostExitDeadline = (Get-Date).AddMilliseconds(2500)
        while ((Get-Date) -lt $hostExitDeadline) {
            $remHosts = @(Get-Process -Name "LiteShell.Host" -ErrorAction SilentlyContinue)
            if ($remHosts.Count -eq 0) {
                break
            }
            Start-Sleep -Milliseconds 80
        }
    }

    # 2c. Invoke Watchdog CLI --restore-explorer --no-launch if present (best-effort)
    if (-not [string]::IsNullOrWhiteSpace($watchdogExe) -and (Test-Path -LiteralPath $watchdogExe)) {
        try {
            [void](Start-Process -FilePath $watchdogExe -ArgumentList "--restore-explorer --no-launch" -WorkingDirectory (Join-Path $sysRoot "System32") -WindowStyle Hidden -Wait -PassThru -ErrorAction SilentlyContinue)
        } catch {
        }
    }

    # 2d. Force-terminate any remaining Watchdog, Host, UIAccess, and Worker processes, and poll up to 3s for lock release
    foreach ($procName in @("LiteShell.Watchdog", "LiteShell.Host", "LiteShell.UIAccess", "LiteShell.Worker")) {
        $remProcs = @(Get-Process -Name $procName -ErrorAction SilentlyContinue)
        foreach ($rp in $remProcs) {
            Stop-Process -Id $rp.Id -Force -ErrorAction SilentlyContinue
            if (Test-Path -LiteralPath $taskkillExe) {
                Start-Process -FilePath $taskkillExe -ArgumentList "/F /PID $($rp.Id)" -WorkingDirectory $sysRoot -WindowStyle Hidden -Wait -ErrorAction SilentlyContinue | Out-Null
            }
        }
    }

    $workerExe = if (-not [string]::IsNullOrWhiteSpace($DeployDir)) { Join-Path $DeployDir "LiteShell.Worker.exe" } else { "" }
    $uiAccessExe = if (-not [string]::IsNullOrWhiteSpace($DeployDir)) { Join-Path $DeployDir "LiteShell.UIAccess.exe" } else { "" }
    $unlockDeadline = (Get-Date).AddMilliseconds(3000)
    while ((Get-Date) -lt $unlockDeadline) {
        $aliveAny = @(Get-Process -Name "LiteShell.Watchdog", "LiteShell.Host", "LiteShell.UIAccess", "LiteShell.Worker" -ErrorAction SilentlyContinue)
        if ($aliveAny.Count -eq 0) {
            $wdUnlocked = Test-FileUnlocked -FilePath $watchdogExe
            $hostUnlocked = Test-FileUnlocked -FilePath $hostExe
            $workerUnlocked = [string]::IsNullOrWhiteSpace($workerExe) -or (-not (Test-Path -LiteralPath $workerExe)) -or (Test-FileUnlocked -FilePath $workerExe)
            $uiAccessUnlocked = [string]::IsNullOrWhiteSpace($uiAccessExe) -or (-not (Test-Path -LiteralPath $uiAccessExe)) -or (Test-FileUnlocked -FilePath $uiAccessExe)
            if ($wdUnlocked -and $hostUnlocked -and $workerUnlocked -and $uiAccessUnlocked) {
                break
            }
        }
        Start-Sleep -Milliseconds 100
    }

    # 2e. Restore Win11 Microsoft IME settings (before Explorer launches so TextInputHost binds cleanly),
    #     restore full monitor work areas, and wait briefly for LiteShell windows to tear down
    $anyImeRestoredEarly = Restore-LiteShellManagedImeFromRoot -UserRoot ([Microsoft.Win32.Registry]::CurrentUser) -HiveLabel "HKCU"
    foreach ($sid in $targetSids) {
        $uImeKey = $null
        try {
            $uImeKey = [Microsoft.Win32.Registry]::Users.OpenSubKey($sid, $true)
            if ($null -ne $uImeKey) {
                if (Restore-LiteShellManagedImeFromRoot -UserRoot $uImeKey -HiveLabel "HKU\$sid") {
                    $anyImeRestoredEarly = $true
                }
            }
        } catch {
        } finally {
            if ($null -ne $uImeKey) { $uImeKey.Dispose() }
        }
    }
    if ($anyImeRestoredEarly) {
        [LiteShellUninstallWin32]::NotifyImeTsf3OverrideChanged()
    }

    [LiteShellUninstallWin32]::RestoreDefaultWorkAreas()

    $teardownDeadline = (Get-Date).AddMilliseconds(2000)
    while ((Get-Date) -lt $teardownDeadline) {
        $lsDesktopHwnd = [LiteShellUninstallWin32]::FindWindowByClass("LiteShell_DesktopHostWnd")
        $lsSecTrayHwnd = [LiteShellUninstallWin32]::FindWindowByClass("LiteShell_SecondaryTrayWnd")

        $trayHwnd = [LiteShellUninstallWin32]::FindWindowByClass("Shell_TrayWnd")
        $trayClear = ($trayHwnd -eq [IntPtr]::Zero)
        if (-not $trayClear) {
            [uint32]$tPid = 0
            [void][LiteShellUninstallWin32]::GetWindowThreadProcessId($trayHwnd, [ref]$tPid)
            $trayClear = Test-IsExplorerPidInSession -ProcessId $tPid -SessionId $targetSessionId
        }

        $shellHwnd = [LiteShellUninstallWin32]::GetShellWindow()
        $shellClear = ($shellHwnd -eq [IntPtr]::Zero)
        if (-not $shellClear) {
            [uint32]$sPid = 0
            [void][LiteShellUninstallWin32]::GetWindowThreadProcessId($shellHwnd, [ref]$sPid)
            $shellClear = Test-IsExplorerPidInSession -ProcessId $sPid -SessionId $targetSessionId
        }

        if (($lsDesktopHwnd -eq [IntPtr]::Zero) -and
            ($lsSecTrayHwnd -eq [IntPtr]::Zero) -and
            $trayClear -and $shellClear) {
            break
        }
        Start-Sleep -Milliseconds 50
    }

    # =========================================================================
    # Step 3: Kill Headless Explorer & Launch Native explorer.exe at Medium IL
    # =========================================================================
    if (-not (Test-HasHealthyExplorerTaskbar -SessionId $targetSessionId)) {
        for ($pass = 1; $pass -le 3; $pass++) {
            $headlessExplorers = @(Get-Process -Name "explorer" -ErrorAction SilentlyContinue |
                Where-Object { $_.SessionId -eq $targetSessionId })
            if ($headlessExplorers.Count -eq 0) {
                break
            }
            if ($pass -eq 1) {
                Write-Host "[Uninstall] Stopping $($headlessExplorers.Count) headless/shell-less explorer.exe instance(s)..." -ForegroundColor Yellow
            }
            foreach ($ep in $headlessExplorers) {
                Stop-Process -Id $ep.Id -Force -ErrorAction SilentlyContinue
                if (Test-Path -LiteralPath $taskkillExe) {
                    Start-Process -FilePath $taskkillExe -ArgumentList "/F /PID $($ep.Id)" -WorkingDirectory $sysRoot -WindowStyle Hidden -Wait -ErrorAction SilentlyContinue | Out-Null
                }
            }
            Start-Sleep -Milliseconds 150
        }

        $drainDeadline = (Get-Date).AddMilliseconds(2000)
        while ((Get-Date) -lt $drainDeadline) {
            $remExp = @(Get-Process -Name "explorer" -ErrorAction SilentlyContinue |
                Where-Object { $_.SessionId -eq $targetSessionId })
            if ($remExp.Count -eq 0) {
                break
            }
            Start-Sleep -Milliseconds 80
        }
    }

    $taskbarRestored = Test-HasHealthyExplorerTaskbar -SessionId $targetSessionId
    if ($taskbarRestored) {
        Write-Host "[Uninstall] Native Windows Explorer taskbar (Shell_TrayWnd) is active." -ForegroundColor Green
    } else {
        for ($attempt = 1; $attempt -le 2 -and (-not $taskbarRestored); $attempt++) {
            if ($attempt -gt 1) {
                Write-Host "[Uninstall] Retrying native Windows Explorer launch (attempt $attempt)..." -ForegroundColor Yellow
                $strayExplorers = @(Get-Process -Name "explorer" -ErrorAction SilentlyContinue |
                    Where-Object { $_.SessionId -eq $targetSessionId })
                foreach ($se in $strayExplorers) {
                    Stop-Process -Id $se.Id -Force -ErrorAction SilentlyContinue
                    if (Test-Path -LiteralPath $taskkillExe) {
                        Start-Process -FilePath $taskkillExe -ArgumentList "/F /PID $($se.Id)" -WorkingDirectory $sysRoot -WindowStyle Hidden -Wait -ErrorAction SilentlyContinue | Out-Null
                    }
                }
                Start-Sleep -Milliseconds 200
            }

            Start-ExplorerForInteractiveUser `
                -SessionId $targetSessionId `
                -InteractiveAccount $interactiveUser `
                -InteractiveSid $interactiveSid `
                -PreferTokenFirst ($attempt -gt 1)

            $waitMs = if ($attempt -eq 1) { 2800 } else { 3200 }
            $trayDeadline = (Get-Date).AddMilliseconds($waitMs)
            while ((Get-Date) -lt $trayDeadline) {
                if (Test-HasHealthyExplorerTaskbar -SessionId $targetSessionId) {
                    $taskbarRestored = $true
                    break
                }
                Start-Sleep -Milliseconds 100
            }
        }

        if ($taskbarRestored) {
            Write-Host "[Uninstall] Native Windows Explorer desktop & taskbar restored." -ForegroundColor Green
        } else {
            Write-Warning "[Uninstall] explorer.exe was launched, but Shell_TrayWnd has not appeared yet."
        }
    }

    # =========================================================================
    # Step 4: Thorough Registry, Certificate, Task, AppData & DeployDir Cleanup
    # =========================================================================

    # 4a. User Hives (HKCU + all loaded HKEY_USERS\S-1-5-21-* hives)
    $cleanedSids = New-Object System.Collections.Generic.HashSet[string]([System.StringComparer]::OrdinalIgnoreCase)
    $curProcessSid = ""
    try {
        $curProcessSid = [Security.Principal.WindowsIdentity]::GetCurrent().User.Value
    } catch {
    }

    Clear-LiteShellUserHiveFull -UserRoot ([Microsoft.Win32.Registry]::CurrentUser) -HiveLabel "HKCU" -AnyAssocChanged ([ref]$anyAssocChanged)
    if (-not [string]::IsNullOrWhiteSpace($curProcessSid)) {
        [void]$cleanedSids.Add($curProcessSid)
    }

    $allUserSids = Get-TargetUserHiveSids -InteractiveSid $interactiveSid -OriginalCallerSid $CallerSid
    foreach ($sid in $allUserSids) {
        if ($cleanedSids.Contains($sid)) {
            continue
        }
        $uHive = $null
        try {
            $uHive = [Microsoft.Win32.Registry]::Users.OpenSubKey($sid, $true)
            if ($null -ne $uHive) {
                Clear-LiteShellUserHiveFull -UserRoot $uHive -HiveLabel "HKU\$sid" -AnyAssocChanged ([ref]$anyAssocChanged)
                [void]$cleanedSids.Add($sid)
            }
        } catch {
        } finally {
            if ($null -ne $uHive) { $uHive.Dispose() }
        }
    }

    # 4b. Machine Hive (HKLM 64-bit + WOW6432Node + ShellPrograms)
    $hklmClean = $null
    try {
        $hklmClean = [Microsoft.Win32.RegistryKey]::OpenBaseKey(
            [Microsoft.Win32.RegistryHive]::LocalMachine,
            [Microsoft.Win32.RegistryView]::Registry64)

        foreach ($lmSub in @("SOFTWARE\LiteShell", "SOFTWARE\WOW6432Node\LiteShell")) {
            $probeKey = $hklmClean.OpenSubKey($lmSub, $false)
            if ($null -ne $probeKey) {
                $probeKey.Dispose()
                $hklmClean.DeleteSubKeyTree($lmSub, $false)
                Write-Host "[Uninstall] Removed 'HKLM:\$lmSub'." -ForegroundColor Green
            }
        }

        foreach ($lmRunSub in @(
            "SOFTWARE\Microsoft\Windows\CurrentVersion\Run",
            "SOFTWARE\Microsoft\Windows\CurrentVersion\RunOnce",
            "SOFTWARE\WOW6432Node\Microsoft\Windows\CurrentVersion\Run",
            "SOFTWARE\WOW6432Node\Microsoft\Windows\CurrentVersion\RunOnce"
        )) {
            $lmRunKey = $hklmClean.OpenSubKey($lmRunSub, $true)
            if ($null -ne $lmRunKey) {
                try {
                    foreach ($vName in @($lmRunKey.GetValueNames())) {
                        $vData = [string]$lmRunKey.GetValue($vName, "")
                        if (($vName -match "(?i)liteshell") -or ($vData -match "(?i)liteshell")) {
                            $lmRunKey.DeleteValue($vName, $false)
                            Write-Host "[Uninstall] Removed startup value '$vName' from 'HKLM:\$lmRunSub'." -ForegroundColor Green
                        }
                    }
                } finally {
                    $lmRunKey.Dispose()
                }
            }
        }
    } catch {
    } finally {
        if ($null -ne $hklmClean) { $hklmClean.Dispose() }
    }

    Clear-MachineShellPrograms -TargetDeployDir $DeployDir

    # 4b-2. Remove ARP Uninstall registration (Windows Settings / Control Panel / Geek Uninstaller)
    foreach ($view in @([Microsoft.Win32.RegistryView]::Registry64, [Microsoft.Win32.RegistryView]::Registry32)) {
        $hklmArp = $null
        try {
            $hklmArp = [Microsoft.Win32.RegistryKey]::OpenBaseKey([Microsoft.Win32.RegistryHive]::LocalMachine, $view)
            $arpSub = $hklmArp.OpenSubKey("SOFTWARE\Microsoft\Windows\CurrentVersion\Uninstall\LiteShell", $false)
            if ($null -ne $arpSub) {
                $arpSub.Dispose()
                $hklmArp.DeleteSubKeyTree("SOFTWARE\Microsoft\Windows\CurrentVersion\Uninstall\LiteShell", $false)
                Write-Host "[Uninstall] Removed HKLM ($view) Uninstall\LiteShell entry." -ForegroundColor Green
            }
        } catch {
        } finally {
            if ($null -ne $hklmArp) { $hklmArp.Dispose() }
        }
    }

    if ($anyAssocChanged) {
        [LiteShellUninstallWin32]::NotifyAssociationsChanged()
    }

    # 4c. Scheduled Tasks
    try {
        $lsTasks = @(Get-ScheduledTask -TaskName "LiteShell*" -ErrorAction SilentlyContinue)
        foreach ($task in $lsTasks) {
            Unregister-ScheduledTask -InputObject $task -Confirm:$false -ErrorAction SilentlyContinue
            Write-Host "[Uninstall] Unregistered scheduled task '$($task.TaskName)'." -ForegroundColor Green
        }
    } catch {
        try {
            $schedSvc = New-Object -ComObject "Schedule.Service"
            $schedSvc.Connect()
            $schedRoot = $schedSvc.GetFolder("\")
            foreach ($t in @($schedRoot.GetTasks(1))) {
                if ($t.Name -like "LiteShell*") {
                    $schedRoot.DeleteTask($t.Name, 0)
                }
            }
        } catch {
        }
    }

    # 4d. UIAccess Self-Signed Certificates
    Remove-LiteShellCertificates

    # 4e. AppData & Temp Cleanup across Caller, Interactive, and Current Profiles
    $roamingRoots = New-Object System.Collections.Generic.HashSet[string]([System.StringComparer]::OrdinalIgnoreCase)
    $localRoots = New-Object System.Collections.Generic.HashSet[string]([System.StringComparer]::OrdinalIgnoreCase)
    $tempRoots = New-Object System.Collections.Generic.HashSet[string]([System.StringComparer]::OrdinalIgnoreCase)
    $profileRoots = New-Object System.Collections.Generic.List[string]

    foreach ($r in @($CallerRoamingAppData, $env:APPDATA)) {
        $nr = Normalize-FullPath -PathValue $r
        if (-not [string]::IsNullOrWhiteSpace($nr)) {
            [void]$roamingRoots.Add($nr)
        }
    }
    foreach ($l in @($CallerLocalAppData, $env:LOCALAPPDATA)) {
        $nl = Normalize-FullPath -PathValue $l
        if (-not [string]::IsNullOrWhiteSpace($nl)) {
            [void]$localRoots.Add($nl)
            $candTemp = Normalize-FullPath -PathValue (Join-Path $nl "Temp")
            if (-not [string]::IsNullOrWhiteSpace($candTemp)) {
                [void]$tempRoots.Add($candTemp)
            }
        }
    }
    foreach ($t in @($tempRootPath, $envTempPath)) {
        if (-not [string]::IsNullOrWhiteSpace($t)) {
            [void]$tempRoots.Add($t)
        }
    }

    foreach ($profSid in @($CallerSid, $interactiveSid)) {
        if ([string]::IsNullOrWhiteSpace($profSid) -or ($profSid -notmatch "^S-1-5-21-[\d-]+$")) {
            continue
        }
        $profRegPath = "HKLM:\SOFTWARE\Microsoft\Windows NT\CurrentVersion\ProfileList\$profSid"
        if (Test-Path -LiteralPath $profRegPath) {
            $profProp = Get-ItemProperty -LiteralPath $profRegPath -Name "ProfileImagePath" -ErrorAction SilentlyContinue
            if ($null -ne $profProp -and -not [string]::IsNullOrWhiteSpace($profProp.ProfileImagePath)) {
                $profDir = Normalize-FullPath -PathValue $profProp.ProfileImagePath
                if (-not [string]::IsNullOrWhiteSpace($profDir)) {
                    [void]$profileRoots.Add($profDir)
                    [void]$roamingRoots.Add((Normalize-FullPath -PathValue (Join-Path $profDir "AppData\Roaming")))
                    [void]$localRoots.Add((Normalize-FullPath -PathValue (Join-Path $profDir "AppData\Local")))
                    [void]$tempRoots.Add((Normalize-FullPath -PathValue (Join-Path $profDir "AppData\Local\Temp")))
                }
            }
        }
    }

    # LocalAppData cleanup (<LocalAppData>\LiteShell and <LocalAppData>\Programs\LiteShell)
    foreach ($localRoot in $localRoots) {
        if ([string]::IsNullOrWhiteSpace($localRoot) -or -not (Test-Path -LiteralPath $localRoot)) {
            continue
        }
        foreach ($relSub in @("LiteShell", "Programs\LiteShell")) {
            $targetLocalSub = Normalize-FullPath -PathValue (Join-Path $localRoot $relSub)
            if ([string]::IsNullOrWhiteSpace($targetLocalSub) -or -not (Test-Path -LiteralPath $targetLocalSub)) {
                continue
            }
            # Defer to Remove-DeployDirectorySafely if $DeployDir points here so portable -KeepUserConfig works
            if ($targetLocalSub -ieq $DeployDir) {
                continue
            }
            if (-not (Test-IsSourceWorkspaceDirectory -CandidatePath $targetLocalSub)) {
                Clear-ReadOnlyAttributesRecursively -PathToClear $targetLocalSub
                Remove-Item -LiteralPath $targetLocalSub -Recurse -Force -ErrorAction SilentlyContinue
                Write-Host "[Uninstall] Removed '$targetLocalSub'." -ForegroundColor Green
            }
        }
    }

    # Temp cleanup (<Temp>\LiteShell_* except $PSCommandPath, and <Temp>\ls_sc_*.lnk)
    $selfScriptNorm = Normalize-FullPath -PathValue $PSCommandPath
    foreach ($tRoot in $tempRoots) {
        if ([string]::IsNullOrWhiteSpace($tRoot) -or -not (Test-Path -LiteralPath $tRoot)) {
            continue
        }
        Get-ChildItem -LiteralPath $tRoot -Filter "LiteShell_*" -Force -ErrorAction SilentlyContinue | ForEach-Object {
            $itemFull = Normalize-FullPath -PathValue $_.FullName
            if (($itemFull -ine $selfScriptNorm) -and (-not (Test-IsSourceWorkspaceDirectory -CandidatePath $itemFull))) {
                Remove-Item -LiteralPath $_.FullName -Recurse -Force -ErrorAction SilentlyContinue
            }
        }
        Get-ChildItem -LiteralPath $tRoot -Filter "ls_sc_*.lnk" -Force -ErrorAction SilentlyContinue | ForEach-Object {
            Remove-Item -LiteralPath $_.FullName -Force -ErrorAction SilentlyContinue
        }
    }

    # RoamingAppData cleanup (<RoamingAppData>\LiteShell, honoring -KeepUserConfig)
    foreach ($roamingRoot in $roamingRoots) {
        if ([string]::IsNullOrWhiteSpace($roamingRoot) -or -not (Test-Path -LiteralPath $roamingRoot)) {
            continue
        }
        $roamingLs = Normalize-FullPath -PathValue (Join-Path $roamingRoot "LiteShell")
        if ([string]::IsNullOrWhiteSpace($roamingLs) -or -not (Test-Path -LiteralPath $roamingLs)) {
            continue
        }
        if (($roamingLs -ieq $DeployDir) -or (Test-IsSourceWorkspaceDirectory -CandidatePath $roamingLs)) {
            continue
        }

        if ($KeepUserConfig) {
            $roamingCfg = Join-Path $roamingLs "config"
            Get-ChildItem -LiteralPath $roamingLs -Force -ErrorAction SilentlyContinue | ForEach-Object {
                if ($_.Name -ine "config") {
                    Clear-ReadOnlyAttributesRecursively -PathToClear $_.FullName
                    Remove-Item -LiteralPath $_.FullName -Recurse -Force -ErrorAction SilentlyContinue
                }
            }
            if (Test-Path -LiteralPath $roamingCfg) {
                Write-Host "[Uninstall] Preserved user configuration in '$roamingCfg' (-KeepUserConfig)." -ForegroundColor Cyan
            } else {
                Remove-Item -LiteralPath $roamingLs -Recurse -Force -ErrorAction SilentlyContinue
                Write-Host "[Uninstall] Removed '$roamingLs'." -ForegroundColor Green
            }
        } else {
            Clear-ReadOnlyAttributesRecursively -PathToClear $roamingLs
            Remove-Item -LiteralPath $roamingLs -Recurse -Force -ErrorAction SilentlyContinue
            Write-Host "[Uninstall] Removed '$roamingLs'." -ForegroundColor Green
        }
    }

    # 4e-2. Desktop & Start Menu Shortcut Cleanup
    $desktopRoots = New-Object System.Collections.Generic.HashSet[string]([System.StringComparer]::OrdinalIgnoreCase)
    $startMenuProgramsRoots = New-Object System.Collections.Generic.HashSet[string]([System.StringComparer]::OrdinalIgnoreCase)

    $curDesktop = ""
    $curPrograms = ""
    try { $curDesktop = [Environment]::GetFolderPath("Desktop") } catch {}
    try { $curPrograms = [Environment]::GetFolderPath("Programs") } catch {}

    foreach ($d in @($CallerDesktopDir, $curDesktop)) {
        $nd = Normalize-FullPath -PathValue $d
        if (-not [string]::IsNullOrWhiteSpace($nd)) {
            [void]$desktopRoots.Add($nd)
        }
    }
    if (-not [string]::IsNullOrWhiteSpace($curPrograms)) {
        $np = Normalize-FullPath -PathValue $curPrograms
        if (-not [string]::IsNullOrWhiteSpace($np)) {
            [void]$startMenuProgramsRoots.Add($np)
        }
    }
    foreach ($roamingRoot in $roamingRoots) {
        if (-not [string]::IsNullOrWhiteSpace($roamingRoot)) {
            $candProg = Normalize-FullPath -PathValue (Join-Path $roamingRoot "Microsoft\Windows\Start Menu\Programs")
            if (-not [string]::IsNullOrWhiteSpace($candProg)) {
                [void]$startMenuProgramsRoots.Add($candProg)
            }
        }
    }
    foreach ($profDir in $profileRoots) {
        foreach ($relDesk in @("Desktop", "OneDrive\Desktop")) {
            $candDesk = Normalize-FullPath -PathValue (Join-Path $profDir $relDesk)
            if (-not [string]::IsNullOrWhiteSpace($candDesk)) {
                [void]$desktopRoots.Add($candDesk)
            }
        }
    }
    foreach ($profSid in @($CallerSid, $interactiveSid)) {
        if ([string]::IsNullOrWhiteSpace($profSid) -or ($profSid -notmatch "^S-1-5-21-[\d-]+$")) {
            continue
        }
        $profDirForSid = ""
        $profRegPath = "HKLM:\SOFTWARE\Microsoft\Windows NT\CurrentVersion\ProfileList\$profSid"
        if (Test-Path -LiteralPath $profRegPath) {
            $profProp = Get-ItemProperty -LiteralPath $profRegPath -Name "ProfileImagePath" -ErrorAction SilentlyContinue
            if ($null -ne $profProp -and -not [string]::IsNullOrWhiteSpace($profProp.ProfileImagePath)) {
                $profDirForSid = [Environment]::ExpandEnvironmentVariables([string]$profProp.ProfileImagePath)
            }
        }
        try {
            $usersHive = [Microsoft.Win32.RegistryKey]::OpenBaseKey(
                [Microsoft.Win32.RegistryHive]::Users,
                [Microsoft.Win32.RegistryView]::Registry64
            )
            try {
                $usfKey = $usersHive.OpenSubKey("$profSid\Software\Microsoft\Windows\CurrentVersion\Explorer\User Shell Folders", $false)
                if ($null -ne $usfKey) {
                    try {
                        foreach ($pair in @(@("Desktop", $desktopRoots), @("Programs", $startMenuProgramsRoots))) {
                            $raw = $usfKey.GetValue($pair[0], $null, [Microsoft.Win32.RegistryValueOptions]::DoNotExpandEnvironmentNames)
                            if ($null -ne $raw -and -not [string]::IsNullOrWhiteSpace([string]$raw)) {
                                $val = [string]$raw
                                if (-not [string]::IsNullOrWhiteSpace($profDirForSid)) {
                                    $val = $val -ireplace "%USERPROFILE%", $profDirForSid
                                }
                                $val = Normalize-FullPath -PathValue ([Environment]::ExpandEnvironmentVariables($val))
                                if (-not [string]::IsNullOrWhiteSpace($val)) {
                                    [void]$pair[1].Add($val)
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
    }

    $wshCleanup = $null
    try {
        $wshCleanup = New-Object -ComObject WScript.Shell
    } catch {
        $wshCleanup = $null
    }
    try {
        foreach ($deskRoot in $desktopRoots) {
            if ([string]::IsNullOrWhiteSpace($deskRoot) -or -not (Test-Path -LiteralPath $deskRoot -PathType Container)) {
                continue
            }
            $deskLnk = Join-Path $deskRoot "LiteShell.lnk"
            if (-not (Test-Path -LiteralPath $deskLnk -PathType Leaf)) {
                continue
            }
            $isManagedLnk = $false
            if ($null -ne $wshCleanup) {
                $sc = $null
                try {
                    $sc = $wshCleanup.CreateShortcut($deskLnk)
                    $scTarget = if ($null -ne $sc.TargetPath) { [string]$sc.TargetPath } else { "" }
                    $scArgs = if ($null -ne $sc.Arguments) { [string]$sc.Arguments } else { "" }
                    if (($scTarget -imatch "LiteShell\.Watchdog\.exe|LiteShell\.Host\.exe") -or
                        ($scArgs -imatch "--switch-to-liteshell")) {
                        $isManagedLnk = $true
                    }
                } catch {
                    $isManagedLnk = $false
                } finally {
                    if ($null -ne $sc) {
                        [void][System.Runtime.InteropServices.Marshal]::ReleaseComObject($sc)
                    }
                }
            } else {
                $isManagedLnk = $true
            }
            if ($isManagedLnk) {
                Remove-Item -LiteralPath $deskLnk -Force -ErrorAction SilentlyContinue
                Write-Host "[Uninstall] Removed desktop shortcut '$deskLnk'." -ForegroundColor Green
            }
        }

        foreach ($progRoot in $startMenuProgramsRoots) {
            if ([string]::IsNullOrWhiteSpace($progRoot) -or -not (Test-Path -LiteralPath $progRoot -PathType Container)) {
                continue
            }
            $smDir = Join-Path $progRoot "LiteShell"
            if (-not (Test-Path -LiteralPath $smDir -PathType Container)) {
                continue
            }
            $smLnk = Join-Path $smDir "LiteShell.lnk"
            if (Test-Path -LiteralPath $smLnk -PathType Leaf) {
                Remove-Item -LiteralPath $smLnk -Force -ErrorAction SilentlyContinue
            }
            $remaining = @(Get-ChildItem -LiteralPath $smDir -Force -ErrorAction SilentlyContinue)
            if ($remaining.Count -eq 0) {
                Remove-Item -LiteralPath $smDir -Force -ErrorAction SilentlyContinue
                Write-Host "[Uninstall] Removed Start Menu folder '$smDir'." -ForegroundColor Green
            }
        }
    } finally {
        if ($null -ne $wshCleanup) {
            [void][System.Runtime.InteropServices.Marshal]::ReleaseComObject($wshCleanup)
        }
    }

    # 4f. $DeployDir Removal with Strict Safety Guard
    $extraProtList = @($profileRoots) + @($roamingRoots) + @($localRoots)
    Remove-DeployDirectorySafely `
        -TargetDir $DeployDir `
        -PreserveConfig ([bool]$KeepUserConfig) `
        -InitialHadInstallMarkers $deployDirHadMarkers `
        -ExtraProtectedPaths $extraProtList

    Write-Host "[Uninstall] Complete. LiteShell has been uninstalled and Windows Explorer is active." -ForegroundColor Green
} catch {
    Write-Host "[Uninstall] ERROR: $($_.Exception.Message)" -ForegroundColor Red
    Start-Sleep -Seconds 5
    exit 1
} finally {
    if ($isTempRelocatedScript -and (Test-Path -LiteralPath $PSCommandPath)) {
        Remove-Item -LiteralPath $PSCommandPath -Force -ErrorAction SilentlyContinue
    }
}
