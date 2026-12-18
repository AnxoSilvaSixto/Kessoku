#requires -Version 5.1
<#
.SYNOPSIS
    Runs the strict release gate: clean Debug, Release, and ASan builds,
    strict CTest runs with zero skips, and an app smoke test.

.DESCRIPTION
    Designed for a capable reference machine / clean checkout:
      * clean git working tree (no modified or untracked files)
      * Developer Mode or elevation so symlink/junction tests run
      * an exclusive-mode-capable audio endpoint with no competing audio
        apps or concurrent audio test suites
      * a VCPKG_ROOT checkout with the x64-windows-native triplet available

    The script uses its own build directory (build-gate by default), deleting
    it first so no stale binaries can pass. KESSOKU_STRICT_TESTS=ON makes any
    "SKIP:" line fail its suite; the default skip code is not accepted. A
    transcript with commit, host details, build/test output, and smoke result
    is saved to build-gate\release-gate-report.txt.

    This gate does NOT train or verify PGO. PGO remains opt-in via
    scripts\pgo.ps1, which must be run separately when PGO claims are made.

.PARAMETER WorkDir
    Build/report directory. Defaults to <repo>\build-gate. Deleted first.

.PARAMETER TimeoutSeconds
    Per-suite CTest timeout. Defaults to 180.
#>
[CmdletBinding()]
param(
    [string]$WorkDir = '',
    [int]$TimeoutSeconds = 180
)

$ErrorActionPreference = 'Stop'
Set-StrictMode -Version Latest

$RepoRoot = Split-Path -Parent $PSScriptRoot
if ([string]::IsNullOrWhiteSpace($WorkDir)) {
    $WorkDir = Join-Path $RepoRoot 'build-gate'
}
$TripletDir = Join-Path $RepoRoot 'triplets'
$GateDir = [System.IO.Path]::GetFullPath($WorkDir)
$ReportPath = Join-Path $GateDir 'release-gate-report.txt'

if (Test-Path -LiteralPath $GateDir) {
    Remove-Item -LiteralPath $GateDir -Recurse -Force
}
New-Item -ItemType Directory -Path $GateDir -Force | Out-Null

function Write-Gate {
    param([Parameter(Mandatory = $true)][AllowEmptyString()][string]$Text)
    Write-Host $Text
    Add-Content -LiteralPath $ReportPath -Value $Text -Encoding UTF8
}

function Invoke-GateCommand {
    param(
        [Parameter(Mandatory = $true)][string]$FilePath,
        [Parameter()][string[]]$Arguments = @(),
        [switch]$PassThruOutput
    )

    Write-Gate ("> {0} {1}" -f $FilePath, ($Arguments -join ' '))

    # Windows PowerShell 5.1 turns native stderr into a terminating
    # NativeCommandError while ErrorActionPreference is Stop, even when the
    # command succeeded. CMake and git both write progress/warnings there, so
    # capture both streams with Continue and judge the process by its exit
    # code instead.
    $previousErrorAction = $ErrorActionPreference
    $ErrorActionPreference = 'Continue'
    try {
        $output = & $FilePath @Arguments 2>&1
        $exit = $LASTEXITCODE
    } finally {
        $ErrorActionPreference = $previousErrorAction
    }
    $lines = @($output | ForEach-Object { [string]$_ })
    foreach ($line in $lines) {
        Write-Gate $line
    }
    if ($exit -ne 0) {
        throw ("{0} exited with code {1}" -f $FilePath, $exit)
    }
    if ($PassThruOutput) {
        return $lines
    }
}

function Get-GitOutput {
    param([Parameter(Mandatory = $true)][string[]]$Arguments)
    $previousErrorAction = $ErrorActionPreference
    $ErrorActionPreference = 'Continue'
    try {
        $output = & git -C $RepoRoot @Arguments 2>&1
        $exit = $LASTEXITCODE
    } finally {
        $ErrorActionPreference = $previousErrorAction
    }
    if ($exit -ne 0) {
        throw ("git {0} failed: {1}" -f ($Arguments -join ' '), ($output -join ' '))
    }
    return ($output | Out-String).Trim()
}

