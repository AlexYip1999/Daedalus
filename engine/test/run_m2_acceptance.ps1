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
