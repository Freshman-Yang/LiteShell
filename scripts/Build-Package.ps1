<#
.SYNOPSIS
    Pure Multi-Arch (x64 + ARM64) CMake/Ninja Build and ZIP Packager for LiteShell.

.DESCRIPTION
    1. Auto-discovers Visual Studio (MSVC x64 & ARM64 toolchains), CMake, and Ninja;
    2. Compiles LiteShell for Windows x64 and/or Windows ARM64 using isolated per-arch environments;
    3. Stages standalone deployment bundles and creates .zip archives under out\packages\.

    This script performs ZERO deployment, ZERO certificate/Authenticode signing,
    ZERO registry modification, and ZERO process termination.

    Package layout created under out\packages\<pkgName>\ (and <pkgName>.zip):
        Deploy.ps1
        payload/
            LiteShell.Host.exe
            LiteShell.Watchdog.exe
            Uninstall.ps1
            resources/
                config_defaults/
                    *.toml

.EXAMPLE
    # Build native arch (required) + cross arch (if installed) in Release mode:
    powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\Build-Package.ps1

.EXAMPLE
    # Build only the native host OS architecture:
    powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\Build-Package.ps1 -TargetArch native

.EXAMPLE
    # Strictly build a single architecture (fails if toolchain is missing):
    powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\Build-Package.ps1 -TargetArch arm64 -Configuration Release
#>

[CmdletBinding()]
param(
    [ValidateSet("all", "native", "x64", "arm64")]
    [string]$TargetArch = "all",

    [ValidateSet("Release", "Debug")]
    [string]$Configuration = "Release",

    [string]$Version = "",

    [switch]$NoUIAccess
)

$ErrorActionPreference = "Stop"

Add-Type -AssemblyName System.IO.Compression
Add-Type -AssemblyName System.IO.Compression.FileSystem

# -----------------------------------------------------------------------------
# Helper Functions
# -----------------------------------------------------------------------------

function Get-NativeOsArch {
    $rawArch = if (-not [string]::IsNullOrWhiteSpace($env:PROCESSOR_ARCHITEW6432)) {
        $env:PROCESSOR_ARCHITEW6432
    } else {
        $env:PROCESSOR_ARCHITECTURE
    }

    try {
        $regPath = "HKLM:\SYSTEM\CurrentControlSet\Control\Session Manager\Environment"
        $regArch = (Get-ItemProperty -LiteralPath $regPath -Name "PROCESSOR_ARCHITECTURE" -ErrorAction Stop).PROCESSOR_ARCHITECTURE
        if (-not [string]::IsNullOrWhiteSpace($regArch)) {
            $rawArch = $regArch
        }
    } catch {
        # Fallback to environment variable resolved above
    }

    if ($rawArch -match "ARM64") {
        return "arm64"
    }
    if ($rawArch -match "AMD64|x86_64") {
        return "x64"
    }

    throw "Unsupported host OS architecture '$rawArch' (expected x64 or arm64)."
}

function Assert-RepositoryPrerequisites {
    param(
        [Parameter(Mandatory = $true)]
        [string]$RepoRoot
    )

    $requiredFiles = @(
        "CMakeLists.txt",
        "CMakePresets.json",
        "scripts\Deploy.ps1",
        "scripts\Uninstall.ps1",
        "resources\config_defaults\config.toml"
    )

    foreach ($relPath in $requiredFiles) {
        $fullPath = Join-Path $RepoRoot $relPath
        if (-not (Test-Path -LiteralPath $fullPath -PathType Leaf)) {
            throw "Required repository file not found: '$fullPath'."
        }
    }
}

