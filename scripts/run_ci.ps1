# run_ci.ps1 -- one entry point for the project's verification phases.
#
# WHY THIS EXISTS
#   Before this script, "run everything" was a human checklist spread across
#   build_win.bat, run_selftest.ps1, run_m2_acceptance.ps1 and a pile of
#   rhi_probe flags. Forgetting one probe looks exactly like passing it.
#   This script makes the phases explicit and gives every child process a
#   TIMEOUT, so a hang fails the phase instead of hanging the machine.
#
# PHASES
#   1. docs      -- doc numbers + boundary/layering scripts (no GPU, no build)
#   2. headless  -- rhi_probe --unit-probe + --help-probe (no GPU)
#   3. build     -- cmake configure + build rhi_probe (skipped with -SkipBuild)
#   4. gpu       -- probes, scene combinations, --test-all (skipped with -HeadlessOnly)
#   5. acceptance-- run_m2_acceptance.ps1 under a timeout (skipped with -SkipAcceptance)
#
# EXIT CODE: 0 only if no phase failed. Timeouts are exit code 124.
#
# NOTE: ASCII-only on purpose (Windows PowerShell 5.1 reads BOM-less files as ANSI).
# NOTE: the two known Vulkan validation-layer acceptance failures are tolerated
#       only with -AllowAcceptanceEnvFailures (default OFF, so CI stays honest).

param(
    [string]$Root = (Split-Path -Parent $PSScriptRoot),
    [string]$ProbeExe = '',
    [string]$ClearExe = '',
    [string]$CMake = 'cmake',
    # Verification tier (P6): fast = headless + one short scene smoke (~seconds);
    # standard = fast + probes + test-all D3D12; full = standard + Vulkan test-all
    # + acceptance. Default is standard: catches regressions without the
    # multi-minute acceptance run.
    [ValidateSet('fast', 'standard', 'full')]
    [string]$Tier = 'standard',

    [int]$TimeoutSeconds = 600,
    [int]$AcceptanceTimeoutSeconds = 1800,
    [switch]$SkipBuild,
    [switch]$HeadlessOnly,
    [switch]$SkipAcceptance,
    [switch]$AllowAcceptanceEnvFailures
)

$ErrorActionPreference = 'Stop'

function Resolve-RepoPath([string]$Relative) {
    return (Join-Path $Root $Relative)
}

if ($ProbeExe -eq '') {
    $ProbeExe = Join-Path $Root 'build-vs\bin\rhi_probe.exe'
}
if ($ClearExe -eq '') {
    $ClearExe = Join-Path $Root 'build-vs\bin\rhi_clear.exe'
}
$buildDirectory = Join-Path $Root 'build-vs'

# P6 tiers: the expensive parts are scene rendering (600 frames per combination),
# Vulkan probes and acceptance. Baselines still use the default 600 frames; only
# the fast tier passes --scene-frames 120, so it cannot move a stored baseline.
$sceneFrames = if ($Tier -eq 'fast') { 120 } else { 600 }

$script:failures = @()
$script:timeouts = 0

function Invoke-ChildProcess {
    param(
        [string]$Label,
        [string]$Exe,
        [string[]]$Arguments,
        [int]$Timeout = $TimeoutSeconds
    )

    $log = Join-Path $env:TEMP ('daedalus_ci_' + [guid]::NewGuid().ToString('N') + '.log')
    $errLog = $log + '.err'
    $startInfo = New-Object System.Diagnostics.ProcessStartInfo
    $startInfo.FileName = $Exe
    $startInfo.Arguments = ($Arguments | ForEach-Object { '"' + $_ + '"' }) -join ' '
    $startInfo.UseShellExecute = $false
    $startInfo.RedirectStandardOutput = $true
    $startInfo.RedirectStandardError = $true
    $startInfo.CreateNoWindow = $true

    $process = New-Object System.Diagnostics.Process
    $process.StartInfo = $startInfo
    [void]$process.Start()
    $stdout = $process.StandardOutput.ReadToEndAsync()
    $stderr = $process.StandardError.ReadToEndAsync()
    $finished = $process.WaitForExit($Timeout * 1000)
    if (-not $finished) {
        try { $process.Kill() } catch { }
        Write-Host ("[ci] TIMEOUT after {0}s: {1}" -f $Timeout, $Label)
        $script:timeouts = $script:timeouts + 1
        $script:failures += ($Label + ' (timeout)')
        return 124
    }
    [System.IO.File]::WriteAllText($log, $stdout.Result)
    [System.IO.File]::WriteAllText($errLog, $stderr.Result)
    $code = $process.ExitCode
    $process.Dispose()

    if ($code -eq 0) {
        Write-Host ("[ci] ok: {0}" -f $Label)
    } else {
        Write-Host ("[ci] FAIL: {0} (exit {1})" -f $Label, $code)
        $script:failures += $Label
    }
    # Keep the log path available for callers that need to inspect output.
    $script:lastLog = $log
    return $code
}