$VcpkgRoot = $env:VCPKG_ROOT
if (-not $VcpkgRoot) {
    throw 'VCPKG_ROOT is not set; the gate needs the vcpkg toolchain and installed dependencies.'
}
$Toolchain = Join-Path $VcpkgRoot 'scripts\buildsystems\vcpkg.cmake'
if (-not (Test-Path -LiteralPath $Toolchain)) {
    throw ("vcpkg toolchain not found at {0}." -f $Toolchain)
}

$Commit = Get-GitOutput @('rev-parse', 'HEAD')
$Status = Get-GitOutput @('status', '--porcelain')
if ($Status.Length -ne 0) {
    throw ("Working tree is not clean; commit or stash first.`n{0}" -f $Status)
}

Write-Gate '=== Kessoku strict release gate ==='
Write-Gate ("Started:  {0:o}" -f [DateTimeOffset]::Now)
Write-Gate ("Commit:   {0}" -f $Commit)
Write-Gate ("WorkDir:  {0}" -f $GateDir)
Write-Gate ("Host:     {0} ({1})" -f [System.Environment]::MachineName,
    [System.Environment]::OSVersion.VersionString)
try {
    $os = Get-CimInstance Win32_OperatingSystem
    Write-Gate ("OS:       {0}, version {1}, build {2}" -f
        $os.Caption, $os.Version, $os.BuildNumber)
    $sound = @(Get-CimInstance Win32_SoundDevice | Select-Object -ExpandProperty Name)
    Write-Gate ("Audio devices: {0}" -f ($(if ($sound.Count -gt 0) { $sound -join '; ' } else { '(none reported)' })))
} catch {
    Write-Gate ("Host details unavailable: {0}" -f $_.Exception.Message)
}
$cmakeVersion = (& cmake --version | Select-Object -First 1)
Write-Gate ("CMake:    {0}" -f $cmakeVersion)
Write-Gate ''

$CommonConfigure = @(
    '-S', $RepoRoot,
    '-G', 'Visual Studio 18 2026',
    '-A', 'x64',
    ("-DCMAKE_TOOLCHAIN_FILE={0}" -f $Toolchain),
    '-DVCPKG_TARGET_TRIPLET=x64-windows-native',
    ("-DVCPKG_OVERLAY_TRIPLETS={0}" -f $TripletDir),
    '-DKESSOKU_STRICT_TESTS=ON',
    '-DKESSOKU_PGO=OFF'
)

function Invoke-CheckedTestRun {
    param(
        [Parameter(Mandatory = $true)][string]$BuildDir,
        [Parameter(Mandatory = $true)][string]$Config
    )

    $list = Invoke-GateCommand -FilePath 'ctest' -PassThruOutput -Arguments @(
        '--test-dir', $BuildDir, '-N')
    $match = ($list -join "`n") | Select-String -Pattern 'Total Tests:\s*(\d+)'
    if ($null -eq $match -or [int]$match.Matches[0].Groups[1].Value -ne 8) {
        throw ("Expected 8 CTest suites in {0}; refusing to treat a partial run as passing." -f $BuildDir)
    }

    $testArgs = @(
        '--test-dir', $BuildDir,
        '-C', $Config,
        '--output-on-failure',
        '--no-tests=error',
        '-j', '1',
        '--timeout', [string]$TimeoutSeconds
    )
    $output = Invoke-GateCommand -FilePath 'ctest' -PassThruOutput -Arguments $testArgs
    foreach ($line in $output) {
        if ($line -match '(^|\s)SKIP:') {
            throw ("A strict test run reported SKIP: {0}" -f $line)
        }
    }
}

function Assert-NoPgoRuntime {
    param(
        [Parameter(Mandatory = $true)][string]$BuildDir,
        [Parameter(Mandatory = $true)][string]$Config
    )

    $configDir = Join-Path $BuildDir $Config
    $binaries = @(Get-ChildItem -LiteralPath $configDir -Filter '*.dll' -File) +
        @(Get-Item -LiteralPath (Join-Path $configDir 'Kessoku.exe'))
    foreach ($binary in $binaries) {
        $bytes = [System.IO.File]::ReadAllBytes($binary.FullName)
        $text = [System.Text.Encoding]::ASCII.GetString($bytes)
        if ($text.IndexOf('pgort140.dll', [System.StringComparison]::OrdinalIgnoreCase) -ge 0) {
            throw ("PGO runtime reference found in {0}; normal gate artifacts must not import it." -f $binary.FullName)
        }
    }
    Write-Gate ("No PGO runtime reference in {0} binaries ({1} checked)." -f $Config, $binaries.Count)
}

