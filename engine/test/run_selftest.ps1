# rhi_probe --selftest 的校验脚本.
#
# 作用：确认后端里的"误用检测"真的会报错，且报错文本里带调用点（文件:行号）。
#
# 为什么需要它：那些防御性报错如果从未被触发过，就是未经验证的代码。
# 一条从未失败过的检查不能算检查 —— 边界检查（check_rhi_boundary.ps1）
# 就踩过同一个坑：它因为找不到 rg/grep 而静默失效了很久。
#
# NOTE: ASCII-only on purpose. Windows PowerShell 5.1 reads BOM-less files as
# ANSI, so non-ASCII comments can be mangled and swallow the following line.
# See engine/cmake/README.md for the full story.

param(
    [Parameter(Mandatory = $true)]
    [string]$Probe
)

$ErrorActionPreference = 'Stop'

if (-not (Test-Path $Probe)) {
    Write-Host "[selftest] probe executable not found: $Probe"
    exit 1
}

$stdoutFile = Join-Path $env:TEMP 'Daedalus_rhi_selftest_out.txt'
$stderrFile = Join-Path $env:TEMP 'Daedalus_rhi_selftest_err.txt'

# PowerShell 5.1 cannot capture a native command's stderr separately while
# keeping exit codes intact, so redirect at the process level with cmd.exe.
$cmdLine = '"{0}" --selftest > "{1}" 2> "{2}"' -f $Probe, $stdoutFile, $stderrFile
& cmd.exe /c $cmdLine
$probeExit = $LASTEXITCODE

if (-not (Test-Path $stderrFile)) {
    Write-Host "[selftest] FAILED: no stderr captured (probe crashed before reporting?)"
    exit 1
}

$stderrText = [System.IO.File]::ReadAllText($stderrFile)
$stdoutText = [System.IO.File]::ReadAllText($stdoutFile)

Write-Host "--- probe stdout ---"
Write-Host $stdoutText.TrimEnd()
Write-Host "--- probe stderr (expected diagnostics) ---"
Write-Host $stderrText.TrimEnd()
Write-Host "-------------------------------------------"
Write-Host ""

# Each expectation is a substring that must appear in stderr.
$expected = @(
    @{ Name = 'End() without Begin()';        Needle = 'MISUSE: End() called without Begin()' }
    @{ Name = 'Begin() called twice';         Needle = 'MISUSE: Begin() called twice without End()' }
    @{ Name = 'forgot End() at EndFrame';     Needle = 'still recording at EndFrame' }
    @{ Name = 'forgot End() auto-closed';     Needle = 'Closing it for you' }
    @{ Name = 'diagnostic carries call site'; Needle = 'd3d12_command_list.cpp(' }
    @{ Name = 'renderer: unclosed pass at EndFrame'; Needle = "[renderer] EndFrame('renderer-misuse'): a pass is still open" }
    @{ Name = 'renderer: unclosed pass at Shutdown'; Needle = "[renderer] Shutdown('renderer-misuse'): a pass is still open" }
    # Case 6: IsMeshValid must actually flip. An always-true implementation
    # looks identical to a correct one -- so the handshake here is the three
    # digits (empty / created / destroyed), not just the word OK.
    @{ Name = 'IsMeshValid: lifetime flips correctly'; Needle = 'IsMeshValid: empty=1 created=1 destroyed=1 -> OK' }
    # Case 7: SetRenderMode must accept the pre-init call and refuse the
    # post-init one. Three digits again, because BOTH failure shapes are
    # invisible otherwise: a guard that never refuses looks identical to a
    # correct one, and so does a guard that broke the pre-init path.
    @{ Name = 'SetRenderMode guard: pre-init ok, post-init refused'; Needle = 'SetRenderMode guard: accepted_pre_init=1 rejected_without_window=1 refused_post_init=1 -> OK' }
    # Case 8: Threaded init destroyed WITHOUT Shutdown() must not terminate.
    #
    # Two things are asserted, and both matter:
    #   threaded_init=1 -- the test actually created a render thread. If this
    #     were 0 the case would have verified nothing (no thread to leak) yet
    #     still "passed" by not crashing.
    #   no_terminate=1  -- hardcoded, and that is honest: the failure mode of
    #     this defect is a PROCESS-LEVEL abort in ~Thread, so reaching this
    #     line at all IS the evidence. The needle exists so the runner can
    #     tell "case 8 ran" from "case 8 was removed".
    @{ Name = 'destructor stops the render thread (no terminate)'; Needle = 'destructor stops the render thread: threaded_init=1 no_terminate=1 -> OK' }
    # Case 9: a second Initialize must be REFUSED. Both flags matter: the
    # Renderer one and the EngineRenderContext one guard different leaks
    # (a skipped DestroyAll vs. an overwritten m_device).
    @{ Name = 're-entrant Initialize is refused'; Needle = 're-entrant Initialize refused: renderer=1 context=1 -> OK' }
)

