@echo off
setlocal
rem Runs duckq, the code search tool. Release first: it parses every source
rem of a project on each run, which a Release build does many times faster.
if exist "%~dp0build\Release\duckq.exe" (
  set "DUCK_QUERY=%~dp0build\Release\duckq.exe"
  goto run
)
if exist "%~dp0build\Debug\duckq.exe" (
  set "DUCK_QUERY=%~dp0build\Debug\duckq.exe"
  goto run
)
if exist "%~dp0build\duckq.exe" (
  set "DUCK_QUERY=%~dp0build\duckq.exe"
  goto run
)
echo duckq not found. Run cmake -S . -B build and cmake --build build --config Release --target duckq. 1>&2
exit /b 2

:run
"%DUCK_QUERY%" %*
exit /b %errorlevel%