function Assert-Manifest {
    param([Parameter(Mandatory = $true)][string]$ExePath)
    $text = [System.Text.Encoding]::ASCII.GetString(
        [System.IO.File]::ReadAllBytes($ExePath))
    foreach ($needle in @(
            'PerMonitorV2',
            'Microsoft.Windows.Common-Controls',
            '8e0f7a12-bfb3-4fe8-b9a5-48fd50a15a9a',
            'asInvoker')) {
        if (-not $text.Contains($needle)) {
            throw ("Embedded manifest is missing '{0}' in {1}." -f $needle, $ExePath)
        }
    }
    Write-Gate ("Manifest check passed for {0}." -f $ExePath)
}

# Smoke test: open the app, confirm the window appears, close the modal
# folder picker (normal startup cancel), and require exit code 0.
if (-not ('KessokuGate.Ui' -as [type])) {
    Add-Type -TypeDefinition @'
using System;
using System.Collections.Generic;
using System.Runtime.InteropServices;
using System.Text;

namespace KessokuGate
{
    public static class Ui
    {
        public delegate bool EnumWindowsProc(IntPtr hWnd, IntPtr lParam);

        [DllImport("user32.dll")]
        private static extern bool EnumWindows(EnumWindowsProc callback, IntPtr lParam);

        [DllImport("user32.dll")]
        private static extern uint GetWindowThreadProcessId(IntPtr hWnd, out uint processId);

        [DllImport("user32.dll")]
        public static extern bool IsWindowVisible(IntPtr hWnd);

        [DllImport("user32.dll", CharSet = CharSet.Unicode)]
        private static extern int GetWindowTextLength(IntPtr hWnd);

        [DllImport("user32.dll", CharSet = CharSet.Unicode)]
        private static extern int GetWindowText(IntPtr hWnd, StringBuilder text, int maxCount);

        [DllImport("user32.dll")]
        public static extern bool PostMessage(IntPtr hWnd, uint msg, IntPtr wParam, IntPtr lParam);

        public static IntPtr FindTopLevelWindow(uint processId, string title)
        {
            IntPtr found = IntPtr.Zero;
            EnumWindows(delegate(IntPtr hWnd, IntPtr lParam)
            {
                uint pid;
                GetWindowThreadProcessId(hWnd, out pid);
                if (pid != processId || !IsWindowVisible(hWnd))
                {
                    return true;
                }
                int length = GetWindowTextLength(hWnd);
                if (length <= 0)
                {
                    return true;
                }
                var text = new StringBuilder(length + 1);
                GetWindowText(hWnd, text, text.Capacity);
                if (text.ToString() == title)
                {
                    found = hWnd;
                    return false;
                }
                return true;
            }, IntPtr.Zero);
            return found;
        }
    }
}
'@
}

function Wait-ForGate {
    param(
        [Parameter(Mandatory = $true)][scriptblock]$Probe,
        [Parameter(Mandatory = $true)][string]$Description,
        [int]$TimeoutSeconds = 20
    )
    $deadline = (Get-Date).AddSeconds($TimeoutSeconds)
    while ((Get-Date) -lt $deadline) {
        $value = & $Probe
        if ($null -ne $value -and $value -ne $false) {
            return $value
        }
        Start-Sleep -Milliseconds 100
    }
    throw ("Timed out waiting for {0}." -f $Description)
}

