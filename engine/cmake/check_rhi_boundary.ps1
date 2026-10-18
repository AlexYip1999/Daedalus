# RHI abstraction boundary check.
#
# Two layers, two different rules:
#
#   LAYER "renderer" (default)
#     Files under render/rhi/ that are NOT in the d3d12/ or vulkan/
#     subdirectories, plus every file under render/renderer/.
#     Rule: NO backend type at all, and no backend headers.
#
#   LAYER "probe"  (-Layer probe)
#     Files under render/probe/.
#     Rule: backend CONTAINER types may be named (ID3D12Device,
#     ID3D12GraphicsCommandList, IDXGIAdapter, ...) because probes exist to
#     interrogate the driver directly -- but RAW BACKEND API CALLS are
#     forbidden (device->CreateCommittedResource(...),
#     list->ResourceBarrier(...), factory->EnumAdapters(...)).
#     Everything a probe does to a resource must go through the RHI.
#
#     Why the weaker rule is still worth enforcing: a probe that calls the
#     raw API stops testing the RHI and starts testing D3D12. It would pass
#     while the RHI itself is broken -- a check that cannot fail usefully.
#
# NOTE ON PATHS: these were written as function/render/... before the
# directory reorganisation that removed the function/ level. They are kept
# current because a stale path here would make the check scan NOTHING --
# which is exactly the failure mode this whole file exists to prevent.
#
# Why this check exists:
#   The strategy "fix the abstraction boundary now, decide the abstraction
#   mechanism later" only works if the boundary actually holds. Good
#   intentions do not hold it: adding one ID3D12Resource* parameter while
#   writing D3D12 code is far too natural. Making it a build-time failure is
#   what turns the boundary into a fact.
#
# NOTE: This file is intentionally ASCII-only.
#   Windows PowerShell 5.1 reads BOM-less files as ANSI, so non-ASCII comments
#   get mangled and can silently swallow the following line into a comment.
#   That failure mode makes the check useless (or explosive). Keep it ASCII.
#   The Chinese explanation lives in engine/cmake/README.md.

param(
    [Parameter(Mandatory = $true)]
    [string]$RenderDir,

    [ValidateSet('renderer', 'probe', 'test')]
    [string]$Layer = 'renderer',

    # Test-layer root (engine/test). Only required when -Layer test.
    [string]$TestDir = '',

    # Count baselines (P1a boundary v2).
    #
    # WHY COUNTS ARE PART OF THE CHECK: every rule above is a per-line rule.
    # Deleting a file, or moving it out of the scanned tree, makes the check
    # pass while covering less. A count baseline turns "the check scanned
    # fewer files" into a build failure. -1 disables the comparison (used when
    # running the script by hand).
    [int]$ExpectedPublicFiles = -1,
    [int]$ExpectedProbeFiles = -1,
    [int]$ExpectedTestFiles = -1
)

$ErrorActionPreference = 'Stop'

# ---------------------------------------------------------------------------
# A missing directory is a FAILURE, not a silent pass.
#
# This used to `exit 0` after printing one line. That turned a stale path --
# exactly what the directory reorganisation produced -- into a check that
# scanned nothing while reporting success. It is mounted on an ALL target, so
# the build went green and the boundary was unguarded.
#
# The rule: a check that cannot fail is not a check. "I could not find what I
# was told to check" is the loudest possible failure, so it must be loud.
# ---------------------------------------------------------------------------
if (-not (Test-Path $RenderDir)) {
    Write-Host "[boundary] FAILED: render dir not found: $RenderDir"
    Write-Host "[boundary] A missing directory means this check would verify NOTHING."
    Write-Host "[boundary] If the layout moved, update Daedalus_RENDER_DIR in"
    Write-Host "[boundary] engine/source/runtime/CMakeLists.txt."
    exit 1
}

