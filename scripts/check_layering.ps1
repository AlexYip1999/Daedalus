# Layer-direction check for the runtime sources.
#
# The RHI boundary check (engine/cmake/check_rhi_boundary.ps1) answers
# "does the public layer name a backend type?". It cannot answer the other
# half of the boundary question: "is a layer allowed to depend on that layer
# at all?". Before this script nothing enforced the direction of the layering
# from docs/engine-architecture-blueprint.md section 4.2 -- the rule lived in
# a document, and the tree slowly grew edges that the document forbids.
#
# Target dependency direction (blueprint section 4.2):
#
#   core       -> (nothing outside core)
#   frame      -> core
#   rhi        -> core
#   backend    -> core, rhi, its own backend directory
#   resource   -> core, rhi
#   renderer   -> core, frame, rhi
#   scene      -> core, frame, rhi, renderer, resource, host (host is deferred)
#   host       -> everything below it
#   probe/test -> everything (verification code must be able to reach anything)
#
# Every observed "from -> to" edge that is not allowed is a FAILURE. Two
# deferred edges are listed below with a defect id and the milestone that
# removes them. A deferred edge that stops being observed is ALSO a failure:
# an allowlist that nobody prunes turns into a permanent silent exemption,
# which is exactly the failure mode this script exists to prevent.
#
# NOTE: intentionally ASCII-only. Windows PowerShell 5.1 reads BOM-less
# files as ANSI; non-ASCII comments can be mangled into swallowing the next
# line. The Chinese explanation lives in engine/cmake/README.md.

param(
    [Parameter(Mandatory = $true)]
    [string]$RuntimeDir,

    [string]$AllowlistFile = ''
)

$ErrorActionPreference = 'Stop'

# ---------------------------------------------------------------------------
# A missing directory is a FAILURE, not a silent pass. Same rule as the RHI
# boundary check: "I could not find what I was told to check" must be loud.
# ---------------------------------------------------------------------------
if (-not (Test-Path $RuntimeDir)) {
    Write-Host "[layering] FAILED: runtime dir not found: $RuntimeDir"
    exit 1
}
# Work in absolute paths everywhere: a relative -RuntimeDir made the
# "substring out the prefix" below produce garbage, which is a silent pass.
$RuntimeDir = [System.IO.Path]::GetFullPath($RuntimeDir)

$requiredDirs = @(
    'core',
    'frame',
    'window',
    'input',
    'render\rhi',
    'render\renderer',
    'render\scene',
    'render\resource',
    'render\probe'
)
foreach ($d in $requiredDirs) {
    if (-not (Test-Path (Join-Path $RuntimeDir $d))) {
        Write-Host ("[layering] FAILED: expected layer directory missing: {0}" -f $d)
        Write-Host "[layering] If the layout moved, update this script's table."
        exit 1
    }
}

# ---------------------------------------------------------------------------
# Source layer classification. Keep this in one function: a second copy of
# the mapping would drift from this one.
# ---------------------------------------------------------------------------
function Get-Layer([string]$relativePath) {
    $p = $relativePath -replace '/', '\'
    if ($p -match '\\rhi\\d3d12\\' -or $p -match '\\rhi\\vulkan\\') { return 'backend' }
    if ($p -match '^core\\') { return 'core' }
    if ($p -match '^frame\\') { return 'frame' }
    if ($p -match '^render\\rhi\\') { return 'rhi' }
    if ($p -match '^render\\renderer\\') { return 'renderer' }
    if ($p -match '^render\\scene\\') { return 'scene' }
    if ($p -match '^render\\resource\\') { return 'resource' }
    if ($p -match '^render\\probe\\') { return 'probe' }
    if ($p -match '^window\\' -or $p -match '^input\\' -or $p -match '^context\\') { return 'host' }
    return 'other'
}

# Backend directories may not include each other: D3D12 and Vulkan are two
# independent implementations of the same public interface. One vendor
# reaching into the other's private header is how a "backend abstraction"
# silently becomes a translation layer between two live APIs.
function Get-Vendor([string]$relativePath) {
    $p = $relativePath -replace '/', '\'
    if ($p -match '\\rhi\\d3d12\\') { return 'd3d12' }
    if ($p -match '\\rhi\\vulkan\\') { return 'vulkan' }
    return 'none'
}

$allowedTargets = @{
    'core'     = @()
    'frame'    = @('core')
    'rhi'      = @('core')
    'backend'  = @('core', 'rhi')
    'resource' = @('core', 'rhi')
    'renderer' = @('core', 'frame', 'rhi')
    'scene'    = @('core', 'frame', 'rhi', 'renderer', 'resource', 'host')
    'host'     = @('core', 'frame', 'rhi', 'renderer', 'scene', 'resource', 'window', 'input')
    'probe'    = @('*')
}

# Deferred edges: id + why + which milestone removes it.
# Format: "from -> to|id|reason"
#
# P1a removed the "frame -> renderer" entry: the queue is now a template in
# frame/frame_queue.hpp and FramePacket lives in render/renderer/. The
# stale-entry check below would have failed if this line had been left in
# (it did, on the first build after the split -- the guard works).
# P5b removed the last deferred edge: `scene -> host` no longer exists because
# content no longer constructs the window/render context (the host owns the
# window and only hands over a native handle + actual size). The allowlist is
# now empty ON PURPOSE -- the stale-entry guard below keeps it honest.
$defaultDeferred = @()

