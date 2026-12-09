@echo off
setlocal EnableExtensions
set APP=%~dp0
set ROOT=%APP%..\..
set OUT=examples\ui_demo\ui_demo.exe

cd /d "%ROOT%"
if errorlevel 1 (
  echo ERROR: Could not cd to repository root: %ROOT%
  exit /b 1
)

if not exist bin\mettle.exe (
  echo Building Mettle compiler...
  call build.bat
  if errorlevel 1 (
    echo ERROR: Mettle compiler build failed.
    exit /b 1
  )
)

if not exist bin\mettle.exe (
  echo ERROR: Mettle compiler not found: bin\mettle.exe
  exit /b 1
)

echo Building %OUT% with mettle --build --linker internal...
bin\mettle.exe --build --linker internal -s examples\ui_demo\ui_demo.mettle -o %OUT%
if errorlevel 1 (
  echo ERROR: Mettle build failed.
  exit /b 1
)

if not exist "%OUT%" (
  echo ERROR: Build finished but executable was not created: %OUT%
  exit /b 1
)

echo.
echo Built %OUT%
echo Run from the repository root: %OUT%
echo.
exit /b 0
