#requires -Version 5.1
#
# check_docs_numbers.ps1 -- verify that the numbers documented in the entry
# docs still match the single baseline source and the live probe output.
#
# WHY THIS EXISTS
# --------------
# The 2026-10 audit found that every hand-written count in the docs had
# drifted: switches 15 vs 17, selftest "12" vs 16, boundary "27+12" / "23+11"
# vs 27+13, LOC 32752 vs 33661. The root cause is always the same: a number
# is written by hand in more than one place and nothing checks it.
#
# This script is the cheap mechanical check for rule 5 of roadmap section 6.1:
# numbers that can be generated must not be hand-maintained. It checks:
#   1. engine/test/baseline.json parses and carries the expected schema.
#   2. --help-probe reports the recorded flag spelling count.
#   3. --contract reports the recorded check count.
#   4. check_rhi_boundary.ps1 reports the recorded file counts.
#   5. The entry docs do not contain the known-stale strings.
#   6. (optional, -CheckScene) --scene emits a DAEDALUS_RESULT line whose
#      numbers match engine/test/baseline.json.
#
# It intentionally does NOT rewrite docs: a failing check is a signal, and a
# signal that edits its own input is not a check.
#
# MUST STAY PURE ASCII (see engine/cmake/README.md): PowerShell 5.1 reads
# BOM-less files as ANSI and a stray non-ASCII byte can swallow the next line.
#
param(
    [string] $Probe = "",
    [string] $Boundary = "",
    [switch] $CheckScene
)

Set-StrictMode -Version Latest
$ErrorActionPreference = "Stop"

$root = (Resolve-Path (Join-Path $PSScriptRoot "..")).Path
if ([string]::IsNullOrWhiteSpace($Probe)) { $Probe = Join-Path $root "build-vs\bin\rhi_probe.exe" }
if ([string]::IsNullOrWhiteSpace($Boundary)) { $Boundary = Join-Path $root "engine\cmake\check_rhi_boundary.ps1" }

$script:failures = 0
function Fail([string] $what)
{
    Write-Host "[doc-numbers] FAILED: $what"
    $script:failures++
}
function Ok([string] $what)
{
    Write-Host "[doc-numbers] ok: $what"
}

# Run a native program and capture BOTH streams without PowerShell 5.1's
# native-stderr-as-error trap. The repo already documented this trap:
# redirecting a native program's stderr with 2>&1 inside PS 5.1 wraps every
# stderr line in NativeCommandError, which under ErrorActionPreference=Stop
# aborts the script even when the program succeeded.
function Invoke-Native([string] $exe, [string[]] $arguments)
{
    $outFile = [System.IO.Path]::GetTempFileName()
    $errFile = [System.IO.Path]::GetTempFileName()
    $quoted = @()
    foreach ($a in $arguments) { $quoted += ('"' + $a + '"') }
    $line = '"' + $exe + '" ' + ($quoted -join ' ') + ' > "' + $outFile + '" 2> "' + $errFile + '"'
    & cmd.exe /c $line | Out-Null
    $code = $LASTEXITCODE
    $text = ""
    if (Test-Path -LiteralPath $outFile) { $text += (Get-Content -LiteralPath $outFile -Raw -Encoding UTF8) }
    if (Test-Path -LiteralPath $errFile) { $text += (Get-Content -LiteralPath $errFile -Raw -Encoding UTF8) }
    Remove-Item -LiteralPath $outFile, $errFile -Force -ErrorAction SilentlyContinue
    return [pscustomobject]@{ Code = $code; Text = $text }
}

Write-Host "=== doc numbers check ==="

# --- 1. baseline.json ------------------------------------------------------
$baselinePath = Join-Path $root "engine\test\baseline.json"
if (-not (Test-Path -LiteralPath $baselinePath))
{
    Fail "engine/test/baseline.json is missing"
    exit 1
}
try
{
    $baseline = Get-Content -LiteralPath $baselinePath -Raw -Encoding UTF8 | ConvertFrom-Json
}
catch
{
    Fail "baseline.json does not parse: $($_.Exception.Message)"
    exit 1
}
if ($baseline.schema -ne 1) { Fail "baseline.json schema is not 1" } else { Ok "baseline.json schema=1" }

# --- 2. --help-probe ------------------------------------------------------
if (-not (Test-Path -LiteralPath $Probe))
{
    Fail "probe executable not found: $Probe"
}
else
{
    $help = Invoke-Native $Probe @("--help-probe")
    if ($help.Code -ne 0) { Fail "--help-probe exited $($help.Code)" }
    $m = [regex]::Match($help.Text, "([0-9]+) flag spelling\(s\)")
    if (-not $m.Success) { Fail "--help-probe did not report a flag spelling count" }
    elseif ([int]$m.Groups[1].Value -ne [int]$baseline.probe.flag_spellings)
    {
        Fail "flag spellings: baseline=$($baseline.probe.flag_spellings), actual=$($m.Groups[1].Value)"
    }
    else { Ok "flag spellings = $($baseline.probe.flag_spellings)" }

    # --- 3. --contract ----------------------------------------------------
    $contract = Invoke-Native $Probe @("--contract")
    if ($contract.Code -ne 0) { Fail "--contract exited $($contract.Code)" }
    $m = [regex]::Match($contract.Text, "([0-9]+) checks, [0-9]+ failure")
    if (-not $m.Success) { Fail "--contract did not report a check count" }
    elseif ([int]$m.Groups[1].Value -ne [int]$baseline.probe.contract_checks)
    {
        Fail "contract checks: baseline=$($baseline.probe.contract_checks), actual=$($m.Groups[1].Value)"
    }
    else { Ok "contract checks = $($baseline.probe.contract_checks)" }
}