if ($AllowlistFile -ne '') {
    if (-not (Test-Path $AllowlistFile)) {
        Write-Host ("[layering] FAILED: allowlist file not found: {0}" -f $AllowlistFile)
        exit 1
    }
    $deferredLines = [System.IO.File]::ReadAllLines($AllowlistFile) |
        Where-Object { $_.Trim() -ne '' -and -not $_.Trim().StartsWith('#') }
} else {
    $deferredLines = $defaultDeferred
}

$deferred = @{}
foreach ($line in $deferredLines) {
    $parts = $line.Split('|')
    if ($parts.Count -lt 2) {
        Write-Host ("[layering] FAILED: malformed deferred edge: {0}" -f $line)
        exit 1
    }
    $deferred[$parts[0].Trim()] = $true
}

# ---------------------------------------------------------------------------
# Scan every runtime source file for '#include "runtime/..."' edges.
# ---------------------------------------------------------------------------
$sourceRoot = Split-Path -Parent $RuntimeDir
$files = Get-ChildItem -Path $RuntimeDir -Recurse -File -Include '*.hpp', '*.cpp', '*.inl', '*.h' |
    Where-Object { $_.FullName -notmatch '\\3rdparty\\' }

$violations = @()
$observedEdges = @{}
$scanned = 0

foreach ($file in $files) {
    $relative = $file.FullName.Substring($RuntimeDir.Length).TrimStart('\', '/')
    $from = Get-Layer $relative
    if ($from -eq 'other') { continue }
    $scanned++

    $lines = [System.IO.File]::ReadAllLines($file.FullName)
    for ($i = 0; $i -lt $lines.Count; $i++) {
        $line = $lines[$i]
        if ($line -match '^\s*//') { continue }

        # Two include shapes matter:
        #   #include "runtime/render/rhi/d3d12/..."  (project-root relative)
        #   #include "../../render/rhi/vulkan/..."   (file-relative)
        # The second shape is what a "just one header" edit produces, and it
        # is exactly what a naive prefix scan misses.
        $includeMatch = [regex]::Match($line, '#include\s+"([^"]+)"')
        if (-not $includeMatch.Success) { continue }
        $inc = $includeMatch.Groups[1].Value

        $to = 'external'
        if ($inc.StartsWith('runtime/')) {
            $to = Get-Layer ($inc.Substring('runtime/'.Length))
        } elseif ($inc.Contains('/') -or $inc.Contains('\')) {
            # File-relative include: resolve it against the including file.
            $resolved = $inc -replace '/', '\'
            $target = Join-Path (Split-Path -Parent $file.FullName) $resolved
            $normalized = [System.IO.Path]::GetFullPath($target)
            if ($normalized.StartsWith($sourceRoot)) {
                $to = Get-Layer ($normalized.Substring($sourceRoot.Length))
            }
        }
        if ($to -eq 'external' -or $to -eq 'other') { continue }

        # Same-layer includes are fine (a layer's own headers).
        if ($from -eq $to) {
            if ($from -eq 'backend') {
                $vFrom = Get-Vendor $relative
                $vTo = Get-Vendor $to
                if ($vFrom -ne 'none' -and $vTo -ne 'none' -and $vFrom -ne $vTo) {
                    $violations += [PSCustomObject]@{
                        File = $relative
                        Line = ($i + 1)
                        Edge = "$vFrom -> $vTo"
                        Text = $line.Trim()
                    }
                }
            }
            continue
        }

        # A public layer must never include a backend private header, however
        # it spells the path. The RHI boundary check catches the project-root
        # spelling; this catches the relative one.
        if ($to -eq 'backend' -and $from -ne 'backend' -and $from -ne 'probe') {
            $violations += [PSCustomObject]@{
                File = $relative
                Line = ($i + 1)
                Edge = "$from -> backend"
                Text = $line.Trim()
            }
        }

        if ($from -eq 'probe' -or $to -eq 'probe') { continue }

        $edgeKey = "$from -> $to"
        $observedEdges[$edgeKey] = $true

        if ($deferred.ContainsKey($edgeKey)) { continue }

        $allowed = $allowedTargets[$from]
        if ($allowed -contains '*') { continue }
        if ($allowed -contains $to) { continue }

        $violations += [PSCustomObject]@{
            File = $relative
            Line = ($i + 1)
            Edge = $edgeKey
            Text = $line.Trim()
        }
    }
}

# A deferred edge that no longer exists must be removed from the list. An
# unpruned exemption is a silent hole; failing on it is what keeps the list
# honest after the fix lands.
foreach ($edge in $deferred.Keys) {
    if (-not $observedEdges.ContainsKey($edge)) {
        $violations += [PSCustomObject]@{
            File = '<allowlist>'
            Line = 0
            Edge = $edge
            Text = 'deferred edge no longer exists -- remove it from the allowlist'
        }
    }
}

if ($violations.Count -gt 0) {
    Write-Host ""
    Write-Host "[layering] FAILED: dependency direction violated"
    Write-Host "[layering] Allowed direction is defined in docs/engine-architecture-blueprint.md section 4.2."
    Write-Host ""
    foreach ($v in $violations) {
        Write-Host ("  {0}({1}) [{2}] {3}" -f $v.File, $v.Line, $v.Edge, $v.Text)
    }
    Write-Host ""
    Write-Host ("[layering] {0} violation(s)." -f $violations.Count)
    exit 1
}

Write-Host ("[layering] OK: {0} file(s) scanned, dependency direction holds ({1} deferred edge(s))" -f $scanned, $deferred.Count)
exit 0
