@echo off
setlocal
cd /d "%~dp0"
if not exist probe.exe (
  echo probe.exe is missing. Download the Windows probe artifact or run build.cmd.
  pause
  exit /b 1
)
probe.exe > probe-result.txt 2>&1
set "RESULT=%errorlevel%"
type probe-result.txt
echo.
echo Probe exit code: %RESULT%
echo Results saved to probe-result.txt
pause
exit /b %RESULT%