function Resolve-BuildToolchain {
    $vswhere = Join-Path ${env:ProgramFiles(x86)} "Microsoft Visual Studio\Installer\vswhere.exe"
    if (-not (Test-Path -LiteralPath $vswhere -PathType Leaf)) {
        throw "vswhere.exe not found at '$vswhere'. Please install Visual Studio 2022+ with C++ build tools."
    }

    $vsInstallDir = & $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath | Select-Object -First 1
    if ([string]::IsNullOrWhiteSpace($vsInstallDir)) {
        $vsInstallDir = & $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.ARM64 -property installationPath | Select-Object -First 1
    }
    if ([string]::IsNullOrWhiteSpace($vsInstallDir)) {
        $vsInstallDir = & $vswhere -latest -products * -property installationPath | Select-Object -First 1
    }
    if ([string]::IsNullOrWhiteSpace($vsInstallDir) -or -not (Test-Path -LiteralPath $vsInstallDir -PathType Container)) {
        throw "Visual Studio installation not found via vswhere.exe."
    }

    $vcvarsall = Join-Path $vsInstallDir "VC\Auxiliary\Build\vcvarsall.bat"
    if (-not (Test-Path -LiteralPath $vcvarsall -PathType Leaf)) {
        throw "vcvarsall.bat not found at '$vcvarsall'."
    }

    $cmakeCmd = Get-Command cmake.exe -ErrorAction SilentlyContinue
    $cmakeExe = if ($null -ne $cmakeCmd) {
        $cmakeCmd.Source
    } else {
        Join-Path $vsInstallDir "Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe"
    }
    if (-not (Test-Path -LiteralPath $cmakeExe -PathType Leaf)) {
        throw "cmake.exe not found in PATH or Visual Studio CommonExtensions."
    }

    $ninjaCmd = Get-Command ninja.exe -ErrorAction SilentlyContinue
    $ninjaExe = if ($null -ne $ninjaCmd) {
        $ninjaCmd.Source
    } else {
        Join-Path $vsInstallDir "Common7\IDE\CommonExtensions\Microsoft\CMake\Ninja\ninja.exe"
    }
    if (-not (Test-Path -LiteralPath $ninjaExe -PathType Leaf)) {
        throw "ninja.exe not found in PATH or Visual Studio CommonExtensions."
    }

    return @{
        VsInstallDir = $vsInstallDir
        VcVarsAll    = $vcvarsall
        CMakeExe     = $cmakeExe
        CMakeBinDir  = (Split-Path -Parent $cmakeExe)
        NinjaExe     = $ninjaExe
        NinjaBinDir  = (Split-Path -Parent $ninjaExe)
    }
}

function Get-VcVarsArchSpec {
    param(
        [Parameter(Mandatory = $true)]
        [string]$HostArch,

        [Parameter(Mandatory = $true)]
        [string]$TargetArch
    )

    if ($HostArch -eq "arm64") {
        if ($TargetArch -eq "arm64") { return "arm64" }
        return "arm64_x64"
    }
    if ($TargetArch -eq "arm64") { return "x64_arm64" }
    return "x64"
}

function Invoke-WithProcessEnvironment {
    param(
        [Parameter(Mandatory = $true)]
        [scriptblock]$ScriptBlock
    )

    $savedEnv = @{}
    foreach ($entry in (Get-ChildItem Env:)) {
        $savedEnv[$entry.Name] = $entry.Value
    }

    try {
        return (& $ScriptBlock)
    } finally {
        # Restore original process environment so x64 and arm64 builds remain strictly isolated
        foreach ($entry in (Get-ChildItem Env:)) {
            if (-not $savedEnv.ContainsKey($entry.Name)) {
                [System.Environment]::SetEnvironmentVariable($entry.Name, $null, "Process")
            }
        }
        foreach ($kv in $savedEnv.GetEnumerator()) {
            [System.Environment]::SetEnvironmentVariable($kv.Key, $kv.Value, "Process")
        }
    }
}