function Invoke-PowerShellFile {
    param(
        [string]$Label,
        [string]$ScriptPath,
        [string[]]$Arguments,
        [int]$Timeout = $TimeoutSeconds
    )
    return Invoke-ChildProcess -Label $Label -Exe 'powershell.exe' `
        -Arguments (@('-NoProfile', '-ExecutionPolicy', 'Bypass', '-File', $ScriptPath) + $Arguments) `
        -Timeout $Timeout
}

Write-Host '============================================================'
Write-Host '[ci] Daedalus verification'
Write-Host ("[ci] root={0}" -f $Root)
Write-Host ("[ci] probe={0}" -f $ProbeExe)
Write-Host ("[ci] tier={0} (fast|standard|full)" -f $Tier)
Write-Host '============================================================'

# ---------------------------------------------------------------------------
# Phase 1: docs (baseline is the single source of truth for the counts)
# ---------------------------------------------------------------------------
Write-Host ''
Write-Host '[ci] phase 1/5: docs'
$baselinePath = Resolve-RepoPath 'engine\test\baseline.json'
$baseline = Get-Content -Raw -Path $baselinePath | ConvertFrom-Json
$publicFiles = [int]$baseline.boundary.public_files
$probeFiles = [int]$baseline.boundary.probe_files
$testFiles = [int]$baseline.boundary.test_files
$renderDir = Resolve-RepoPath 'engine\source\runtime\render'
$testDir = Resolve-RepoPath 'engine\test'

if (Test-Path $ProbeExe) {
    [void](Invoke-PowerShellFile -Label 'doc-numbers' -ScriptPath (Resolve-RepoPath 'scripts\check_docs_numbers.ps1') `
            -Arguments @('-Probe', $ProbeExe))
}
# Boundary and layering are BUILD-time checks: every build already runs them.
# The fast tier therefore skips re-running them and only keeps doc-numbers.
if ($Tier -ne 'fast') {
foreach ($layer in @('renderer', 'probe', 'test')) {
    [void](Invoke-PowerShellFile -Label ("boundary/{0}" -f $layer) `
            -ScriptPath (Resolve-RepoPath 'engine\cmake\check_rhi_boundary.ps1') `
            -Arguments @('-RenderDir', $renderDir, '-Layer', $layer, '-TestDir', $testDir,
                         '-ExpectedPublicFiles', "$publicFiles", '-ExpectedProbeFiles', "$probeFiles",
                         '-ExpectedTestFiles', "$testFiles"))
}
[void](Invoke-PowerShellFile -Label 'layering' -ScriptPath (Resolve-RepoPath 'scripts\check_layering.ps1') `
        -Arguments @('-RuntimeDir', (Resolve-RepoPath 'engine\source\runtime')))
}

# ---------------------------------------------------------------------------
# Phase 2: headless probes (no GPU, no window)
# ---------------------------------------------------------------------------
Write-Host ''
Write-Host '[ci] phase 2/5: headless'
if (-not (Test-Path $ProbeExe)) {
    Write-Host ("[ci] FAIL: probe exe not found: {0}" -f $ProbeExe)
    $script:failures += 'probe exe missing'
} else {
    [void](Invoke-ChildProcess -Label 'unit-probe' -Exe $ProbeExe -Arguments @('--unit-probe'))
    [void](Invoke-ChildProcess -Label 'help-probe' -Exe $ProbeExe -Arguments @('--help-probe'))
}

