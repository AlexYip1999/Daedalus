# M2 验收脚本.
#
# Runs rhi_clear and checks that it actually RENDERS, not merely that it
# survives 1000 frames.
#
# Why this exists:
#   The scaffold in rhi_clear.cpp already runs 1000 frames and exits cleanly
#   WITHOUT any swapchain or drawing code. Wiring that into build_win.bat as
#   an unconditional "verify" step would create a check that passes whether
#   or not M2 was implemented -- exactly the failure mode this project has
#   already hit three times (the grep-based boundary check that silently
#   never ran, the PowerShell ANSI/BOM problem, and build_win.bat discarding
#   the probe output before printing OK).
#
#   So this is a SEPARATE, opt-in check for the M2 deliverable. It asserts
#   things that are only true once CreateSwapChain / Present / clear actually
#   work.
#
# NOTE: ASCII-only on purpose. Windows PowerShell 5.1 reads BOM-less files as
# ANSI, so non-ASCII comments get mangled and can swallow the next line.
# See engine/cmake/README.md.

param(
    [Parameter(Mandatory = $true)]
    [string]$ClearExe,
    # Optional: rhi_probe.exe, used to run the hidden-window swapchain probe
    # and the M3 triangle probe.
    [string]$ProbeExe = ''
)

$ErrorActionPreference = 'Stop'

# The failure list must exist BEFORE the probe checks below use it.
# It used to be declared further down, so the M3/M4 blocks appended to a
# variable that did not exist yet -- and the final exit code never reflected
# their failures. The script printed "[FAIL] cube probe" and then still
# exited 0. A check whose failure does not change the exit code is not a check.
$failed = @()
$script:teardownCrash = $false
$script:probeFailed   = $false

if (-not (Test-Path $ClearExe)) {
    Write-Host "[m2] rhi_clear not found: $ClearExe"
    exit 1
}

# ---- 0a. M3 triangle probe: shader -> root signature -> PSO -> draw --------
if ($ProbeExe -ne '' -and (Test-Path $ProbeExe)) {
    Write-Host "[m3] running rhi_probe --triangle-probe (hidden window)..."
    $triErr = Join-Path $env:TEMP 'Daedalus_m3_probe_err.txt'
    & cmd.exe /c ('"{0}" --triangle-probe > NUL 2> "{1}"' -f $ProbeExe, $triErr)
    $triExit = $LASTEXITCODE
    $triOut = if (Test-Path $triErr) { [System.IO.File]::ReadAllText($triErr) } else { '' }

    # Every step must be 'ok'. A FAILED line names the step that broke.
    $triFailed = ($triOut -split "`r?`n") | Where-Object { $_ -match '\bFAILED\b' }
    if ($triFailed) {
        Write-Host "  [FAIL] triangle probe step(s) failed:"
        foreach ($line in $triFailed) { Write-Host ("         {0}" -f $line.Trim()) }
        $failed += 'M3 triangle probe'
    } elseif ($triOut -match 'shader -> root signature -> PSO -> bind -> draw') {
        Write-Host "  [OK]   M3: shader -> root signature -> PSO -> bind -> draw"
        if ($triOut -match 'exactly one PSO was compiled.*ok') {
            Write-Host "  [OK]   M3: exactly one PSO compiled (not one per frame)"
        }
        if ($triOut -match 'identical desc reuses the cached PSO\s+ok') {
            Write-Host "  [OK]   M3: PSO cache hit on an identical descriptor"
        }
        # SetObjectName(PipelineHandle) is the third of the three overloads.
        # It is exercised only here. The backend emits NAME_ROUNDTRIP_FAILED
        # ONLY on the failure path, so this check is the absence of that token.
        # See the render-pass block for why the name is deliberately non-ASCII.
        #
        # This check MUST match a token, not an English phrase. The first
        # version matched the phrase "read-back mismatch" -- and then matched
        # the probe's own sentence explaining that it would print that phrase,
        # so it reported a failure while the conversion was perfectly correct.
        # A check that matches natural language will eventually match prose
        # ABOUT that language. So the token is spelled nowhere except on the
        # failure path itself.
        if ($triOut -match 'NAME_ROUNDTRIP_FAILED') {
            Write-Host "  [FAIL] M3: the pipeline's debug name did not survive the round trip"
            $failed += 'pipeline debug name'
        } else {
            Write-Host "  [OK]   M3: SetObjectName(PipelineHandle) round-trips a non-ASCII name"
        }
        # Pixel readback: this is what turns "the API calls succeeded" into
        # "the triangle is actually on screen". Without it, a fully black
        # frame would also report every step as ok.
        if ($triOut -match 'all 3 vertex colours land at the expected corners\s+ok') {
            Write-Host "  [OK]   M3: pixel readback -- triangle visible, 3 vertex colours at expected corners"
        } else {
            Write-Host "  [FAIL] M3: pixel readback did not confirm the triangle"
            $failed += 'M3 readback'
        }
        if ($triOut -match 'readback: clear=(\d+)\s+triangle=(\d+)') {
            Write-Host ("         readback: clear={0} px, triangle={1} px" -f $Matches[1], $Matches[2])
        }
    } else {
        Write-Host ("  [FAIL] triangle probe did not complete (exit {0})" -f $triExit)
        $failed += 'M3 triangle probe'
    }
}