$failed = @()
foreach ($e in $expected) {
    if ($stderrText.Contains($e.Needle)) {
        Write-Host ("  [OK]   {0}" -f $e.Name)
    } else {
        Write-Host ("  [FAIL] {0}  (missing: '{1}')" -f $e.Name, $e.Needle)
        $failed += $e.Name
    }
}

# Negative expectations: things that must NOT happen.
#
# Regression guard for a real, hard-to-diagnose bug that this self test caught.
#
# First implementation kept one ID3D12GraphicsCommandList alive per frame slot
# and Reset() it every frame. ID3D12CommandAllocator::Reset() only returns
# E_FAIL when "there is an actively recording command list referencing the
# command allocator" (MS docs). So ANY misuse that left the list open
# (End() before Begin(), or Begin() without End()) permanently bricked that
# slot's allocator: every later frame using the slot failed with
# 0x80004005 while the device was perfectly healthy
# (GetDeviceRemovedReason() == S_OK) and nothing pointed at the real cause.
#
# The fix was structural: create the command list on demand in GetCommandList()
# and release it in EndFrame(), so the allocator<->list binding never survives
# a frame boundary. These assertions lock that in.
$forbidden = @(
    @{ Name = 'no allocator Reset failure (misuse left device usable)'; Needle = 'CommandAllocator::Reset' }
    @{ Name = 'no command list Reset failure';                          Needle = 'CommandList::Reset' }
    @{ Name = 'no CreateCommandList failure';                           Needle = 'CreateCommandList' }
    @{ Name = 'no HRESULT failures';                                    Needle = 'hr=0x' }
)

foreach ($f in $forbidden) {
    if ($stderrText.Contains($f.Needle)) {
        Write-Host ("  [FAIL] {0}  (found forbidden text: '{1}')" -f $f.Name, $f.Needle)
        $failed += $f.Name
    } else {
        Write-Host ("  [OK]   {0}" -f $f.Name)
    }
}

# The probe itself must still exit cleanly: misuse is reported, not fatal.
#
# This is a DELIBERATE contract, and it is why case 6's assertion does not
# simply make the probe return 1 on any failure. The probe has two exit codes
# with different meanings:
#     misuse reported as expected      -> 0   (cases 1-5, asserted right here)
#     the probe's OWN assertion failed -> 1   (case 6, IsMeshValid lifetime)
# Conflating them would make "misuse was detected" look like a failure.
if ($probeExit -ne 0) {
    Write-Host ("  [FAIL] probe exit code was {0}, expected 0" -f $probeExit)
    $failed += 'probe exit code'
} else {
    Write-Host "  [OK]   probe exit code 0 (misuse is reported, not fatal)"
}

Write-Host ""
if ($failed.Count -gt 0) {
    Write-Host ("[selftest] FAILED: {0} expectation(s) not met" -f $failed.Count)
    exit 1
}

$total = $expected.Count + $forbidden.Count + 1
Write-Host ("[selftest] OK: all {0} assertions passed" -f $total)
exit 0