function Invoke-AppSmoke {
    param(
        [Parameter(Mandatory = $true)][string]$BuildDir,
        [Parameter(Mandatory = $true)][string]$Config
    )

    $configDir = Join-Path $BuildDir $Config
    $exePath = Join-Path $configDir 'Kessoku.exe'
    if (-not (Test-Path -LiteralPath $exePath)) {
        throw ("Smoke executable not found: {0}" -f $exePath)
    }
    Assert-NoPgoRuntime -BuildDir $BuildDir -Config $Config
    Assert-Manifest -ExePath $exePath

    Write-Gate ("Smoke: launching {0}" -f $exePath)
    $process = Start-Process -FilePath $exePath -WorkingDirectory $configDir -PassThru
    try {
        $main = Wait-ForGate -Description 'Kessoku main window' -Probe {
            if ($process.HasExited) {
                throw ("Kessoku exited before showing its main window (code {0})." -f $process.ExitCode)
            }
            $hWnd = [KessokuGate.Ui]::FindTopLevelWindow([uint32]$process.Id, 'Kessoku')
            if ($hWnd -ne [IntPtr]::Zero) { return $hWnd }
            return $null
        }
        $picker = Wait-ForGate -Description 'folder picker' -Probe {
            if ($process.HasExited) {
                throw ("Kessoku exited before showing the folder picker (code {0})." -f $process.ExitCode)
            }
            $hWnd = [KessokuGate.Ui]::FindTopLevelWindow(
                [uint32]$process.Id, 'Select music library folder')
            if ($hWnd -ne [IntPtr]::Zero) { return $hWnd }
            return $null
        }
        Write-Gate ("Smoke: main window 0x{0:X}, picker 0x{1:X}; closing picker (cancel)." -f
            $main.ToInt64(), $picker.ToInt64())
        [void][KessokuGate.Ui]::PostMessage($picker, 0x0010, [IntPtr]::Zero, [IntPtr]::Zero)
        if (-not $process.WaitForExit(15000)) {
            throw 'Kessoku did not exit within 15s of closing the folder picker.'
        }
        if ($process.ExitCode -ne 0) {
            throw ("Kessoku smoke exited with code {0}." -f $process.ExitCode)
        }
        Write-Gate 'Smoke: app exited with code 0.'
    } finally {
        if (-not $process.HasExited) {
            $process.Kill()
            $process.WaitForExit(5000) | Out-Null
        }
    }
}

try {
    $debugDir = Join-Path $GateDir 'debug'
    $releaseDir = Join-Path $GateDir 'release'
    $asanDir = Join-Path $GateDir 'asan'

    Write-Gate '=== Debug: configure, build, strict tests, smoke ==='
    Invoke-GateCommand -FilePath 'cmake' -Arguments ($CommonConfigure + @('-B', $debugDir))
    Invoke-GateCommand -FilePath 'cmake' -Arguments @(
        '--build', $debugDir, '--config', 'Debug', '--parallel', '1')
    Invoke-CheckedTestRun -BuildDir $debugDir -Config 'Debug'
    Invoke-AppSmoke -BuildDir $debugDir -Config 'Debug'
    Write-Gate ''

    Write-Gate '=== Release: configure, build, strict tests, smoke ==='
    Invoke-GateCommand -FilePath 'cmake' -Arguments ($CommonConfigure + @('-B', $releaseDir))
    Invoke-GateCommand -FilePath 'cmake' -Arguments @(
        '--build', $releaseDir, '--config', 'Release', '--parallel', '1')
    Invoke-CheckedTestRun -BuildDir $releaseDir -Config 'Release'
    Invoke-AppSmoke -BuildDir $releaseDir -Config 'Release'
    Write-Gate ''

    Write-Gate '=== ASan: clean configure, build, strict tests ==='
    Invoke-GateCommand -FilePath 'cmake' -Arguments ($CommonConfigure + @(
        '-B', $asanDir,
        '-DKESSOKU_ENABLE_ASAN=ON',
        '-DCMAKE_CXX_FLAGS_DEBUG=/Ob0 /Od /Zi /fsanitize=address',
        '-DCMAKE_EXE_LINKER_FLAGS_DEBUG=/INCREMENTAL:NO /DEBUG'))
    Invoke-GateCommand -FilePath 'cmake' -Arguments @(
        '--build', $asanDir, '--config', 'Debug', '--parallel', '1')
    Invoke-CheckedTestRun -BuildDir $asanDir -Config 'Debug'
    Write-Gate ''

    Write-Gate ("=== Release gate PASSED for commit {0} at {1:o} ===" -f
        $Commit, [DateTimeOffset]::Now)
    Write-Gate ("Report saved to {0}" -f $ReportPath)
} catch {
    Write-Gate ("=== Release gate FAILED: {0} ===" -f $_.Exception.Message)
    throw
}