# --- 4. boundary check ----------------------------------------------------
if (-not (Test-Path -LiteralPath $Boundary))
{
    Fail "boundary script not found: $Boundary"
}
else
{
    $renderDir = Join-Path $root "engine\source\runtime\render"
    $pubOut = (& powershell -NoProfile -ExecutionPolicy Bypass -File $Boundary -RenderDir $renderDir 2>&1 | Out-String)
    $m = [regex]::Match($pubOut, "([0-9]+) public-layer file")
    if (-not $m.Success -or [int]$m.Groups[1].Value -ne [int]$baseline.boundary.public_files)
    {
        Fail "public-layer file count does not match baseline ($($baseline.boundary.public_files))"
    }
    else { Ok "boundary public files = $($baseline.boundary.public_files)" }

    $probeOut = (& powershell -NoProfile -ExecutionPolicy Bypass -File $Boundary -RenderDir $renderDir -Layer probe 2>&1 | Out-String)
    $m = [regex]::Match($probeOut, "probe layer\): ([0-9]+) file")
    if (-not $m.Success -or [int]$m.Groups[1].Value -ne [int]$baseline.boundary.probe_files)
    {
        Fail "probe-layer file count does not match baseline ($($baseline.boundary.probe_files))"
    }
    else { Ok "boundary probe files = $($baseline.boundary.probe_files)" }
}

# --- 5. known-stale strings in entry docs --------------------------------
# Only entry docs are scanned: docs/ may legitimately keep historical
# snapshots (e.g. "at that time 12 assertions") as long as they are marked.
$entryDocs = @(
    (Join-Path $root "README.md"),
    (Join-Path $root "engine\source\runtime\render\README.md"),
    (Join-Path $root "engine\cmake\README.md")
)
$stalePatterns = @(
    "15 .{0,4}switch",
    "17 .{0,4}switch",
    "12 .{0,6}assertion",
    "27\+12",
    "27 public \+ 12 probe",
    "23 \+ 11",
    "23/11"
)
foreach ($doc in $entryDocs)
{
    if (-not (Test-Path -LiteralPath $doc)) { Fail "entry doc missing: $doc"; continue }
    $text = Get-Content -LiteralPath $doc -Raw -Encoding UTF8
    foreach ($pattern in $stalePatterns)
    {
        if ($text -match $pattern)
        {
            Fail "stale number pattern '$pattern' still present in $([System.IO.Path]::GetFileName($doc))"
        }
    }
}
Ok "entry docs contain none of the known-stale number patterns"

# --- 6. optional --scene result line -------------------------------------
if ($CheckScene -and (Test-Path -LiteralPath $Probe))
{
    $scene = Invoke-Native $Probe @("--scene")
    if ($scene.Code -ne 0) { Fail "--scene exited $($scene.Code)" }
    $m = [regex]::Match($scene.Text, "DAEDALUS_RESULT schema=1 check=scene ok=1 ([^\r\n]+)")
    if (-not $m.Success) { Fail "--scene did not emit a successful DAEDALUS_RESULT line" }
    else
    {
        $fields = @{}
        foreach ($pair in ($m.Groups[1].Value.Trim() -split " "))
        {
            $kv = $pair -split "=", 2
            if ($kv.Count -eq 2) { $fields[$kv[0]] = $kv[1] }
        }
        $expected = @{
            geometry = [int]$baseline.scene.default.geometry
            clear = [int]$baseline.scene.default.clear
            all_zero = [int]$baseline.scene.default.all_zero
            hues = [int]$baseline.scene.default.hues
            draws = [int]$baseline.scene.default.draws
            switches = [int]$baseline.scene.default.switches
            max_frames_behind = [int]$baseline.frame.max_frames_behind_immediate
            inv_violations = [int]$baseline.frame.invariant_violations
            out_of_order = [int]$baseline.frame.out_of_order
            # P1d: frame identity / fence timeout counters. They are the
            # machine-readable form of "the sync invariants held this run".
            frame_violations = [int]$baseline.scene.default.frame_violations
            fence_timeouts = [int]$baseline.scene.default.fence_timeouts
            # M6a: pass topology KPI (passes / distinct PSOs / explicit barriers).
            passes = [int]$baseline.scene.default.passes
            distinct = [int]$baseline.scene.default.distinct
            barriers = [int]$baseline.scene.default.barriers
            # P2c / M6b: material instances + PSO KPI.
            instances = [int]$baseline.scene.default.instances
            pso_created = [int]$baseline.scene.default.pso_created
            pso_cache_hits = [int]$baseline.scene.default.pso_cache_hits
            pso_used_never = [int]$baseline.scene.default.pso_used_never
            # P3 / RDG-lite: culled pass count + automatic-barrier 'before' self-check.
            culled = [int]$baseline.scene.default.culled
            dead_output = [int]$baseline.scene.default.dead_output
            mismatched = [int]$baseline.scene.default.mismatched
        }
        foreach ($key in $expected.Keys)
        {
            if (-not $fields.ContainsKey($key)) { Fail "scene result line is missing field '$key'" }
            elseif ([int]$fields[$key] -ne $expected[$key])
            {
                Fail "scene $key = $($fields[$key]), baseline = $($expected[$key])"
            }
        }
        Ok "scene DAEDALUS_RESULT matches baseline"
    }
}

Write-Host ""
if ($script:failures -ne 0)
{
    Write-Host "doc-numbers: $($script:failures) failure(s)"
    exit 1
}
Write-Host "doc-numbers: OK (baseline, probe output and entry docs agree)"
exit 0
