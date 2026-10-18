@echo off
REM =====================================================================
REM  Daedalus Engine - Windows build
REM
REM  NOTE: This file is intentionally ASCII-only.
REM    cmd.exe reads a .bat using the OEM code page (936 on this machine,
REM    i.e. GBK). If the file is UTF-8 with non-ASCII comment text, the
REM    GBK decoder splits multi-byte sequences and the trailing garbage
REM    is fed to the command interpreter -- producing errors like
REM
REM        'ath' is not recognized as an internal or external command
REM        'onfig' is not recognized as an internal or external command
REM
REM    (the first characters of "path" and "configure" were eaten).
REM    Same failure class as the PowerShell BOM/ANSI issue documented in
REM    engine/cmake/README.md. Keep this file ASCII; documentation in
REM    Chinese lives in README.md instead.
REM
REM  Platform detection is automatic (see the root CMakeLists.txt), so
REM  -DPLATFORM_WINDOWS=ON is no longer needed.
REM
REM  MOVED: this used to live at the repository root. Every path below is
REM  relative to the ROOT, so the first thing it does is go back there --
REM  which makes it work no matter which directory you invoke it from.
REM =====================================================================
setlocal

REM ---------------------------------------------------------------------
REM  Go to the repository root (this file lives in the scripts folder).
REM
REM  Without this, running it from another directory would build the WRONG
REM  tree (or fail on a missing path) -- and "silently builds the wrong
REM  thing" is the worse of those two outcomes.
REM ---------------------------------------------------------------------
pushd "%~dp0.."
if errorlevel 1 (
    echo [build] ERROR: could not enter the repository root from "%~dp0.."
    exit /b 1
)

REM ---------------------------------------------------------------------
REM  Clear the broken VCTargetsPath user environment variable.
REM
REM  On this machine it is set to:
REM    C:\Program Files\Microsoft Visual Studio\2022\Community\MSBuild\Microsoft\VC\v170" /M
REM  The trailing quote and " /M" make CMake fail while probing MSBuild:
REM    error MSB4102: ... Illegal characters in path.
REM  We clear it for this process only. To fix it permanently, delete the
REM  user environment variable (it is a leftover from the VS2019 era;
REM  modern VS2022 does not need VCTargetsPath set by hand).
REM ---------------------------------------------------------------------
if defined VCTargetsPath (
    echo [build] clearing broken VCTargetsPath
    set "VCTargetsPath="
)

REM Submodules. If GitHub is unreachable, set a proxy first:
REM     git config --global http.proxy http://127.0.0.1:7890
git submodule update --init --recursive
if errorlevel 1 (
    echo [build] ERROR: submodule update failed. Check network / proxy settings.
    exit /b 1
)

cmake -S . -B build -G "Visual Studio 17 2022" -A x64
if errorlevel 1 (
    echo [build] ERROR: cmake configure failed.
    exit /b 1
)

cmake --build build --config Debug
if errorlevel 1 (
    echo [build] ERROR: build failed.
    exit /b 1
)

echo.
echo [build] OK - executables are in build\bin\
echo         rhi_probe.exe   RHI probe / milestone acceptance
echo         glfwTest.exe
echo         Win32Test.exe
echo.

REM ---------------------------------------------------------------------
REM  Run the acceptance program automatically.
REM
REM  Do not skip this: "it compiles" and "it runs correctly" are two
REM  different things. The M1 phase caught two bugs this way that were
REM  completely invisible at compile time.
REM ---------------------------------------------------------------------
if not exist "build\bin\rhi_probe.exe" (
    echo [verify] SKIPPED: rhi_probe.exe not found
    goto :done
)

echo [verify] running rhi_probe...
build\bin\rhi_probe.exe >build\probe_stdout.txt 2>build\probe_stderr.txt
if errorlevel 1 (
    echo [verify] FAILED: rhi_probe returned an error.
    echo ---------- stdout ----------
    type build\probe_stdout.txt
    echo ---------- stderr ----------
    type build\probe_stderr.txt
    exit /b 1
)

REM Echo the acceptance checkpoints so that "it actually ran" is visible
REM in the build output. Discarding the output and then printing OK would
REM put us right back to "a check nobody can see".
findstr /C:"milestone check done" /C:"shader-probe] OK" build\probe_stdout.txt
if errorlevel 1 (
    echo [verify] FAILED: rhi_probe did not reach all acceptance checkpoints.
    echo ---------- stdout ----------
    type build\probe_stdout.txt
    exit /b 1
)

for %%F in (build\probe_stderr.txt) do if %%~zF GTR 0 (
    echo [verify] NOTE: rhi_probe wrote to stderr. The two lines are expected:
    echo          - "[RHI][D3D12] highest shader model: 6.0" - an informational probe
    echo          - "[RHI] no backend registered for api=Unknown" - the deliberate
    echo            negative test, which asks for a backend id that does not exist
    echo          Both were checked against an actual run; the earlier version of
    echo          this note described a "Vulkan" line and a dxc signing warning,
    echo          neither of which appears any more.
)

echo [verify] running misuse self test...
powershell -NoProfile -ExecutionPolicy Bypass -File engine\test\run_selftest.ps1 -Probe "%CD%\build\bin\rhi_probe.exe"
if errorlevel 1 (
    echo [verify] FAILED: misuse self test did not pass.
    exit /b 1
)

:done
echo [build] all done.
echo.
echo [build] NOTE: the M2-M5 acceptance run is opt-in, and the reason has changed.
echo [build]       It used to be: "rhi_clear runs 1000 frames WITHOUT rendering,
echo [build]       so wiring it in would be a check that cannot fail."
echo [build]       That is no longer true - rhi_clear now renders through a real
echo [build]       swap chain, and the script asserts the clear colour varies.
echo [build]       It stays out of the default path only because it is slow
echo [build]       (1000 frames, plus every probe on both backends).
echo.
echo [build]   powershell -File engine\test\run_m2_acceptance.ps1 -ClearExe build\bin\rhi_clear.exe -ProbeExe build\bin\rhi_probe.exe
echo.
echo [build]       -ProbeExe is optional in the script, but omitting it silently
echo [build]       skips every probe-based check - so pass it.
echo.

REM Pairs with the pushd at the top. It only matters when this script is
REM invoked from an interactive cmd session (pushd maps a temporary drive);
REM the exit /b failure paths skip it, and cmd.exe restores the current
REM directory by itself when a batch file returns -- so there is no need
REM to repeat it on every error path.
popd

endlocal