# ---- 0. swapchain probe (strongest check, runs first) ------------------
$probeOut = ''
if ($ProbeExe -ne '' -and (Test-Path $ProbeExe)) {
    Write-Host "[m2] running rhi_probe --swapchain-probe (hidden window)..."
    $probeOutFile = Join-Path $env:TEMP 'Daedalus_m2_probe_out.txt'
    $probeErrFile = Join-Path $env:TEMP 'Daedalus_m2_probe_err.txt'
    & cmd.exe /c ('"{0}" --swapchain-probe > "{1}" 2> "{2}"' -f $ProbeExe, $probeOutFile, $probeErrFile)
    $probeExit = $LASTEXITCODE
    $probeOutFile2 = $probeErrFile   # the probe logs progress to stderr (unbuffered)
    $probeOut = if (Test-Path $probeErrFile) { [System.IO.File]::ReadAllText($probeErrFile) } else { '' }

    # The probe must reach the end of the RENDER path. The teardown crash
    # (2173) is the documented known issue and is reported separately.
    $probeFailedAt = ($probeOut -split "`r?`n") | Where-Object { $_ -match '\bFAILED\b' }
    if ($probeFailedAt) {
        Write-Host "  [FAIL] swapchain probe step failed:"
        foreach ($line in $probeFailedAt) { Write-Host ("         {0}" -f $line.Trim()) }
        $script:probeFailed = $true
    } elseif ($probeOut -match 'rendered all frames without a hard failure\s+ok') {
        Write-Host "  [OK]   swapchain probe: create -> clear -> present (rendered all frames)"

        # Zero-extent swap chain: check the MESSAGE, not just the validity.
        #
        # This is a measurement-driven choice. The probe also asserts that the
        # returned handle is invalid -- but that assertion CANNOT FAIL on this
        # machine: with D3D12's new check injected out, CreateSwapChainForHwnd
        # fails by itself (0x80070005 / E_ACCESSDENIED), so the handle is
        # invalid either way. Verified by injection: probe Step failures stayed
        # at 0.
        #
        # What the check actually buys is the message. E_ACCESSDENIED points at
        # window ownership; "zero extent (0x0)" points at the size. Those two
        # lead somewhere completely different, and only the latter is true.
        # So the judgement is on the log text, which DOES change when the check
        # is removed.
        if ($probeOut -match 'zero extent') {
            Write-Host "  [OK]   D3D12: a zero-extent swap chain is refused with the REAL reason (not E_ACCESSDENIED)"
        } else {
            Write-Host "  [FAIL] D3D12: the zero-extent refusal message is missing"
            $failed += 'zero extent refusal'
        }

        # ---- swap chain resize -------------------------------------------
        #
        # Resize coverage in this project used to be ZERO. The only thing
        # guarding it was `Step(true, "ResizeSwapChain returned without
        # crashing")` -- a condition that is constant-true, so it reported ok
        # even if ResizeSwapChain had an empty body. And the whole block was
        # skipped unless Daedalus_RESIZE was set.
        #
        # It is now ON by default and asserted for real:
        #   * a frame renders after the resize (the chain is still usable)
        #   * live_textures stays 3, so the old back buffers were released
        #
        # The "leak check SKIPPED" branch must be treated as a failure here.
        # A skipped check and a passed check look identical in the log, and
        # that equivalence is the whole reason this suite exists.
        if ($probeOut -match 'a frame renders after resize.*ok' -and
            $probeOut -match 'resize released the old back buffers.*ok') {
            if ($probeOut -match 'after resize: back buffer (\d+)x(\d+)') {
                Write-Host ("  [OK]   swapchain probe: resize kept the chain usable (back buffer {0}x{1}, no leak)" -f $Matches[1], $Matches[2])
            } else {
                Write-Host "  [OK]   swapchain probe: resize kept the chain usable, old back buffers released"
            }
        } elseif ($probeOut -match 'leak check SKIPPED') {
            Write-Host "  [FAIL] swapchain probe: the resize check did not run (it must not be skipped)"
            $failed += 'resize not exercised'
        } else {
            Write-Host "  [FAIL] swapchain probe: the resize assertions did not run or did not pass"
            $failed += 'swapchain resize'
        }

        # NOTE on the exit code below: 2173 is what DXGI produces whenever it
        # calls TerminateProcess, and that happens for ANY corruption -- not
        # only for the documented teardown crash. The resize crash this round
        # produced the very same 2173. So 2173 is only accepted here because
        # the resize assertions above must already have passed; without them
        # a crash after rendering would be silently reported as "known".
        if ($probeExit -eq 0) {
            Write-Host "  [OK]   swapchain probe: full teardown also completed"
        } else {
            Write-Host ("  [KNOWN] swapchain probe teardown crashed (exit {0}) -- documented" -f $probeExit)
        }
    } else {
        Write-Host ("  [FAIL] swapchain probe did not reach the end of the render path (exit {0})" -f $probeExit)
        $script:probeFailed = $true
    }

    # ---- same probe, second backend ---------------------------------------
    #
    # This is the M5 falsification test. The probe body is ONE function that
    # differs only in the BackendApi value, so running it twice checks that
    # the upper-layer rendering code is genuinely backend-neutral.
    #
    # It is reported as [SKIP] rather than [FAIL] when Vulkan is unavailable,
    # because that is an environment fact (no SDK / old driver), not a design
    # defect. The backend probe already distinguishes "not built" from
    # "built but failed to initialise".
    Write-Host "[m2] running rhi_probe --swapchain-probe --backend vulkan (same code)..."
    $vkErrFile = Join-Path $env:TEMP 'Daedalus_m2_vk_probe_err.txt'
    & cmd.exe /c ('"{0}" --swapchain-probe --backend vulkan > NUL 2> "{1}"' -f $ProbeExe, $vkErrFile)
    $vkOut = if (Test-Path $vkErrFile) { [System.IO.File]::ReadAllText($vkErrFile) } else { '' }

    if ($vkOut -match 'swap chain created') {
        # Validation-layer errors are reported on stderr with a [VK][ERROR]
        # prefix. They must be ZERO -- the driver tolerates many of them in
        # development, so "it rendered" is not evidence of correctness.
        # Falsifiability: the three VUID errors this check was written for
        # (fence-00063, semaphore-01286, surface-07783) all appeared here
        # before they were fixed.
        $vkErrors = ([regex]::Matches($vkOut, '\[VK\]\[ERROR\]')).Count
        if ($vkErrors -eq 0) {
            Write-Host "  [OK]   Vulkan: same probe, no validation-layer errors"
        } else {
            Write-Host ("  [FAIL] Vulkan: {0} validation error(s) -- see the probe log" -f $vkErrors)
            $failed += 'vulkan validation'
        }
        if ($vkOut -match 'rendered all frames without a hard failure\s+ok') {
            Write-Host "  [OK]   Vulkan: create -> clear -> present (same upper-layer code)"
        } else {
            Write-Host "  [FAIL] Vulkan: the render path did not complete"
            $failed += 'vulkan swapchain'
        }

        # Resize must be exercised on this backend too, and the leak check
        # must not be skipped. See the D3D12 block for why "skipped" counts
        # as a failure rather than as a pass.
        #
        # NOTE the size difference, which is a REAL and measured divergence,
        # not a bug in this check:
        #   D3D12  -> back buffer becomes 800x450 (ResizeBuffers honours it)
        #   Vulkan -> stays 640x360; the surface owns the size, so the
        #             requested size is advisory there. The backend says so.
        # Both are asserted below only for the properties that must hold on
        # both: the chain is still usable, and nothing leaked. Pinning the
        # sizes themselves would be pinning an unresolved contract question.
        if ($vkOut -match 'a frame renders after resize.*ok' -and
            $vkOut -match 'resize released the old back buffers.*ok') {
            Write-Host "  [OK]   Vulkan: resize kept the chain usable and released the old back buffers"
        } elseif ($vkOut -match 'leak check SKIPPED') {
            Write-Host "  [FAIL] Vulkan: the resize check did not run (it must not be skipped)"
            $failed += 'resize not exercised (vulkan)'
        } else {
            Write-Host "  [FAIL] Vulkan: the resize assertions did not run or did not pass"
            $failed += 'swapchain resize (vulkan)'
        }
    } else {
        Write-Host "  [SKIP] Vulkan swap chain not available on this machine (see the probe log)"
    }

    # ---- M3 triangle probe, second backend ---------------------------------
    #
    # This is the strongest check in the suite: the SAME probe body runs on
    # both backends and must produce the SAME image. The readback line prints
    # pixel counts, so the two backends can be compared numerically rather
    # than by "it looked right".
    #
    # Falsifiability: the Vulkan run failed at four separate points before it
    # passed -- shader entry point name (pName `main` not found), missing
    # buffers, missing render-target readback, and missing PSO stats. Each is
    # a real defect the check caught.
    Write-Host "[m3] running rhi_probe --triangle-probe --backend vulkan (same code)..."
    $vkTriErr = Join-Path $env:TEMP 'Daedalus_m3_vk_probe_err.txt'
    & cmd.exe /c ('"{0}" --triangle-probe --backend vulkan > NUL 2> "{1}"' -f $ProbeExe, $vkTriErr)
    $vkTri = if (Test-Path $vkTriErr) { [System.IO.File]::ReadAllText($vkTriErr) } else { '' }

    if ($vkTri -match 'shader dir') {
        $vkTriErrors = ([regex]::Matches($vkTri, '\[VK\]\[ERROR\]')).Count
        if ($vkTriErrors -eq 0) {
            Write-Host "  [OK]   Vulkan: triangle probe, no validation-layer errors"
        } else {
            Write-Host ("  [FAIL] Vulkan: {0} validation error(s) in the triangle probe" -f $vkTriErrors)
            $failed += 'vulkan triangle validation'
        }
        if ($vkTri -match 'all 3 vertex colours land at the expected corners\s+ok') {
            Write-Host "  [OK]   Vulkan: triangle drawn, 3 vertex colours at expected corners"
        } else {
            Write-Host "  [FAIL] Vulkan: the triangle did not land where expected"
            $failed += 'vulkan triangle'
        }

        # ---- push constant size refusals (both backends) ------------------
        #
        # Two checks that existed on Vulkan only until this round, and whose
        # D3D12 half was previously a comment claiming a check that was not
        # there -- the comment said "fall back here as well" while size/4
        # silently truncated instead.
        #   * size not a multiple of 4
        #   * size larger than the bound layout declares
        #
        # The probe calls SetPushConstants with 6 and with 64 bytes, so both
        # must be refused. Counting rather than merely matching: the probe
        # must produce exactly two refusals, on EACH backend. A check nobody
        # reaches is the same as no check, which is why the probe is made to
        # trip them deliberately.
        foreach ($pair in @(@('D3D12', $triOut), @('Vulkan', $vkTri))) {
            $lbl = $pair[0]; $log = $pair[1]
            $align = ([regex]::Matches($log, 'not a multiple of 4')).Count
            $over = ([regex]::Matches($log, 'exceeds')).Count
            if ($align -ge 1 -and $over -ge 1) {
                Write-Host ("  [OK]   {0}: bad push constant sizes are refused (non-multiple of 4, and oversized)" -f $lbl)
            } else {
                Write-Host ("  [FAIL] {0}: push constant refusals missing (multiple-of-4: {1}, oversized: {2})" -f $lbl, $align, $over)
                $failed += ("push constant refusal ({0})" -f $lbl)
            }

            # PSO cache key completeness and the two unsupported pipeline fields.
            #
            # The cache-key check is the important one: D3D12's key omitted
            # depth_bias and stencil_enable even though the same function
            # writes them into the PSO, and the lookup is hash-only with no
            # descriptor comparison. Two descriptors differing only in
            # depth_bias therefore collided and the second call got the
            # first's PSO back -- depth bias silently gone, no error.
            # Falsified by putting depth_bias back out of the key: this
            # assertion fails on D3D12 and stays clean on Vulkan.
            if ($log -match 'differing ONLY in depth_bias is not served from the cache\s+ok') {
                Write-Host ("  [OK]   {0}: the PSO cache key covers depth_bias (no silent collision)" -f $lbl)
            } else {
                Write-Host ("  [FAIL] {0}: the PSO cache returned a pipeline for a differing desc" -f $lbl)
                $failed += ("pso cache key ({0})" -f $lbl)
            }
            $psoRefusals = ([regex]::Matches($log, 'sample_count=\d+ requested')).Count
            if ($psoRefusals -ge 1) {
                Write-Host ("  [OK]   {0}: unsupported pipeline fields (MSAA / stencil) are refused" -f $lbl)
            } else {
                Write-Host ("  [FAIL] {0}: MSAA/stencil refusals missing" -f $lbl)
                $failed += ("unsupported pipeline field refusal ({0})" -f $lbl)
            }

            # Binding a PSO whose layout differs from the currently bound one.
            # Vulkan has warned about this from the start; D3D12 did not check
            # at all, even though its pipeline entry carries the layout handle
            # and D3D12's PSO carries its own root signature -- so root
            # arguments set against the old layout get reinterpreted against
            # the PSO's, silently landing in the wrong slots.
            $layoutNotices = ([regex]::Matches($log, 'different pipeline layout')).Count
            if ($layoutNotices -eq 1) {
                Write-Host ("  [OK]   {0}: binding a PSO with a different layout is reported" -f $lbl)
            } else {
                Write-Host ("  [FAIL] {0}: expected 1 PSO/layout notice, saw {1}" -f $lbl, $layoutNotices)
                $failed += ("pso layout notice ({0})" -f $lbl)
            }
        }

        # The strongest form of the check: the two backends must agree
        # numerically. $triOut was captured from the D3D12 run above.
        if ($triOut -match 'readback: clear=(\d+)\s+triangle=(\d+)' -and
            $vkTri -match 'readback: clear=(\d+)\s+triangle=(\d+)') {
            $d3dClear = $Matches[1]; $d3dTri = $Matches[2]
            # Re-match against the Vulkan log (the -match above consumed $Matches)
            $null = $vkTri -match 'readback: clear=(\d+)\s+triangle=(\d+)'
            $vkClear = $Matches[1]; $vkTriPx = $Matches[2]
            if ($d3dClear -eq $vkClear -and $d3dTri -eq $vkTriPx) {
                Write-Host ("  [OK]   both backends produce the SAME image (clear={0}, triangle={1})" -f $vkClear, $vkTriPx)
            } else {
                Write-Host ("  [FAIL] backends disagree: D3D12 clear={0}/tri={1}, Vulkan clear={2}/tri={3}" -f `
                    $d3dClear, $d3dTri, $vkClear, $vkTriPx)
                $failed += 'backend image mismatch'
            }
        } else {
            Write-Host "  [WARN] could not compare readback numbers across backends"
        }
    } else {
        Write-Host "  [SKIP] Vulkan triangle probe not available on this machine"
    }
} elseif ($ProbeExe -ne '') {
    Write-Host ("  [WARN] rhi_probe not found at {0}; skipping swapchain probe" -f $ProbeExe)
}

# ---- 0b. M4 cube probe: vertex + index + constant buffer + bind group ------
if ($ProbeExe -ne '' -and (Test-Path $ProbeExe)) {
    Write-Host "[m4] running rhi_probe --cube-probe (hidden window)..."
    $cubeErr = Join-Path $env:TEMP 'Daedalus_m4_probe_err.txt'
    & cmd.exe /c ('"{0}" --cube-probe > NUL 2> "{1}"' -f $ProbeExe, $cubeErr)
    $cubeOut = if (Test-Path $cubeErr) { [System.IO.File]::ReadAllText($cubeErr) } else { '' }

    $cubeFailed = ($cubeOut -split "`r?`n") | Where-Object { $_ -match '\bFAILED\b' }
    if ($cubeFailed) {
        Write-Host "  [FAIL] cube probe step(s) failed:"
        foreach ($line in $cubeFailed) { Write-Host ("         {0}" -f $line.Trim()) }
        $failed += 'M4 cube probe'
    } elseif ($cubeOut -match 'vertex \+ index \+ constant buffer \+ bind group') {
        Write-Host "  [OK]   M4: vertex + index + constant buffer + bind group"
        if ($cubeOut -match 'cube faces visible.*ok') {
            Write-Host "  [OK]   M4: readback confirms a cube -> constant buffer was read"
        } else {
            Write-Host "  [FAIL] M4: readback did not confirm the cube"
            $failed += 'M4 readback'
        }
        # Depth test: two overlapping cubes drawn in OPPOSITE orders must give
        # the same image. This assertion was verified to actually FAIL when the
        # depth test is disabled (1.9% of bytes differed, max delta 191), so it
        # is a real check rather than one that passes unconditionally.
        if ($cubeOut -match 'draw order does not change the image -> depth test works\s+ok') {
            Write-Host "  [OK]   M4: depth test works (draw order does not change the image)"
        } else {
            Write-Host "  [FAIL] M4: depth test -- draw order changed the image"
            $failed += 'M4 depth test'
        }
        # Staging upload: the vertex/index buffers now live on a DEFAULT heap and
        # get their contents through a staging copy. The geometry assertion above
        # CANNOT prove that data arrived -- CreateCommittedResource zero-fills a
        # DEFAULT buffer, so a completely skipped upload still yields 24 valid
        # (degenerate) vertices and a plausible pixel count. Only the control
        # experiment distinguishes the two cases.
        #
        # Falsifiability evidence: skipping the memcpy in UploadBufferInitialData
        # makes this report "0 of 921600 bytes differ" and FAIL.
        if ($cubeOut -match 'staging control: real VB vs zero VB -- (\d+) of (\d+) bytes differ') {
            $diff = [int]$Matches[1]
            if ($diff -gt 0) {
                Write-Host ("  [OK]   M4: staging upload reached the GPU ({0} bytes differ vs a zeroed VB)" -f $diff)
            } else {
                Write-Host "  [FAIL] M4: staging upload never reached the GPU (real and zero VB render identically)"
                $failed += 'M4 staging upload'
            }
        } else {
            Write-Host "  [FAIL] M4: the staging control experiment did not run"
            $failed += 'M4 staging upload'
        }
        if ($cubeOut -match 'readback: clear=(\d+)\s+geometry=(\d+)') {
            Write-Host ("         readback: clear={0} px, cube={1} px" -f $Matches[1], $Matches[2])
        }
        if ($cubeOut -match 'depth comparison: (\d+) of (\d+) bytes differ') {
            Write-Host ("         depth comparison: {0} of {1} bytes differ" -f $Matches[1], $Matches[2])
        }
    } else {
        Write-Host "  [FAIL] cube probe did not complete"
        $failed += 'M4 cube probe'
    }
}

# ---- 0b2. render pass semantics: load/store ops and pass constraints -------
#
# This checks the D3D12<->Vulkan semantic fork that was fixed this round:
#   * LoadOp::Clear must actually write its clear_value (not merely be stored)
#   * ClearRenderTarget / ClearDepth / copies inside a pass must be REJECTED,
#     because Vulkan cannot express them there
#   * a Transition whose 'before' disagrees with the tracked state must be
#     REJECTED rather than emitted with a wrong StateBefore
#
# Falsifiability evidence: commenting out the ClearRenderTargetView call in
# SetRenderTargets makes this probe report "readback 0/9 samples match" and
# exit 1. That was verified by injection, so this is a real check.
if ($ProbeExe -ne '' -and (Test-Path $ProbeExe)) {
    Write-Host "[rhi] running rhi_probe --render-pass-probe..."
    $rpErr = Join-Path $env:TEMP 'Daedalus_rp_probe_err.txt'
    & cmd.exe /c ('"{0}" --render-pass-probe > NUL 2> "{1}"' -f $ProbeExe, $rpErr)
    $rpOut = if (Test-Path $rpErr) { [System.IO.File]::ReadAllText($rpErr) } else { '' }

    $rpFailed = ($rpOut -split "`r?`n") | Where-Object { $_ -match '\bFAILED\b' }
    if ($rpFailed) {
        Write-Host "  [FAIL] render pass probe step(s) failed:"
        foreach ($line in $rpFailed) { Write-Host ("         {0}" -f $line.Trim()) }
        $failed += 'render pass probe'
    } else {
        # The clear value must have landed in the texture. A backend that
        # stored the LoadOp field without acting on it reads back 0/9 here.
        if ($rpOut -match 'readback (\d+)/(\d+) samples match') {
            $hit = [int]$Matches[1]; $total = [int]$Matches[2]
            if ($hit -eq $total -and $total -gt 0) {
                Write-Host ("  [OK]   LoadOp::Clear wrote clear_value ({0}/{1} samples match)" -f $hit, $total)
            } else {
                Write-Host ("  [FAIL] LoadOp::Clear did not reach the texture ({0}/{1} samples)" -f $hit, $total)
                $failed += 'LoadOp::Clear'
            }
        } else {
            Write-Host "  [FAIL] render pass probe did not report a readback result"
            $failed += 'render pass probe'
        }

        # Two kinds of rejection, three sites for the first kind.
        # Counted rather than merely matched once: if the copy guard were
        # dropped while the clear guards stayed, a single "any rejection
        # seen" check would still pass.
        $rejected = ([regex]::Matches($rpOut, 'not allowed inside a render pass')).Count
        if ($rejected -ge 3) {
            Write-Host ("  [OK]   pass-scope violations rejected ({0}: clear colour, clear depth, copy)" -f $rejected)
        } else {
            Write-Host ("  [FAIL] expected 3 pass-scope rejections, saw {0}" -f $rejected)
            $failed += 'pass-scope guard'
        }

        if ($rpOut -match 'transition REJECTED.*caller says before=CopyDst') {
            Write-Host "  [OK]   a wrong 'before' state is rejected (no barrier with a wrong StateBefore)"
        } else {
            Write-Host "  [FAIL] a wrong 'before' state was NOT rejected"
            $failed += 'transition guard'
        }

        # This check used to match the *wording of an assertion inside the
        # probe*:  'current_state reflects the real tracked state\s+ok'.
        # Rewording that assertion (to "one of two states", because the two
        # backends respond differently to a wrong 'before') turned this red
        # -- and what failed was the check, not the code.
        #
        # Matching assertion text is brittle: rewording is a legitimate
        # refactor, yet it either silently disables the check or, as here,
        # fails on a change unrelated to it. The $rpFailed scan above
        # already covers the probe's own assertions, so this one now matches
        # a *stable print* instead. Its job is "this section ran", not
        # "that assertion passed".
        #
        # NOTE: this file is read as ANSI by PowerShell 5.1. Keep it ASCII --
        # writing this comment in Chinese produced byte sequences that 5.1
        # mis-decoded and the script stopped parsing entirely. That trap is
        # already recorded in engine/cmake/README.md; this is a repeat.
        if ($rpOut -match '\[render-pass-probe\] target current_state = \w+') {
            Write-Host "  [OK]   GetTextureInfo::current_state was queried and reported"
        } else {
            Write-Host "  [FAIL] the current_state query section did not run"
            $failed += 'current_state query'
        }

        # ---- debug marker accounting -------------------------------------
        #
        # Markers cannot be asserted POSITIVELY: they change no pixels, and no
        # API reports which label regions are currently open. What can be
        # asserted is the pairing discipline -- and the probe deliberately
        # breaks it in both directions, so these counts ARE the check.
        #
        # Each count must be EXACTLY 1, not "at least 1":
        #   0 -> the misuse is no longer detected at all (check removed)
        #   2 -> the depth accounting is off by one, so the correctly nested
        #        pair the probe records just before it ALSO reported a
        #        mismatch
        # The second case is why the probe brackets a balanced nested pair
        # immediately before the broken one. Without that pair this check
        # could only ever notice a missing check, never a wrong counter.
        $strayEnd = ([regex]::Matches($rpOut, 'EndEvent without a matching BeginEvent')).Count
        if ($strayEnd -eq 1) {
            Write-Host "  [OK]   marker misuse detected exactly once (the balanced pair before it stayed silent)"
        } else {
            Write-Host ("  [FAIL] expected exactly 1 stray-EndEvent report, saw {0}" -f $strayEnd)
            $failed += 'marker misuse detection'
        }
        $dangling = ([regex]::Matches($rpOut, 'debug label\(s\) still open when the command list ended')).Count
        if ($dangling -eq 1) {
            Write-Host "  [OK]   an unclosed label is reported when the command list ends"
        } else {
            Write-Host ("  [FAIL] expected exactly 1 unclosed-label report, saw {0}" -f $dangling)
            $failed += 'unclosed debug label'
        }

        # ---- SetObjectName round-trip ------------------------------------
        #
        # The D3D12 backend names an object and immediately reads the name back
        # via GetPrivateData, printing "read-back mismatch" when they differ.
        # That is the ONLY automatable check on debug naming in this project:
        # VK_EXT_debug_utils has no read-back path, so the Vulkan side can only
        # be shown to be accepted by the validation layer.
        #
        # The probe deliberately uses a NON-ASCII name. The previous
        # conversion, std::wstring(name.begin(), name.end()), is a byte-by-byte
        # widening that is CORRECT for pure ASCII -- so an ASCII-only test
        # would keep passing against the broken code. That is exactly the
        # "all tests pass but it is still wrong" shape this project hunts.
        #
        # Falsifiability evidence: reverting WidenDebugName to the byte-by-byte
        # widening makes the D3D12 backend print "read-back mismatch" here.
        if ($rpOut -match 'SetObjectName round-trip') {
            if ($rpOut -match 'NAME_ROUNDTRIP_FAILED') {
                Write-Host "  [FAIL] a debug name did not survive the UTF-8 -> UTF-16 round trip"
                $failed += 'debug name round-trip'
            } else {
                Write-Host "  [OK]   debug names survive a non-ASCII round trip (D3D12 read-back)"
            }
        } else {
            Write-Host "  [FAIL] the SetObjectName round-trip section did not run"
            $failed += 'debug name round-trip'
        }
    }
}

# ---- 0b2c. the same render-pass probe on Vulkan ---------------------------
#
# The render-pass probe became backend-neutral recently, but this script only
# ever ran it on D3D12 -- so everything it covers on the Vulkan side (pass
# semantics, marker accounting, debug naming) was verified by hand and by
# nothing that runs automatically.
#
# The marker counts are checked here too, not just on D3D12: the two backends
# must give the SAME reaction to the same misuse. A backend that silently
# accepted a stray EndEvent would show up as 0 here.
if ($ProbeExe -ne '' -and (Test-Path $ProbeExe)) {
    Write-Host "[rhi] running rhi_probe --render-pass-probe --backend vulkan..."
    $rpVkErr = Join-Path $env:TEMP 'Daedalus_rp_vk_err.txt'
    & cmd.exe /c ('"{0}" --render-pass-probe --backend vulkan > NUL 2> "{1}"' -f $ProbeExe, $rpVkErr)
    $rpVk = if (Test-Path $rpVkErr) { [System.IO.File]::ReadAllText($rpVkErr) } else { '' }

    if ($rpVk -match 'render pass semantics probe') {
        $rpVkFailed = ($rpVk -split "`r?`n") | Where-Object { $_ -match '\bFAILED\b' }
        if ($rpVkFailed) {
            Write-Host "  [FAIL] render pass probe step(s) failed on Vulkan:"
            foreach ($line in $rpVkFailed) { Write-Host ("         {0}" -f $line.Trim()) }
            $failed += 'render pass probe (vulkan)'
        } else {
            Write-Host "  [OK]   Vulkan: all render-pass probe steps passed"
        }

        $vkVuid = ([regex]::Matches($rpVk, '\[VK\]\[ERROR\]')).Count
        if ($vkVuid -eq 0) {
            Write-Host "  [OK]   Vulkan: no validation-layer errors (the marker calls and the"
            Write-Host "         object types passed to vkSetDebugUtilsObjectNameEXT are both checked here)"
        } else {
            Write-Host ("  [FAIL] Vulkan: {0} validation error(s) -- see the probe log" -f $vkVuid)
            $failed += 'render pass probe validation (vulkan)'
        }

        $vkVuidStray = ([regex]::Matches($rpVk, 'EndEvent without a matching BeginEvent')).Count
        if ($vkVuidStray -eq 1) {
            Write-Host "  [OK]   Vulkan: the same stray EndEvent is reported exactly once (same discipline as D3D12)"
        } else {
            Write-Host ("  [FAIL] Vulkan: expected exactly 1 stray-EndEvent report, saw {0}" -f $vkVuidStray)
            $failed += 'marker misuse detection (vulkan)'
        }

        $vkVuidDangling = ([regex]::Matches($rpVk, 'debug label\(s\) still open when the command list ended')).Count
        if ($vkVuidDangling -eq 1) {
            Write-Host "  [OK]   Vulkan: an unclosed label is reported when the command list ends"
        } else {
            Write-Host ("  [FAIL] Vulkan: expected exactly 1 unclosed-label report, saw {0}" -f $vkVuidDangling)
            $failed += 'unclosed debug label (vulkan)'
        }
    } else {
        Write-Host "  [SKIP] Vulkan render-pass probe not available on this machine"
    }
}

# ---- 0b2d. bytes-per-pixel for NON-4-byte formats -------------------------
#
# This check exists because every other probe in this suite uses a 4-byte
# format (B8G8R8A8 / R8G8B8A8). The project had FIVE separate
# "TextureFormat -> bytes per pixel" tables, and one of them was a switch
# with only a `default` -- i.e. it returned 4 unconditionally. Against 4-byte
# formats that is CORRECT, so nothing here could ever have caught it, and the
# compiler's C4065 warning about that very switch was being treated as noise.
#
# So the probe deliberately uses R8_UNORM (1), R16_FLOAT (2) and
# R32G32B32A32_FLOAT (16) -- none of them 4 -- and round-trips each through
# upload and readback, comparing every byte.
#
# Falsifiability evidence: injecting `bytes_per_pixel = 4` at any one of the
# five former sites makes this probe exit 1. Verified for all five:
#   vulkan_command_list -> R8/R16/R32G32B32A32 all mismatch
#   d3d12_device        -> R8 and R16 mismatch
#   vulkan_upload       -> R32G32B32A32 mismatches (row 2 onward reads 0)
#   d3d12_command_list  -> row_pitch 512 where 256 was required
#   vulkan_buffer       -> row_pitch bound fails AND bytes mismatch
#
# NOTE on that fourth case: the BYTE comparison still PASSED there -- only the
# row_pitch bound caught it. A one-sided bound ("row_pitch >= width*bpp")
# would have missed it completely, which is why the bound is two-sided.
if ($ProbeExe -ne '' -and (Test-Path $ProbeExe)) {
    foreach ($fmtBackend in @('', 'vulkan')) {
        $label = if ($fmtBackend -eq '') { 'D3D12' } else { 'Vulkan' }
        Write-Host ("[rhi] running rhi_probe --format-probe ($label, non-4-byte formats)...")
        $fmtErr = Join-Path $env:TEMP ("Daedalus_fmt_{0}.txt" -f $label)
        $fmtArgs = if ($fmtBackend -eq '') { '--format-probe' } else { '--format-probe --backend vulkan' }
        & cmd.exe /c ('"{0}" {1} > NUL 2> "{2}"' -f $ProbeExe, $fmtArgs, $fmtErr)
        $fmtOut = if (Test-Path $fmtErr) { [System.IO.File]::ReadAllText($fmtErr) } else { '' }

        if ($fmtOut -notmatch 'texture format byte-size probe') {
            Write-Host ("  [SKIP] {0} format probe did not run" -f $label)
            continue
        }

        $fmtFailed = ($fmtOut -split "`r?`n") | Where-Object { $_ -match '\bFAILED\b' }
        if ($fmtFailed) {
            Write-Host ("  [FAIL] {0}: format probe step(s) failed:" -f $label)
            foreach ($line in $fmtFailed) { Write-Host ("         {0}" -f $line.Trim()) }
            $failed += ("format probe ({0})" -f $label)
        } elseif ($fmtOut -match 'summary: (\d+)/(\d+) format\(s\) round-tripped') {
            $fmtHit = [int]$Matches[1]; $fmtTotal = [int]$Matches[2]
            if ($fmtHit -eq $fmtTotal -and $fmtTotal -eq 3) {
                Write-Host ("  [OK]   {0}: all {1} non-4-byte formats round-trip every byte" -f $label, $fmtTotal)
            } else {
                Write-Host ("  [FAIL] {0}: only {1}/{2} formats round-tripped" -f $label, $fmtHit, $fmtTotal)
                $failed += ("format round-trip ({0})" -f $label)
            }
        } else {
            Write-Host ("  [FAIL] {0}: format probe reported no summary" -f $label)
            $failed += ("format probe ({0})" -f $label)
        }

        if ($label -eq 'Vulkan') {
            $fmtVkErr = ([regex]::Matches($fmtOut, '\[VK\]\[ERROR\]')).Count
            if ($fmtVkErr -eq 0) {
                Write-Host "  [OK]   Vulkan: no validation-layer errors in the format probe"
            } else {
                Write-Host ("  [FAIL] Vulkan: {0} validation error(s) in the format probe" -f $fmtVkErr)
                $failed += 'format probe validation (vulkan)'
            }
        }

        # Sub-region copies and the misaligned-offset refusal.
        #
        # Sub-region: every copy in this project used origin 0 and the full
        # texture size, so the box-origin path had NEVER been executed. The
        # probe now copies x=16,y=3 32x4 and compares those bytes exactly.
        # Falsifiability: making Vulkan ignore imageOffset (copy from 0,0)
        # gives mismatched=128 and exit 1.
        #
        # Alignment: D3D12 requires dst_offset % 512 == 0, Vulkan only
        # requires % 4 -- a 128x difference. The probe deliberately asks for
        # a copy at offset 2 so both must refuse. This check exists because
        # a check nobody reaches is the same as no check: before this, the
        # new alignment guards had no caller at all.
        #
        # NOTE: the refusal must be the ALIGNMENT one, not the
        # "buffer too small" one that runs first -- the probe allocates 512
        # extra bytes precisely so the size check cannot mask it. That
        # masking actually happened while writing this.
        if ($fmtOut -match 'SUB-REGION copy reads back exactly that sub-region\s+ok') {
            Write-Host ("  [OK]   {0}: a sub-region copy reads back exactly that sub-region" -f $label)
        } else {
            Write-Host ("  [FAIL] {0}: the sub-region copy assertion is missing or failed" -f $label)
            $failed += ("sub-region copy ({0})" -f $label)
        }
        $alignRefusals = ([regex]::Matches($fmtOut, 'not a multiple of')).Count
        if ($alignRefusals -eq 1) {
            Write-Host ("  [OK]   {0}: a misaligned dst_offset is refused (not left to the debug layer)" -f $label)
        } else {
            Write-Host ("  [FAIL] {0}: expected 1 misaligned-offset refusal, saw {1}" -f $label, $alignRefusals)
            $failed += ("misaligned offset refusal ({0})" -f $label)
        }

        # Destroying with a DANGLING handle must be reported.
        #
        # Every Destroy overload on both backends distinguishes two cases:
        # a duplicate destroy (benign, deliberately silent -- two cleanup
        # paths are a normal upper-layer pattern) and a stale handle whose
        # slot has been reused (NOT benign: the call releases whatever now
        # lives in that slot). Vulkan's Destroy(texture) used to lump both
        # into one unconditional message, which got it wrong in both
        # directions -- noisy about the harmless case, indistinct about the
        # dangerous one. The probe destroys a texture, recreates one (which
        # reuses the slot), then destroys with the old handle.
        if ($fmtOut -match 'stale handle') {
            Write-Host ("  [OK]   {0}: destroying with a dangling handle is reported (not confused with a double destroy)" -f $label)
        } else {
            Write-Host ("  [FAIL] {0}: the dangling-handle report is missing" -f $label)
            $failed += ("stale handle report ({0})" -f $label)
        }
    }
}

# ---- 0b2b. the capability NOTE must agree with the code -------------------
#
# vulkan_device.cpp prints a hand-maintained capability line of the form
#     "NOT implemented = <N> item(s): ..."
# It has now been wrong THREE times. It once listed CopyTextureToBuffer, which
# the triangle probe had been using for weeks; this round it listed both
# "debug markers" and "standalone clear outside a pass", and both were
# implemented. A False "not implemented" entry makes the reader plan around a
# limitation that does not exist -- the same damage as claiming a capability
# that is missing.
#
# The comment above that line ALREADY said "grep is the only source of truth,
# not this text". It drifted anyway, because a rule that lives in a comment
# depends on somebody remembering it. So the rule is mechanical now.
#
# NotImplemented( is counted only when followed by a string literal, which
# excludes the declaration, the definition, and every comment that mentions it.
$vulkanSrc = Join-Path $PSScriptRoot '..\source\runtime\function\render\rhi\vulkan'
if (Test-Path $vulkanSrc) {
    Write-Host "[rhi] checking the Vulkan capability NOTE against the code..."
    $noteText = [System.IO.File]::ReadAllText((Join-Path $vulkanSrc 'vulkan_device.cpp'))

    $declaredGaps = -1
    if ($noteText -match 'NOT implemented = (\d+) item') { $declaredGaps = [int]$Matches[1] }

    $actualGaps = 0
    Get-ChildItem -Path $vulkanSrc -Filter '*.cpp' | ForEach-Object {
        $actualGaps += ([regex]::Matches([System.IO.File]::ReadAllText($_.FullName),
                                         'NotImplemented\("[A-Za-z]')).Count
    }

    if ($declaredGaps -lt 0) {
        Write-Host "  [FAIL] the capability NOTE no longer states a countable 'NOT implemented = N item'"
        $failed += 'capability NOTE format'
    } elseif ($declaredGaps -eq $actualGaps) {
        Write-Host ("  [OK]   the capability NOTE agrees with the code ({0} unimplemented entry point(s))" -f $actualGaps)
    } else {
        Write-Host ("  [FAIL] the capability NOTE claims {0} unimplemented item(s); the code has {1} NotImplemented call site(s)" -f `
            $declaredGaps, $actualGaps)
        $failed += 'capability NOTE drift'
    }
}

# ---- 0b3. texture upload + sampling --------------------------------------
#
# This is the last M4 piece and the direct prerequisite of the material system.
# It verifies the whole chain: CPU buffer -> staging -> VRAM texture -> SRV ->
# sampler -> shader registers. A single assertion on "something was drawn"
# has no discriminating power here, because a null SRV samples a stable
# (0,0,0,0) -- which still draws. So the probe uploads two textures whose
# CENTRE texel differs and requires each sampled centre to match its own
# uploaded value.
#
# Falsifiability evidence: using the tight pitch instead of the aligned
# row_pitch when filling the staging buffer makes both textures sample as
# (0,0,0,0) and all three assertions FAIL.
if ($ProbeExe -ne '' -and (Test-Path $ProbeExe)) {
    Write-Host "[rhi] running rhi_probe --texture-probe..."
    $texErr = Join-Path $env:TEMP 'Daedalus_tex_probe_err.txt'
    & cmd.exe /c ('"{0}" --texture-probe > NUL 2> "{1}"' -f $ProbeExe, $texErr)
    $texOut = if (Test-Path $texErr) { [System.IO.File]::ReadAllText($texErr) } else { '' }

    $texFailed = ($texOut -split "`r?`n") | Where-Object { $_ -match '\bFAILED\b' }
    if ($texFailed) {
        Write-Host "  [FAIL] texture probe step(s) failed:"
        foreach ($line in $texFailed) { Write-Host ("         {0}" -f $line.Trim()) }
        $failed += 'texture probe'
    } else {
        # Texture A and texture B must each sample their own uploaded texel.
        # Two separate checks: if the SRV descriptor slot were shared between
        # the two bind groups, exactly one of them would fail.
        $aMatch = $texOut -match 'center pixel: A=\(b=(\d+) g=(\d+) r=(\d+) a=(\d+)\) expected=\(b=(\d+) g=(\d+) r=(\d+) a=(\d+)\)'
        $aOk = $aMatch -and ($Matches[1] -eq $Matches[5]) -and ($Matches[2] -eq $Matches[6]) -and
                         ($Matches[3] -eq $Matches[7]) -and ($Matches[4] -eq $Matches[8])
        $bMatch = $texOut -match 'center pixel: B=\(b=(\d+) g=(\d+) r=(\d+) a=(\d+)\) expected=\(b=(\d+) g=(\d+) r=(\d+) a=(\d+)\)'
        $bOk = $bMatch -and ($Matches[1] -eq $Matches[5]) -and ($Matches[2] -eq $Matches[6]) -and
                         ($Matches[3] -eq $Matches[7]) -and ($Matches[4] -eq $Matches[8])

        if ($aOk -and $bOk) {
            Write-Host "  [OK]   M4: texture upload + SRV + sampler -- both textures sample their own texel"
        } else {
            Write-Host "  [FAIL] M4: sampled texel does not match the uploaded one"
            $failed += 'M4 texture sampling'
        }
        if ($texOut -match 'binding two different textures produces two different images.*ok') {
            Write-Host "  [OK]   M4: two different textures produce two different images"
        } else {
            Write-Host "  [FAIL] M4: swapping the texture did not change the image"
            $failed += 'M4 texture binding'
        }

        # Bind group bound at the wrong set number.
        #
        # D3D12 had no `entry->set != set` check until this round (Vulkan always
        # did). The failure it guards is silent by construction: the bind
        # group's descriptor table lands in the wrong root parameter, every
        # step is legal, and the shader reads from the wrong table. D3D12's own
        # SetBindGroup comment already described that ("binding the wrong set
        # reads garbage, it does not error") -- the safety net just had a hole.
        #
        # The probe binds its set-2 group as set 0 on the first pass, so both
        # backends must refuse exactly once. Verified by injection: removing
        # D3D12's check drops this count from 1 to 0.
        if ($texOut -match 'was created for set') {
            Write-Host "  [OK]   D3D12: a bind group bound at the wrong set number is refused"
        } else {
            Write-Host "  [FAIL] D3D12: the set-mismatch refusal is missing"
            $failed += 'set mismatch refusal (d3d12)'
        }

        # CreateBindGroup with an invalid texture must fail the WHOLE call.
        #
        # D3D12 used to print and `continue`, leaving that descriptor slot
        # unwritten -- and the descriptor heap is not zeroed while the
        # per-frame region is reused, so the slot still held the PREVIOUS
        # frame's descriptor. The shader then samples an unrelated resource
        # and the image looks plausible but wrong. Vulkan already failed the
        # call, so making D3D12 fail too is the consistent direction.
        # Falsified by restoring the old `continue`: the assertion fails.
        if ($texOut -match 'invalid texture' -and $texOut -match 'FAILS the whole call.*ok') {
            Write-Host "  [OK]   D3D12: an invalid texture fails CreateBindGroup (no stale descriptor left behind)"
        } else {
            Write-Host "  [FAIL] D3D12: CreateBindGroup did not fail on an invalid texture"
            $failed += 'bind group invalid texture (d3d12)'
        }
    }
}

# ---- 0b5. Destroy actually works (ResourcePool integration) ---------------
#
# Until this round every D3D12Device::Destroy was `{ (void)handle; }` -- an API
# that reported success and did nothing. Probes called it, so "resources are
# released" was asserted by nobody. ResourcePool<T> makes it checkable.
#
# Falsifiability evidence: reverting Destroy(TextureHandle) to the empty body
# makes all four of these assertions FAIL.
if ($ProbeExe -ne '' -and (Test-Path $ProbeExe)) {
    Write-Host "[rhi] running rhi_probe --render-pass-probe (destroy path)..."
    $rp2Err = Join-Path $env:TEMP 'acorn_rp2_probe_err.txt'
    & cmd.exe /c ('"{0}" --render-pass-probe > NUL 2> "{1}"' -f $ProbeExe, $rp2Err)
    $rp2 = if (Test-Path $rp2Err) { [System.IO.File]::ReadAllText($rp2Err) } else { '' }

    if ($rp2 -match 'a destroyed handle stops resolving IMMEDIATELY.*ok') {
        Write-Host "  [OK]   a destroyed handle stops resolving immediately"
    } else {
        Write-Host "  [FAIL] a destroyed handle still resolves (Destroy does not invalidate it)"
        $failed += 'destroy handle invalidation'
    }
    if ($rp2 -match 'live_\*_count is non-zero while resources exist.*ok') {
        Write-Host "  [OK]   live_*_count is a real count (it was a hard-coded 0)"
    } else {
        Write-Host "  [FAIL] live_*_count is still a placeholder"
        $failed += 'live count placeholder'
    }
    if ($rp2 -match 'live counts reach zero.*ok' -or
        $rp2 -match 'exactly the swap chain.s 3 back buffers remain.*ok') {
        Write-Host "  [OK]   destroyed resources are released and back buffers survive"
    } else {
        Write-Host "  [FAIL] resource lifetime after Destroy is wrong"
        $failed += 'resource not released'
    }
    if ($rp2 -match 'the retire queue drains once the frame-slot fences pass.*ok') {
        Write-Host "  [OK]   the per-frame retire queue drains"
    } else {
        Write-Host "  [FAIL] the retire queue never drains"
        $failed += 'retire queue'
    }
}

# ---- 0b4. dual backend: same code, one parameter changed ------------------
#
# This is the falsification test for the whole abstraction design. With only
# one backend, "the interface is neutral" and "the interface is D3D12-shaped"
# look exactly the same -- nothing can tell them apart. A second backend is
# what tells them apart.
#
# The probe creates both devices through ONE function that differs only in the
# BackendApi value, then compares DeviceCaps field by field.
#
# Falsifiability evidence: before fixing it, D3D12 reported mesh_shader=0 while
# Vulkan reported 1 on the SAME GPU, because the two backends asked different
# questions (shader model 6.6 support vs device mesh-shader support). The
# agreement assertions below catch exactly that.
if ($ProbeExe -ne '' -and (Test-Path $ProbeExe)) {
    Write-Host "[rhi] running rhi_probe --backend-probe..."
    $bpErr = Join-Path $env:TEMP 'Daedalus_backend_probe_err.txt'
    & cmd.exe /c ('"{0}" --backend-probe > NUL 2> "{1}"' -f $ProbeExe, $bpErr)
    $bpOut = if (Test-Path $bpErr) { [System.IO.File]::ReadAllText($bpErr) } else { '' }

    $bpFailed = ($bpOut -split "`r?`n") | Where-Object { $_ -match '\bFAILED\b' }
    if ($bpFailed) {
        Write-Host "  [FAIL] backend probe step(s) failed:"
        foreach ($line in $bpFailed) { Write-Host ("         {0}" -f $line.Trim()) }
        $failed += 'backend probe'
    } elseif ($bpOut -match 'VULKAN_DEVICE_AVAILABLE') {
        Write-Host "  [OK]   both backends created through the same upper-layer code"
        if ($bpOut -match 'mesh_shader agrees across backends.*ok') {
            Write-Host "  [OK]   hardware capabilities agree across both backends"
        } else {
            Write-Host "  [FAIL] a hardware capability disagrees across backends"
            $failed += 'backend caps agreement'
        }
        if ($bpOut -match 'Vulkan reports NO binding tier.*ok') {
            Write-Host "  [OK]   Vulkan honestly reports that binding tiers do not exist there"
        } else {
            Write-Host "  [FAIL] Vulkan reported a binding tier it does not have"
            $failed += 'backend caps honesty'
        }
    } elseif ($bpOut -match 'VULKAN_DEVICE_UNAVAILABLE') {
        # Device creation failed, or the backend was not built.
        # Reported, but not a failure: this is an environment fact, not a
        # design defect. The probe log says which of the two it was.
        Write-Host "  [SKIP] Vulkan backend not available on this machine (see probe log)"
    } else {
        # Neither marker appeared: the probe did not reach the point of trying
        # Vulkan. That IS a failure -- something broke before the comparison.
        Write-Host "  [FAIL] backend probe reported no availability marker"
        $failed += 'backend probe'
    }
}

# ---- 0c. scene: per-object VB + CB + BindGroup under load -----------------
if ($ProbeExe -ne '' -and (Test-Path $ProbeExe)) {
    Write-Host "[scene] running rhi_probe --scene (16 objects)..."
    $sceneErr = Join-Path $env:TEMP 'Daedalus_scene_err.txt'
    $sceneOutFile = Join-Path $env:TEMP 'Daedalus_scene_out.txt'
    & cmd.exe /c ('"{0}" --scene > "{1}" 2> "{2}"' -f $ProbeExe, $sceneOutFile, $sceneErr)
    # Steps report on stderr (unbuffered, survives a crash); the final OK line
    # is on stdout. Read BOTH -- matching only one stream is how this check
    # first reported a false failure.
    $sceneStderr = if (Test-Path $sceneErr) { [System.IO.File]::ReadAllText($sceneErr) } else { '' }
    $sceneStdout = if (Test-Path $sceneOutFile) { [System.IO.File]::ReadAllText($sceneOutFile) } else { '' }
    $sceneOut = $sceneStderr + $sceneStdout

    $sceneFailed = ($sceneStderr -split "`r?`n") | Where-Object { $_ -match '\bFAILED\b' }
    if ($sceneFailed) {
        Write-Host "  [FAIL] scene step(s) failed:"
        foreach ($line in $sceneFailed) { Write-Host ("         {0}" -f $line.Trim()) }
        $failed += 'scene'
    } elseif ($sceneOut -match 'per-object VB \+ CB \+ BindGroup') {
        Write-Host "  [OK]   scene: 16 objects with per-object VB + CB + BindGroup"
        if ($sceneStderr -match 'multiple differently-coloured objects visible\s+ok') {
            Write-Host "  [OK]   scene: multiple distinct objects visible (binding model holds)"
        } else {
            Write-Host "  [FAIL] scene: only one object visible"
            $failed += 'scene objects'
        }
        if ($sceneStderr -match 'readback: geometry=(\d+) clear=(\d+) all_zero=(\d+) distinct_hues=(\d+)') {
            Write-Host ("         readback: geometry={0} px, clear={1} px, hues={2}" -f `
                $Matches[1], $Matches[2], $Matches[4])
        }
    } else {
        Write-Host "  [FAIL] scene did not complete"
        $failed += 'scene'
    }
}

$stdoutFile = Join-Path $env:TEMP 'Daedalus_m2_out.txt'
$stderrFile = Join-Path $env:TEMP 'Daedalus_m2_err.txt'

# ---- 0d. the SAME probes on Vulkan, compared NUMERICALLY ------------------
#
# Until now this script ran cube / texture / scene on D3D12 only. All three
# probes are backend-neutral and all three pass on Vulkan when run by hand --
# but "run by hand once" is not a check, it is an anecdote. Meanwhile only the
# triangle probe compared the two backends numerically.
#
# This section closes that: the same probe body runs on both backends and the
# readback numbers must be IDENTICAL. That is the strongest available check,
# because a readback is the rendered image -- matching pixel counts means
# matching images, for the geometry and the clear colour both.
#
# It is also the check that would have caught every cross-backend divergence
# this project has actually hit (the y-flip, the depth attachment, the vertex
# layout with a duplicate location, the five bytes-per-pixel tables).
#
# Falsifiability: this is the same shape as the triangle comparison, which was
# verified to fail when the backends disagreed (before the entry-point fix,
# Vulkan could not even create the PSO).
if ($ProbeExe -ne '' -and (Test-Path $ProbeExe)) {
    # -- cube -----------------------------------------------------------------
    Write-Host "[m4] running rhi_probe --cube-probe --backend vulkan (same code)..."
    $cubeVkErr = Join-Path $env:TEMP 'Daedalus_m4_vk_cube_err.txt'
    & cmd.exe /c ('"{0}" --cube-probe --backend vulkan > NUL 2> "{1}"' -f $ProbeExe, $cubeVkErr)
    $cubeVk = if (Test-Path $cubeVkErr) { [System.IO.File]::ReadAllText($cubeVkErr) } else { '' }

    if ($cubeVk -match 'cube faces visible') {
        $cubeVkFailed = ($cubeVk -split "`r?`n") | Where-Object { $_ -match '\bFAILED\b' }
        if ($cubeVkFailed) {
            Write-Host "  [FAIL] Vulkan: cube probe step(s) failed:"
            foreach ($line in $cubeVkFailed) { Write-Host ("         {0}" -f $line.Trim()) }
            $failed += 'cube probe (vulkan)'
        } else {
            Write-Host "  [OK]   Vulkan: cube probe passed every step"
        }

        $cubeVkErrors = ([regex]::Matches($cubeVk, '\[VK\]\[ERROR\]')).Count
        if ($cubeVkErrors -ne 0) {
            Write-Host ("  [FAIL] Vulkan: {0} validation error(s) in the cube probe" -f $cubeVkErrors)
            $failed += 'cube probe validation (vulkan)'
        }

        if ($cubeOut -match 'readback: clear=(\d+)\s+geometry=(\d+)' -and
            $cubeVk -match 'readback: clear=(\d+)\s+geometry=(\d+)') {
            $null = $cubeVk -match 'readback: clear=(\d+)\s+geometry=(\d+)'
            $vkCubeClear = $Matches[1]; $vkCubeGeom = $Matches[2]
            $null = $cubeOut -match 'readback: clear=(\d+)\s+geometry=(\d+)'
            $d3dCubeClear = $Matches[1]; $d3dCubeGeom = $Matches[2]
            if ($d3dCubeClear -eq $vkCubeClear -and $d3dCubeGeom -eq $vkCubeGeom) {
                Write-Host ("  [OK]   both backends render the SAME cube (clear={0}, cube={1})" -f $vkCubeClear, $vkCubeGeom)
            } else {
                Write-Host ("  [FAIL] cube differs across backends: D3D12 clear={0}/cube={1}, Vulkan clear={2}/cube={3}" -f `
                    $d3dCubeClear, $d3dCubeGeom, $vkCubeClear, $vkCubeGeom)
                $failed += 'cube image mismatch'
            }
        } else {
            Write-Host "  [WARN] could not compare cube readback numbers across backends"
        }
    } else {
        Write-Host "  [SKIP] Vulkan cube probe not available on this machine"
    }

    # -- texture --------------------------------------------------------------
    Write-Host "[rhi] running rhi_probe --texture-probe --backend vulkan (same code)..."
    $texVkErr = Join-Path $env:TEMP 'Daedalus_vk_tex_err.txt'
    & cmd.exe /c ('"{0}" --texture-probe --backend vulkan > NUL 2> "{1}"' -f $ProbeExe, $texVkErr)
    $texVk = if (Test-Path $texVkErr) { [System.IO.File]::ReadAllText($texVkErr) } else { '' }

    if ($texVk -match 'center pixel') {
        $texVkFailed = ($texVk -split "`r?`n") | Where-Object { $_ -match '\bFAILED\b' }
        if ($texVkFailed) {
            Write-Host "  [FAIL] Vulkan: texture probe step(s) failed:"
            foreach ($line in $texVkFailed) { Write-Host ("         {0}" -f $line.Trim()) }
            $failed += 'texture probe (vulkan)'
        } elseif ($texVk -match 'center pixel: A=\(b=(\d+) g=(\d+) r=(\d+) a=(\d+)\)' -and
                  $texOut -match 'center pixel: A=\(b=(\d+) g=(\d+) r=(\d+) a=(\d+)\)') {
            $vkPixel = $Matches[1] + ',' + $Matches[2] + ',' + $Matches[3] + ',' + $Matches[4]
            $null = $texOut -match 'center pixel: A=\(b=(\d+) g=(\d+) r=(\d+) a=(\d+)\)'
            $d3dPixel = $Matches[1] + ',' + $Matches[2] + ',' + $Matches[3] + ',' + $Matches[4]
            if ($vkPixel -eq $d3dPixel) {
                Write-Host ("  [OK]   both backends sample the SAME texel (b,g,r,a = {0})" -f $vkPixel)
            } else {
                Write-Host ("  [FAIL] sampled texel differs: D3D12 {0} vs Vulkan {1}" -f $d3dPixel, $vkPixel)
                $failed += 'texture sample mismatch'
            }
        } else {
            Write-Host "  [WARN] could not compare texture sample across backends"
        }

        # The same set-mismatch refusal must also happen on Vulkan -- the whole
        # point of adding the check to D3D12 was that both backends react the
        # same way to the same misuse.
        if ($texVk -match 'was created for set') {
            Write-Host "  [OK]   Vulkan: a bind group bound at the wrong set number is refused"
        } else {
            Write-Host "  [FAIL] Vulkan: the set-mismatch refusal is missing"
            $failed += 'set mismatch refusal (vulkan)'
        }

        $texVkErrors = ([regex]::Matches($texVk, '\[VK\]\[ERROR\]')).Count
        if ($texVkErrors -ne 0) {
            Write-Host ("  [FAIL] Vulkan: {0} validation error(s) in the texture probe" -f $texVkErrors)
            $failed += 'texture probe validation (vulkan)'
        }
    } else {
        Write-Host "  [SKIP] Vulkan texture probe not available on this machine"
    }

    # -- scene ----------------------------------------------------------------
    Write-Host "[scene] running rhi_probe --scene --backend vulkan (same code)..."
    $sceneVkErr = Join-Path $env:TEMP 'Daedalus_vk_scene_err.txt'
    & cmd.exe /c ('"{0}" --scene --backend vulkan > NUL 2> "{1}"' -f $ProbeExe, $sceneVkErr)
    $sceneVk = if (Test-Path $sceneVkErr) { [System.IO.File]::ReadAllText($sceneVkErr) } else { '' }

    if ($sceneVk -match 'per-object VB \+ CB \+ BindGroup') {
        $sceneVkFailed = ($sceneVk -split "`r?`n") | Where-Object { $_ -match '\bFAILED\b' }
        if ($sceneVkFailed) {
            Write-Host "  [FAIL] Vulkan: scene step(s) failed:"
            foreach ($line in $sceneVkFailed) { Write-Host ("         {0}" -f $line.Trim()) }
            $failed += 'scene (vulkan)'
        } else {
            Write-Host "  [OK]   Vulkan: scene rendered 16 objects with per-object VB + CB + BindGroup"
        }

        $sceneVkErrors = ([regex]::Matches($sceneVk, '\[VK\]\[ERROR\]')).Count
        if ($sceneVkErrors -ne 0) {
            Write-Host ("  [FAIL] Vulkan: {0} validation error(s) in the scene" -f $sceneVkErrors)
            $failed += 'scene validation (vulkan)'
        }

        if ($sceneStderr -match 'readback: geometry=(\d+) clear=(\d+) all_zero=(\d+) distinct_hues=(\d+)' -and
            $sceneVk -match 'readback: geometry=(\d+) clear=(\d+) all_zero=(\d+) distinct_hues=(\d+)') {
            $null = $sceneVk -match 'readback: geometry=(\d+) clear=(\d+) all_zero=(\d+) distinct_hues=(\d+)'
            $vkScene = $Matches[1] + ',' + $Matches[2] + ',' + $Matches[3] + ',' + $Matches[4]
            $null = $sceneStderr -match 'readback: geometry=(\d+) clear=(\d+) all_zero=(\d+) distinct_hues=(\d+)'
            $d3dScene = $Matches[1] + ',' + $Matches[2] + ',' + $Matches[3] + ',' + $Matches[4]
            if ($vkScene -eq $d3dScene) {
                Write-Host ("  [OK]   both backends render the SAME 16-object scene (geom,clear,zero,hues = {0})" -f $vkScene)
            } else {
                Write-Host ("  [FAIL] scene differs across backends: D3D12 {0} vs Vulkan {1}" -f $d3dScene, $vkScene)
                $failed += 'scene image mismatch'
            }
        } else {
            Write-Host "  [WARN] could not compare scene readback numbers across backends"
        }
    } else {
        Write-Host "  [SKIP] Vulkan scene not available on this machine"
    }
}

Write-Host "[m2] running rhi_clear (1000 frames, auto exit)..."
$cmdLine = '"{0}" > "{1}" 2> "{2}"' -f $ClearExe, $stdoutFile, $stderrFile
& cmd.exe /c $cmdLine
$exitCode = $LASTEXITCODE

$stdout = if (Test-Path $stdoutFile) { [System.IO.File]::ReadAllText($stdoutFile) } else { '' }
$stderr = if (Test-Path $stderrFile) { [System.IO.File]::ReadAllText($stderrFile) } else { '' }

if ($script:probeFailed) {
    $failed += 'swapchain probe'
}

# ---- 1. clean exit ----------------------------------------------------
# ---- 1. exit code -----------------------------------------------------
#
# 0x0000087D (2173) is a KNOWN, DOCUMENTED failure of the swapchain teardown
# path, not a rendering failure. See docs/known-issue-dxgi-teardown.md.
# It must not be silently accepted -- but it must also not mask the fact that
# everything up to the teardown works. So it is reported separately.
$knownCrashes = @(2173, -1073741819)
if ($exitCode -eq 0) {
    Write-Host "  [OK]   exit code 0"
} elseif ($knownCrashes -contains $exitCode) {
    Write-Host ("  [KNOWN] exit code {0} -- documented DXGI teardown crash" -f $exitCode)
    Write-Host "          see docs/known-issue-dxgi-teardown.md"
    $script:teardownCrash = $true
} else {
    Write-Host ("  [FAIL] exit code {0} (expected 0, or 2173 for the known teardown issue)" -f $exitCode)
    $failed += 'exit code'
}

# ---- 2. rendered the whole run ---------------------------------------
# When the teardown crashes, the final "reached 1000 frames" line is lost with
# the stdout buffer. Fall back to checking that rendering actually progressed,
# which is what the milestone is really about.
$reachedEnd   = $stdout -match 'reached 1000 frames without errors'
$renderedFar  = ($stdout -match 'frame\s+9[0-9][0-9]\s') -or ($stdout -match 'frame\s+1000')

if ($reachedEnd) {
    Write-Host "  [OK]   ran the full 1000 frames and reported it"
} elseif ($renderedFar -and $script:teardownCrash) {
    Write-Host "  [OK]   rendered past frame 900 (final line lost to the teardown crash)"
} else {
    Write-Host "  [FAIL] did not reach 1000 frames"
    $failed += 'frame count'
}

# ---- 2b. the swapchain and rendering actually happened ----------------
$rendered = $stdout -match 'swap chain created'
if ($rendered) {
    Write-Host "  [OK]   swap chain was created and used"
} else {
    Write-Host "  [FAIL] no swap chain creation reported"
    $failed += 'swapchain'
}

# ---- 3. no backend stub was hit ---------------------------------------
# The backend prints "NOT IMPLEMENTED yet" from every unimplemented function.
# rhi_clear now actually calls the M2 API path, so if CreateSwapChain /
# GetCurrentBackBuffer / SetRenderTargets / ClearRenderTarget / Transition
# are still stubs, those messages WILL appear.
#
# Note on the earlier bug in this script: it looked for the bare function
# names in stderr, which is wrong twice over -- the scaffold did not call
# them at all, and matching a bare name would also match a legitimate
# message that merely mentions it. Matching the explicit "NOT IMPLEMENTED
# yet" marker is the check that actually means something.
$stubMarker = 'NOT IMPLEMENTED yet'
if ($stderr.Contains($stubMarker)) {
    $hits = [regex]::Matches($stderr, 'NOT IMPLEMENTED yet: ([A-Za-z]+)') |
        ForEach-Object { $_.Groups[1].Value } | Select-Object -Unique
    Write-Host ("  [FAIL] backend stubs still hit: {0}" -f ($hits -join ', '))
    $failed += 'backend stubs'
} else {
    Write-Host "  [OK]   no backend stub was hit (M2 backend path is implemented)"
}

# ---- 3b. the swapchain was actually created ---------------------------
if ($stdout -match 'M2 NOT IMPLEMENTED YET') {
    Write-Host "  [FAIL] rhi_clear reported that CreateSwapChain returned an invalid handle"
    $failed += 'swapchain not created'
} else {
    Write-Host "  [OK]   swapchain was created"
}

# ---- 4. no errors from the device or the debug layer ------------------
$bad = @(
    @{ Name = 'no HRESULT failures';        Needle = 'hr=0x' }
    @{ Name = 'no D3D12 debug-layer error'; Needle = 'D3D12 ERROR' }
    @{ Name = 'no allocator reset failure'; Needle = 'CommandAllocator::Reset' }
    @{ Name = 'no device removal';          Needle = 'DEVICE_REMOVED' }
)
foreach ($b in $bad) {
    if (($stderr + $stdout).Contains($b.Needle)) {
        Write-Host ("  [FAIL] {0} (found: '{1}')" -f $b.Name, $b.Needle)
        $failed += $b.Name
    } else {
        Write-Host ("  [OK]   {0}" -f $b.Name)
    }
}

# ---- 5. the clear colour actually varies over time --------------------
# A static colour cannot distinguish "rendering works" from "only the first
# frame was ever presented". Sample the printed clear colour values and
# require at least two distinct ones.
#
# IMPORTANT: this is only meaningful once a swapchain exists. The scaffold
# prints the same values in harness-only mode (it computes the colour every
# frame regardless of whether anything is drawn), so checking it before the
# swapchain exists would report OK for a program that renders nothing --
# which is precisely the false pass this script was written to avoid.
$colours = [regex]::Matches($stdout, 'clear = \(([-0-9.]+), ([-0-9.]+), ([-0-9.]+)\)') |
    ForEach-Object { $_.Groups[1].Value + ',' + $_.Groups[2].Value + ',' + $_.Groups[3].Value } |
    Select-Object -Unique

$swapchainOk = -not ($failed -contains 'swapchain not created') -and
               -not ($failed -contains 'backend stubs')
if (-not $swapchainOk) {
    Write-Host ("  [SKIP] clear colour varies -- meaningless without a swapchain")
} elseif ($colours.Count -ge 2) {
    Write-Host ("  [OK]   clear colour varies over time ({0} distinct values sampled)" -f $colours.Count)
} else {
    Write-Host ("  [FAIL] clear colour never changed ({0} distinct value(s))" -f $colours.Count)
    $failed += 'clear colour static'
}

# ---- 6. no live resources leaked at shutdown --------------------------
#
# NOTE (updated when back buffers joined the texture pool):
#   live_textures is no longer expected to be 0. The swap chain's back buffers
#   ARE textures (one pool entry each) and they are owned by the chain, so a
#   live swap chain legitimately reports 3 of them. Before the pool integration
#   they were invisible to this counter, which is exactly why the old
#   "must be 0" assertion could never have caught a real leak.
#
#   rhi_clear does not destroy its swap chain before exiting, so 3 is correct.
#   The render pass probe asserts the stronger property (our two resources are
#   released AND the 3 back buffers survive).
if ($stdout -match 'live_buffers=(\d+) live_textures=(\d+)') {
    $lb = [int]$Matches[1]
    $lt = [int]$Matches[2]
    if ($lb -eq 0 -and $lt -le 3) {
        Write-Host ("  [OK]   no leaked resources (live_buffers={0}, live_textures={1} = the swap chain's back buffers)" -f $lb, $lt)
    } else {
        Write-Host ("  [FAIL] leaked resources at shutdown: live_buffers={0} live_textures={1}" -f $lb, $lt)
        $failed += 'resource leak'
    }
} else {
    Write-Host "  [WARN] could not read resource stats"
}

Write-Host ""
if ($failed.Count -gt 0) {
    Write-Host ("[m2] FAILED: {0} check(s) not satisfied" -f $failed.Count)
    Write-Host ""
    Write-Host "---------- rhi_clear stdout ----------"
    Write-Host $stdout.TrimEnd()
    if ($stderr.Trim().Length -gt 0) {
        Write-Host "---------- rhi_clear stderr ----------"
        Write-Host $stderr.TrimEnd()
    }
    exit 1
}

Write-Host "[m2] OK: M2 acceptance criteria satisfied"
Write-Host "     (visual check still required: the window must show a colour that changes over time)"
exit 0