if ($HeadlessOnly) {
    Write-Host ''
    Write-Host '[ci] headless-only requested: skipping build/gpu/acceptance phases'
} else {
    # -----------------------------------------------------------------------
    # Phase 3: build (the build itself re-runs boundary/layering as build steps)
    # -----------------------------------------------------------------------
    if ($SkipBuild) {
        Write-Host ''
        Write-Host '[ci] phase 3/5: build (skipped by -SkipBuild)'
    } else {
        Write-Host ''
        Write-Host '[ci] phase 3/5: build'
        $code = Invoke-ChildProcess -Label 'cmake configure' -Exe $CMake -Arguments @('-S', $Root, '-B', $buildDirectory) -Timeout 300
        if ($code -eq 0) {
            [void](Invoke-ChildProcess -Label 'cmake build rhi_probe' -Exe $CMake `
                    -Arguments @('--build', $buildDirectory, '--config', 'Debug', '--target', 'rhi_probe', '--', '/m') -Timeout 900)
        }
    }

    # -----------------------------------------------------------------------
    # Phase 4: GPU probes (tier-dependent)
    #
    # P6 tiering: scene rendering is the expensive part. Four-combination scene
    # coverage lives in --test-all (standard/full) and in acceptance (full);
    # the fast tier runs ONE short scene smoke instead of duplicating the same
    # combinations several times.
    # -----------------------------------------------------------------------
    Write-Host ''
    Write-Host ("[ci] phase 4/5: gpu (tier={0})" -f $Tier)
    $gpuFlags = @('--cube-probe', '--triangle-probe', '--texture-probe',
                  '--format-probe', '--swapchain-probe', '--backend-probe',
                  '--affinity-probe', '--suspend-shutdown-probe')
    foreach ($flag in $gpuFlags) {
        [void](Invoke-ChildProcess -Label ("gpu {0}" -f $flag) -Exe $ProbeExe -Arguments @($flag))
    }
    # The asset scene is static, so its assertions do not need the 600-frame
    # budget; full tier keeps the default to stay closest to the baseline path.
    $assetFrames = if ($Tier -eq 'full') { 600 } else { 120 }
    [void](Invoke-ChildProcess -Label 'gpu --scene-asset-probe' -Exe $ProbeExe -Arguments @('--scene-asset-probe', '--scene-frames', "$assetFrames"))

    if ($Tier -eq 'fast') {
        [void](Invoke-ChildProcess -Label 'scene smoke (fast)' -Exe $ProbeExe -Arguments @('--scene', '--scene-frames', "$sceneFrames"))
    } else {
        [void](Invoke-ChildProcess -Label 'test-all d3d12' -Exe $ProbeExe -Arguments @('--test-all'))
        if ($Tier -eq 'full') {
            [void](Invoke-ChildProcess -Label 'test-all vulkan' -Exe $ProbeExe -Arguments @('--test-all', '--backend', 'vulkan'))
        }
    }
    if ($Tier -ne 'full') {
        Write-Host ''
        Write-Host ("[ci] phase 5/5: acceptance (skipped by tier={0}; use -Tier full for the ~1.5-2 min acceptance run)" -f $Tier)
    } elseif ($SkipAcceptance) {
        Write-Host ''
        Write-Host '[ci] phase 5/5: acceptance (skipped by -SkipAcceptance)'
    } else {
        Write-Host ''
        Write-Host '[ci] phase 5/5: acceptance'
        $code = Invoke-PowerShellFile -Label 'acceptance' `
            -ScriptPath (Resolve-RepoPath 'engine\test\run_m2_acceptance.ps1') `
            -Arguments @('-ClearExe', $ClearExe, '-ProbeExe', $ProbeExe) `
            -Timeout $AcceptanceTimeoutSeconds

        # Locate WHERE a failure happened. The acceptance script emits a
        # machine-readable marker before each phase; without it a failure (or a
        # timeout) only says "acceptance failed", which is the giant-script
        # problem P6 is closing. The markers are additive (no control flow).
        if (Test-Path $script:lastLog) {
            $acceptanceText = Get-Content -Raw -Path $script:lastLog
            $phases = @([regex]::Matches($acceptanceText, '\[acceptance-phase\] ([A-Za-z0-9_]+)') |
                ForEach-Object { $_.Groups[1].Value })
            if ($phases.Count -gt 0) {
                Write-Host ("[ci] acceptance phases reached: {0} (last: {1})" -f $phases.Count, $phases[$phases.Count - 1])
            }
        }        if ($code -ne 0) {
            # Acceptance has two known Vulkan validation-layer environment failures.
            # They are tolerated only when explicitly requested; otherwise the phase fails.
            if ($AllowAcceptanceEnvFailures -and (Test-Path $script:lastLog)) {
                $text = Get-Content -Raw -Path $script:lastLog
                $okCount = ([regex]::Matches($text, '\[OK\]')).Count
                $failCount = ([regex]::Matches($text, '\[FAIL\]')).Count
                if ($okCount -ge 90 -and $failCount -le 2) {
                    Write-Host ("[ci] WARN: acceptance reported {0} OK / {1} FAIL (known env failures tolerated)" -f $okCount, $failCount)
                    $script:failures = $script:failures | Where-Object { $_ -ne 'acceptance' }
                }
            }
        }
    }
}

# ---------------------------------------------------------------------------
# Summary
# ---------------------------------------------------------------------------
Write-Host ''
Write-Host '============================================================'
if ($script:failures.Count -eq 0) {
    Write-Host '[ci] RESULT: PASS'
    exit 0
}
Write-Host ("[ci] RESULT: FAIL ({0} phase(s), {1} timeout(s))" -f $script:failures.Count, $script:timeouts)
foreach ($failure in $script:failures) {
    Write-Host ("[ci]   - {0}" -f $failure)
}
exit 1