function Assert-StaticMsvcRuntime {
    param(
        [Parameter(Mandatory = $true)]
        [string[]]$BinaryPaths
    )

    $dumpbinCmd = Get-Command dumpbin.exe -ErrorAction SilentlyContinue
    if ($null -eq $dumpbinCmd) {
        throw "dumpbin.exe not found in MSVC toolchain PATH; cannot verify static CRT linkage."
    }

    $forbiddenPattern = '^(VCRUNTIME\d+.*|MSVCP\d+.*|MSVCR\d+.*|CONCRT\d+.*|VCOMP\d+.*|UCRTBASE.*|API-MS-WIN-CRT-.*)\.dll$'

    foreach ($binPath in $BinaryPaths) {
        if (-not (Test-Path -LiteralPath $binPath -PathType Leaf)) {
            throw "Binary not found for CRT dependency verification: '$binPath'."
        }

        $dumpOutput = & $dumpbinCmd.Source /NOLOGO /DEPENDENTS $binPath 2>&1
        if ($LASTEXITCODE -ne 0) {
            throw "dumpbin /DEPENDENTS failed for '$binPath' (exit code $LASTEXITCODE): $($dumpOutput -join [Environment]::NewLine)"
        }

        $dlls = @()
        foreach ($line in $dumpOutput) {
            if ([string]$line -match '^\s+([^\s\\/:*?"<>|]+\.dll)\s*$') {
                $dlls += $Matches[1]
            }
        }

        if ($dlls.Count -eq 0) {
            throw "Failed to parse imported DLL list from dumpbin output for '$binPath'."
        }

        $forbidden = @($dlls | Where-Object { $_ -imatch $forbiddenPattern })
        if ($forbidden.Count -gt 0) {
            throw "Dynamic MSVC/CRT runtime dependency detected in '$(Split-Path -Leaf $binPath)': $($forbidden -join ', '). Expected static /MT linkage."
        }

        Write-Host "[Verify] Static CRT OK ($(Split-Path -Leaf $binPath)): $($dlls.Count) OS DLL imports, zero VCRUNTIME/MSVCP/UCRT dependencies." -ForegroundColor Green
    }
}