if ($Layer -eq 'probe' -or $Layer -eq 'test') {
    # ------------------------------------------------------------------
    # Probe / test layer: container types allowed, raw API calls forbidden.
    #
    # engine/test is scanned with the same rule as render/probe since P1a
    # boundary v2. A test that calls the raw backend API stops testing the
    # engine and starts testing the driver -- the same failure mode as a
    # probe that does it. `rhi_clear` / `rhi_probe` are the executable
    # acceptance harness, so they belong inside the boundary.
    # ------------------------------------------------------------------
    if ($Layer -eq 'test') {
        if ($TestDir -eq '') {
            Write-Host "[boundary] FAILED: -Layer test requires -TestDir"
            exit 1
        }
        if (-not (Test-Path $TestDir)) {
            Write-Host ("[boundary] FAILED: test dir not found: {0}" -f $TestDir)
            Write-Host "[boundary] A missing directory means this check would verify NOTHING."
            exit 1
        }
        $scanDir = $TestDir
    } else {
        $scanDir = Join-Path $RenderDir 'probe'
        if (-not (Test-Path $scanDir)) {
            Write-Host "[boundary] no probe directory to check"
            exit 0
        }
    }

    $candidates = Get-ChildItem -Path $scanDir -Recurse -File -Include '*.hpp', '*.cpp', '*.h', '*.inl'
    if ($candidates.Count -eq 0) {
        Write-Host ("[boundary] no {0}-layer files to check" -f $Layer)
        exit 0
    }

    # A per-line type-name match does NOT work here, and it is worth recording
    # why: the obvious rule "flag the line if it contains ID3D12 AND a method
    # call" misses the actual abuse, because a call like
    #       raw->CreateCommittedResource(...)
    # contains no type name at all. The type was named on an earlier line.
    #
    # So instead: pass 1 collects the names of locals declared with a backend
    # type, pass 2 reports method calls on those names. With invalidation on
    # assignment so a name cannot be laundered by rebinding it to an RHI object.
    #
    # NOTE: this list had only D3D12/DXGI entries until the Vulkan backend
    # landed, which meant a probe could call vkQueueSubmit directly and the
    # check would stay silent. A one-sided check is the same failure mode as
    # no check.
    #
    # Vulkan handles are pointer typedefs, so the same "*" declaration shape
    # works: `VkDevice dev` is really `VkDevice_T*`. `vkFoo(...)` free-function
    # calls are caught separately below, since they have no receiver at all.
    $declPattern = '^\s*(?:const\s+)?(ID3D12[A-Za-z]*|IDXGI[A-Za-z]*|IDxc[A-Za-z]*|Vk[A-Za-z]+|PFN_vk[A-Za-z]+)\s*(\*+)\s*([A-Za-z_][A-Za-z0-9_]*)\s*(?:=|;|\{|,|\))'
    $callPattern = '([A-Za-z_][A-Za-z0-9_]*)\s*(?:->|\.)\s*([A-Za-z_][A-Za-z0-9_]*)\s*\('
    $freeCallPattern = '\b(vk[A-Z][A-Za-z0-9_]*)\s*\('

    $violations = @()
    foreach ($file in $candidates) {
        $lines = [System.IO.File]::ReadAllLines($file.FullName)
        $rel = $file.FullName
        if ($rel.StartsWith((Get-Location).Path)) {
            $rel = $rel.Substring((Get-Location).Path.Length + 1)
        }

        # pass 1: which local names hold a backend handle?
        $backendNames = @{}
        for ($i = 0; $i -lt $lines.Count; $i++) {
            $code = $lines[$i] -replace '//.*$', ''
            if ($lines[$i] -match '^\s*//') { continue }

            foreach ($m in [regex]::Matches($code, $declPattern)) {
                $backendNames[$m.Groups[3].Value] = ($i + 1)
            }
        }

        # pass 2: any method call on one of them is a raw backend call
        for ($i = 0; $i -lt $lines.Count; $i++) {
            $code = $lines[$i] -replace '//.*$', ''
            if ($lines[$i] -match '^\s*//') { continue }

            foreach ($m in [regex]::Matches($code, $callPattern)) {
                $recv = $m.Groups[1].Value
                if (-not $backendNames.ContainsKey($recv)) { continue }

                # skip the declaration line itself
                if ($backendNames[$recv] -eq ($i + 1)) { continue }

                $violations += [PSCustomObject]@{
                    File    = $rel
                    Line    = ($i + 1)
                    Kind    = ("raw call on '{0}' (backend handle declared at line {1})" -f $recv, $backendNames[$recv])
                    Content = $lines[$i].Trim()
                }
            }
        }

        # pass 2b: Vulkan's API is free functions (vkCreateInstance,
        # vkQueueSubmit...), so there is no receiver to track. Flag them
        # directly -- but NOT on a declaration line, because naming a function
        # pointer type (PFN_vkCreateInstance pfn) is not a call.
        #
        # This pass runs even when pass 1 found no handle locals. That matters:
        # a probe could call vkCreateInstance with no Vk* local at all, and the
        # earlier "if ($backendNames.Count -eq 0) { continue }" short-circuit
        # would have skipped the file entirely.
        for ($i = 0; $i -lt $lines.Count; $i++) {
            if ($lines[$i] -match '^\s*//') { continue }
            $code = $lines[$i] -replace '//.*$', ''
            if ($code -match '^\s*using\s+PFN_') { continue }

            foreach ($m in [regex]::Matches($code, $freeCallPattern)) {
                $violations += [PSCustomObject]@{
                    File    = $rel
                    Line    = ($i + 1)
                    Kind    = ("raw Vulkan free-function call '{0}'" -f $m.Groups[1].Value)
                    Content = $lines[$i].Trim()
                }
            }
        }
    }

    if ($violations.Count -gt 0) {
        Write-Host ""
        Write-Host ("[boundary] FAILED: {0} layer calls the raw backend API" -f $Layer)
        Write-Host "[boundary] Probes/tests may name backend types, but every resource operation"
        Write-Host "[boundary] must go through the RHI -- otherwise the probe tests D3D12"
        Write-Host "[boundary] instead of testing the RHI."
        Write-Host ""
        foreach ($v in $violations) {
            Write-Host ("  {0}({1}) [{2}] {3}" -f $v.File, $v.Line, $v.Kind, $v.Content)
        }
        Write-Host ""
        exit 1
    }

    $expected = -1
    if ($Layer -eq 'test') { $expected = $ExpectedTestFiles } else { $expected = $ExpectedProbeFiles }
    if ($expected -ge 0 -and $candidates.Count -ne $expected) {
        Write-Host ("[boundary] FAILED: {0} layer has {1} file(s); the baseline says {2}" -f `
            $Layer, $candidates.Count, $expected)
        Write-Host "[boundary] Adding/removing/moving a file must update the baseline in"
        Write-Host "[boundary] engine/source/runtime/CMakeLists.txt (and engine/test/baseline.json)."
        exit 1
    }

    Write-Host ("[boundary] OK ({0} layer): {1} file(s) checked, no raw backend calls" -f $Layer, $candidates.Count)
    exit 0
}

# ----------------------------------------------------------------------
# Renderer layer: no backend types at all.
# ----------------------------------------------------------------------
$candidates = @()

$rhiDir = Join-Path $RenderDir 'rhi'
if (Test-Path $rhiDir) {
    $candidates += Get-ChildItem -Path $rhiDir -Recurse -File -Include '*.hpp', '*.cpp' |
        Where-Object { $_.DirectoryName -notmatch '\\(d3d12|vulkan)(\\|$)' }
}

$rendererDir = Join-Path $RenderDir 'renderer'
if (Test-Path $rendererDir) {
    $candidates += Get-ChildItem -Path $rendererDir -Recurse -File -Include '*.hpp', '*.cpp', '*.h', '*.inl'
}

# frame/ —— 第 21 轮从 render/renderer/ 提出来的那一层。
#
# WHY THIS IS NOT OPTIONAL:
# `frame_packet.{hpp,cpp}` 原来住在 render/renderer/ 下，所以被上面那行
# 覆盖着。第 21 轮把它移到 runtime/frame/ —— 移动之后
# **它就不在任何检查范围内了**：实测公共层文件数从 27 掉到 25。
#
# 一个"因为搬家而掉出检查范围"的文件，与一个从未被检查过的文件，
# 后果完全一样 —— 而那正是 D10 那个缺陷的形状（scene/ 与 resource/
# 当时也没在列表里，于是 35 个被检查、4 个被静默跳过）。
#
# 所以：**移动文件时必须同步移动它的检查覆盖范围**，并且目录找不到时
# 要**说出来**，而不是静默跳过。
$frameDir = Join-Path (Join-Path $RenderDir '..') 'frame'
if (Test-Path $frameDir) {
    $candidates += Get-ChildItem -Path $frameDir -Recurse -File -Include '*.hpp', '*.cpp', '*.h', '*.inl'
} else {
    Write-Host "[boundary] WARNING: frame/ not found at $frameDir -- its files are NOT checked."
}

# scene/ and resource/ belong on this list too.
#
# WHY THEY WERE MISSING (and why that mattered):
# this script is the project's whole defence for "backend types never reach
# public code", and it was checking 35 files while silently skipping these
# four. Writing `ID3D12Device*` inside scene_context.cpp would have kept BOTH
# check targets green -- the abstraction boundary was unguarded, not clean.
# (2026-10 architecture audit, defect D10.)
#
# They should follow the same rule as renderer/: scene/ is one of the layers
# above rhi, and resource/ is its sibling. Both were verified clean before
# being added here, so this is coverage, not a behaviour change.
$extraDirs = @('scene', 'resource')
foreach ($name in $extraDirs) {
    $dir = Join-Path $RenderDir $name
    if (Test-Path $dir) {
        $candidates += Get-ChildItem -Path $dir -Recurse -File -Include '*.hpp', '*.cpp', '*.h', '*.inl'
    }
}

# P5a: input/ is host-layer public code too (runtime/input, a sibling of frame/).
# If it included platform or backend headers, "content receives an OS-neutral input
# snapshot" would only be a claim. It lives one level above render/, so it needs its
# own path -- the same trap as the frame/ move in round 21.
$inputDir = Join-Path (Join-Path $RenderDir '..') 'input'
if (Test-Path $inputDir) {
    $candidates += Get-ChildItem -Path $inputDir -Recurse -File -Include '*.hpp', '*.cpp', '*.h', '*.inl'
} else {
    Write-Host "[boundary] WARNING: input/ not found at $inputDir -- its files are NOT checked."
}
if ($candidates.Count -eq 0) {
    Write-Host "[boundary] no public-layer files to check"
    exit 0
}

# Forbidden patterns.
#   ID3D12 / D3D12_    -> D3D12 backend types
#   Vk[A-Z] / VK_[A-Z] -> Vulkan types and constants
#   IDXGI / DXGI_      -> DXGI types
#   #include <d3d12... -> backend headers
$patterns = @(
    @{ Name = 'D3D12';           Regex = 'ID3D12|\bD3D12_[A-Z]' }
    @{ Name = 'Vulkan';          Regex = '\bVk[A-Z]|\bVK_[A-Z]' }
    @{ Name = 'DXGI';            Regex = 'IDXGI|\bDXGI_[A-Z]' }
    @{ Name = 'backend-include'; Regex = '#\s*include\s*[<"](d3d12|dxgi|vulkan|d3d12sdklayers)' }
)

$violations = @()

foreach ($file in $candidates) {
    $lineNumber = 0
    foreach ($line in [System.IO.File]::ReadAllLines($file.FullName)) {
        $lineNumber++

        # Strip comments before matching: mentioning a backend type inside an
        # explanatory comment is legitimate. Only real code counts.
        $code = $line
        if ($code -match '^\s*//') { continue }
        $code = $code -replace '//.*$', ''

        foreach ($p in $patterns) {
            if ($code -match $p.Regex) {
                $rel = $file.FullName
                if ($rel.StartsWith((Get-Location).Path)) {
                    $rel = $rel.Substring((Get-Location).Path.Length + 1)
                }
                $violations += [PSCustomObject]@{
                    File    = $rel
                    Line    = $lineNumber
                    Kind    = $p.Name
                    Content = $line.Trim()
                }
                break
            }
        }
    }
}

if ($violations.Count -gt 0) {
    Write-Host ""
    Write-Host "[boundary] FAILED: backend types leaked into the RHI public layer"
    Write-Host "[boundary] The public layer (rhi/*.hpp, rhi/*.cpp, renderer/**) must not"
    Write-Host "[boundary] reference ID3D12*/D3D12_*/Vk*/VK_*/IDXGI*, nor include backend headers."
    Write-Host ""
    foreach ($v in $violations) {
        Write-Host ("  {0}({1}) [{2}] {3}" -f $v.File, $v.Line, $v.Kind, $v.Content)
    }
    Write-Host ""
    Write-Host ("[boundary] {0} violation(s). Move the code into the backend directory," -f $violations.Count)
    Write-Host "[boundary] or express it with RHI handles / descriptors / enums instead."
    Write-Host ""
    exit 1
}

if ($ExpectedPublicFiles -ge 0 -and $candidates.Count -ne $ExpectedPublicFiles) {
    Write-Host ("[boundary] FAILED: public layer has {0} file(s); the baseline says {1}" -f `
        $candidates.Count, $ExpectedPublicFiles)
    Write-Host "[boundary] Adding/removing/moving a file must update the baseline in"
    Write-Host "[boundary] engine/source/runtime/CMakeLists.txt (and engine/test/baseline.json)."
    exit 1
}

Write-Host ("[boundary] OK: {0} public-layer file(s) checked, no backend types leaked" -f $candidates.Count)
exit 0
