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
REM =====================================================================
setlocal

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
    echo [verify] NOTE: rhi_probe wrote to stderr - both lines are expected:
    echo          - one line about the intentionally unregistered Vulkan backend
    echo          - one dxc warning about the missing DXIL signing library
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
echo [build] NOTE: the M2 deliverable is checked SEPARATELY, on purpose.
echo [build]       rhi_clear currently runs 1000 frames WITHOUT rendering
echo [build]       anything, so treating that as a pass would be a check
echo [build]       that cannot fail. Once the swapchain is implemented, run:
echo.
echo [build]   powershell -File engine\test\run_m2_acceptance.ps1 -ClearExe build\bin\rhi_clear.exe
echo.

endlocal