function Invoke-PresetBuild {
    param(
        [Parameter(Mandatory = $true)]
        [hashtable]$Toolchain,

        [Parameter(Mandatory = $true)]
        [string]$RepoRoot,

        [Parameter(Mandatory = $true)]
        [string]$Arch,

        [Parameter(Mandatory = $true)]
        [string]$Config,

        [Parameter(Mandatory = $true)]
        [bool]$UseUIAccess,

        [Parameter(Mandatory = $true)]
        [string]$HostOsArch,

        [string]$Version = "",

        [bool]$AllowMissingCrossToolchain = $false
    )

    $presetSuffix = $Config.ToLowerInvariant()
    $presetName = "$Arch-$presetSuffix"
    $vcSpec = Get-VcVarsArchSpec -HostArch $HostOsArch -TargetArch $Arch
    $uiAccessVal = if ($UseUIAccess) { "ON" } else { "OFF" }

    Write-Host ""
    Write-Host "======================================================================" -ForegroundColor Cyan
    Write-Host "[Build] Target: $presetName | vcvarsall: $vcSpec | UIAccess: $uiAccessVal" -ForegroundColor Cyan
    Write-Host "======================================================================" -ForegroundColor Cyan

    $builtOk = Invoke-WithProcessEnvironment -ScriptBlock {
        $vcCmd = "call `"$($Toolchain.VcVarsAll)`" $vcSpec >nul 2>nul && set"
        $envDump = & cmd.exe /d /c $vcCmd
        if ($LASTEXITCODE -ne 0) {
            if ($AllowMissingCrossToolchain) {
                Write-Warning "[Build] Skipping optional cross-target '$Arch' (Visual Studio C++ component for '$vcSpec' is not installed)."
                return $false
            }
            throw "vcvarsall.bat ($vcSpec) failed with exit code $LASTEXITCODE. Install the matching Visual Studio C++ '$Arch' build tools or pass -TargetArch native."
        }

        foreach ($line in $envDump) {
            $eqIdx = $line.IndexOf('=')
            if ($eqIdx -gt 0) {
                $k = $line.Substring(0, $eqIdx)
                $v = $line.Substring($eqIdx + 1)
                [System.Environment]::SetEnvironmentVariable($k, $v, "Process")
            }
        }

        $clCmd = Get-Command cl.exe -ErrorAction SilentlyContinue
        if ($null -eq $clCmd) {
            if ($AllowMissingCrossToolchain) {
                Write-Warning "[Build] Skipping optional cross-target '$Arch' (cl.exe not found after vcvarsall '$vcSpec')."
                return $false
            }
            throw "cl.exe not found in PATH after running vcvarsall.bat ($vcSpec)."
        }

        $curPath = [System.Environment]::GetEnvironmentVariable("PATH", "Process")
        $extraPath = "$($Toolchain.CMakeBinDir);$($Toolchain.NinjaBinDir);$curPath"
        [System.Environment]::SetEnvironmentVariable("PATH", $extraPath, "Process")

        # Align Console Output CP with OS ACP so localized MSVC /showIncludes output matches
        # CMake's msvc_deps_prefix in rules.ninja (prevents Ninja recording #deps 0 under CP65001).
        if (-not ("LiteShellBuildCp" -as [type])) {
            Add-Type -TypeDefinition @"
using System.Runtime.InteropServices;
public static class LiteShellBuildCp {
    [DllImport("kernel32.dll")] public static extern uint GetACP();
    [DllImport("kernel32.dll")] public static extern uint GetConsoleOutputCP();
    [DllImport("kernel32.dll")] public static extern bool SetConsoleOutputCP(uint wCodePageID);
}
"@
        }

        $acp = [uint32][LiteShellBuildCp]::GetACP()
        $origConsoleCp = [uint32][LiteShellBuildCp]::GetConsoleOutputCP()
        $origPsOutEnc = $null
        $switchedCp = $false
        if ($acp -ne 0 -and $origConsoleCp -ne 0 -and $origConsoleCp -ne $acp) {
            try {
                $origPsOutEnc = [Console]::OutputEncoding
                if ([LiteShellBuildCp]::SetConsoleOutputCP($acp)) {
                    $switchedCp = $true
                    try {
                        [Console]::OutputEncoding = [System.Text.Encoding]::GetEncoding([int]$acp)
                    } catch {
                    }
                }
            } catch {
            }
        }

        $buildDir = Join-Path $RepoRoot "out\build\$presetName"
        $depsStampPath = Join-Path $buildDir ".ninja_deps_cp"
        $expectedStamp = "acp=$acp"
        if (Test-Path -LiteralPath $buildDir -PathType Container) {
            $curStamp = if (Test-Path -LiteralPath $depsStampPath -PathType Leaf) {
                (Get-Content -LiteralPath $depsStampPath -Raw -ErrorAction SilentlyContinue).Trim()
            } else {
                ""
            }
            if ($curStamp -ne $expectedStamp) {
                Write-Host "[Build] Refreshing '$presetName' build directory to repair Ninja header-dependency tracking ($expectedStamp)..." -ForegroundColor Yellow
                Remove-Item -LiteralPath $buildDir -Recurse -Force
            }
        }

        Push-Location -LiteralPath $RepoRoot
        try {
            $cmakeArgs = @(
                "--preset", $presetName,
                "-DLITESHELL_ENABLE_UIACCESS=$uiAccessVal",
                "-DLITESHELL_VERSION=$Version"
            )
            & $Toolchain.CMakeExe @cmakeArgs | Out-Host
            if ($LASTEXITCODE -ne 0) {
                throw "CMake configure failed for preset '$presetName' (exit code $LASTEXITCODE)."
            }

            & $Toolchain.CMakeExe --build --preset $presetName | Out-Host
            if ($LASTEXITCODE -ne 0) {
                throw "CMake build failed for preset '$presetName' (exit code $LASTEXITCODE)."
            }

            Set-Content -LiteralPath $depsStampPath -Value $expectedStamp -Encoding ASCII
        } finally {
            Pop-Location
            if ($switchedCp) {
                try {
                    [void][LiteShellBuildCp]::SetConsoleOutputCP($origConsoleCp)
                    if ($null -ne $origPsOutEnc) {
                        [Console]::OutputEncoding = $origPsOutEnc
                    }
                } catch {
                }
            }
        }

        $binDirLocal = Join-Path $buildDir "bin"
        Assert-StaticMsvcRuntime -BinaryPaths @(
            (Join-Path $binDirLocal "LiteShell.Host.exe"),
            (Join-Path $binDirLocal "LiteShell.Watchdog.exe")
        )

        return $true
    }

    if (-not $builtOk) {
        return $null
    }

    $binDir = Join-Path $RepoRoot "out\build\$presetName\bin"
    $hostExe = Join-Path $binDir "LiteShell.Host.exe"
    $watchdogExe = Join-Path $binDir "LiteShell.Watchdog.exe"
    if (-not (Test-Path -LiteralPath $hostExe -PathType Leaf) -or -not (Test-Path -LiteralPath $watchdogExe -PathType Leaf)) {
        throw "Expected binaries missing in '$binDir' after building '$presetName'."
    }

    return $binDir
}

function New-ArchPackage {
    param(
        [Parameter(Mandatory = $true)]
        [string]$RepoRoot,

        [Parameter(Mandatory = $true)]
        [string]$Arch,

        [Parameter(Mandatory = $true)]
        [string]$Config,

        [Parameter(Mandatory = $true)]
        [string]$BinDir
    )

    Assert-RepositoryPrerequisites -RepoRoot $RepoRoot

    $packagesRoot = Join-Path $RepoRoot "out\packages"
    if (-not (Test-Path -LiteralPath $packagesRoot -PathType Container)) {
        New-Item -ItemType Directory -Path $packagesRoot -Force | Out-Null
    }

    $pkgName = if ($Config -eq "Release") {
        "LiteShell-win-$Arch"
    } else {
        "LiteShell-win-$Arch-debug"
    }

    $stageDir = Join-Path $packagesRoot $pkgName
    $zipPath = Join-Path $packagesRoot "$pkgName.zip"

    if (Test-Path -LiteralPath $stageDir) {
        Remove-Item -LiteralPath $stageDir -Recurse -Force
    }
    if (Test-Path -LiteralPath $zipPath) {
        Remove-Item -LiteralPath $zipPath -Force
    }

    $payloadDir = Join-Path $stageDir "payload"
    $cfgDst = Join-Path $payloadDir "resources\config_defaults"
    New-Item -ItemType Directory -Path $cfgDst -Force | Out-Null

    # Root entry point script and license notices
    Copy-Item -LiteralPath (Join-Path $RepoRoot "scripts\Deploy.ps1") -Destination (Join-Path $stageDir "Deploy.ps1") -Force
    foreach ($docFile in @("LICENSE", "THIRD_PARTY_NOTICES.txt")) {
        $docSrc = Join-Path $RepoRoot $docFile
        if (Test-Path -LiteralPath $docSrc -PathType Leaf) {
            Copy-Item -LiteralPath $docSrc -Destination (Join-Path $stageDir $docFile) -Force
        }
    }

    # Payload binaries and uninstaller
    Copy-Item -LiteralPath (Join-Path $BinDir "LiteShell.Host.exe") -Destination (Join-Path $payloadDir "LiteShell.Host.exe") -Force
    Copy-Item -LiteralPath (Join-Path $BinDir "LiteShell.Watchdog.exe") -Destination (Join-Path $payloadDir "LiteShell.Watchdog.exe") -Force
    Copy-Item -LiteralPath (Join-Path $RepoRoot "scripts\Uninstall.ps1") -Destination (Join-Path $payloadDir "Uninstall.ps1") -Force

    # Default TOML configurations
    $cfgSrc = Join-Path $RepoRoot "resources\config_defaults"
    $tomlFiles = @(Get-ChildItem -Path (Join-Path $cfgSrc "*.toml") -File)
    if ($tomlFiles.Count -eq 0) {
        throw "No .toml files found under '$cfgSrc'."
    }
    foreach ($toml in $tomlFiles) {
        Copy-Item -LiteralPath $toml.FullName -Destination (Join-Path $cfgDst $toml.Name) -Force
    }

    # Create ZIP archive with forward-slash relative paths at archive root
    $stageRootFull = [System.IO.Path]::GetFullPath($stageDir).TrimEnd('\', '/')
    $prefixLen = $stageRootFull.Length + 1
    $filesToZip = @(Get-ChildItem -LiteralPath $stageRootFull -Recurse -File | Sort-Object FullName)

    $zipArchive = [System.IO.Compression.ZipFile]::Open($zipPath, [System.IO.Compression.ZipArchiveMode]::Create)
    try {
        foreach ($file in $filesToZip) {
            $fullFile = [System.IO.Path]::GetFullPath($file.FullName)
            if (-not $fullFile.StartsWith("$stageRootFull\", [System.StringComparison]::OrdinalIgnoreCase)) {
                throw "Unexpected file path '$fullFile' outside staging root '$stageRootFull'."
            }
            $entryName = $fullFile.Substring($prefixLen).Replace('\', '/')
            [void][System.IO.Compression.ZipFileExtensions]::CreateEntryFromFile(
                $zipArchive,
                $fullFile,
                $entryName,
                [System.IO.Compression.CompressionLevel]::Optimal
            )
        }
    } finally {
        $zipArchive.Dispose()
    }

    $zipInfo = Get-Item -LiteralPath $zipPath
    $sizeMb = [Math]::Round($zipInfo.Length / 1MB, 2)

    Write-Host "[Package] Staged directory: $stageDir" -ForegroundColor Green
    Write-Host "[Package] Created archive : $zipPath ($sizeMb MB / $($zipInfo.Length) bytes)" -ForegroundColor Green

    return [PSCustomObject]@{
        Arch          = $Arch
        Configuration = $Config
        PackageName   = $pkgName
        StageDir      = $stageDir
        ZipPath       = $zipInfo.FullName
        SizeBytes     = $zipInfo.Length
    }
}

# -----------------------------------------------------------------------------
# Main Execution Flow
# -----------------------------------------------------------------------------

try {
    $repoRoot = Split-Path -Parent $PSScriptRoot
    Assert-RepositoryPrerequisites -RepoRoot $repoRoot

    $nativeOsArch = Get-NativeOsArch
    $useUIAccess = ($Configuration -eq "Release") -and (-not $NoUIAccess)

    $archsToBuild = switch ($TargetArch) {
        "all"    { @($nativeOsArch, $(if ($nativeOsArch -eq "x64") { "arm64" } else { "x64" })) }
        "native" { @($nativeOsArch) }
        default  { @($TargetArch) }
    }

    $toolchain = Resolve-BuildToolchain
    Write-Host "[Init] Repo Root   : $repoRoot" -ForegroundColor Cyan
    Write-Host "[Init] Host OS Arch: $nativeOsArch | TargetArch: $TargetArch | Config: $Configuration | UIAccess: $(if ($useUIAccess) { 'ON' } else { 'OFF' })" -ForegroundColor Cyan
    Write-Host "[Init] Toolchain VS: $($toolchain.VsInstallDir)" -ForegroundColor Cyan

    $createdPackages = @()

    foreach ($arch in $archsToBuild) {
        $allowMissingCross = ($TargetArch -eq "all") -and ($arch -ne $nativeOsArch)
        $binDir = Invoke-PresetBuild `
            -Toolchain $toolchain `
            -RepoRoot $repoRoot `
            -Arch $arch `
            -Config $Configuration `
            -UseUIAccess $useUIAccess `
            -HostOsArch $nativeOsArch `
            -Version $Version `
            -AllowMissingCrossToolchain $allowMissingCross

        if ($null -ne $binDir) {
            $pkgResult = New-ArchPackage `
                -RepoRoot $repoRoot `
                -Arch $arch `
                -Config $Configuration `
                -BinDir $binDir
            $createdPackages += $pkgResult
        }
    }

    if ($createdPackages.Count -eq 0) {
        throw "No packages were produced."
    }

    Write-Host ""
    Write-Host "======================================================================" -ForegroundColor Green
    Write-Host "[Summary] Built & Packaged $($createdPackages.Count) archive(s):" -ForegroundColor Green
    foreach ($pkg in $createdPackages) {
        $mb = [Math]::Round($pkg.SizeBytes / 1MB, 2)
        Write-Host ("  - [{0} | {1}] {2} ({3:N2} MB / {4:N0} bytes)" -f $pkg.Arch, $pkg.Configuration, $pkg.ZipPath, $mb, $pkg.SizeBytes) -ForegroundColor Green
    }
    Write-Host "======================================================================" -ForegroundColor Green
    exit 0
} catch {
    Write-Host "[Error] $($_.Exception.Message)" -ForegroundColor Red
    exit 1
}
