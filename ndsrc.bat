@echo off
rem NDSRC for Windows: drag a .nds ROM (or a games\<CODE> folder) onto this file.
rem Needs Docker Desktop running. The first time it builds the "ndsrc" image (a few minutes).
setlocal
cd /d "%~dp0"

if "%~1"=="" (
  echo Drag a .nds ROM onto ndsrc.bat, or run:  ndsrc.bat path\to\game.nds
  echo To rebuild a game you already added:      ndsrc.bat games\CODE
  pause
  exit /b 1
)

docker info >nul 2>&1 || (echo Docker is not running: start Docker Desktop and try again. & pause & exit /b 1)
docker image inspect ndsrc >nul 2>&1 || docker build -t ndsrc docker || (echo Could not build the Docker image. & pause & exit /b 1)

set "TARGET=%~1"
if exist "%~1\project.toml" (
  rem a project folder: pass its path relative to this folder
  set "TARGET=games/%~nx1"
) else (
  rem a ROM: copy it where the container can see it
  if not exist roms mkdir roms
  copy /y "%~1" "roms\%~nx1" >nul
  set "TARGET=roms/%~nx1"
)

docker run --rm -v "%cd%:/work" ndsrc python3 -m ndsrc go "%TARGET%" || (echo Build failed: see the messages above. & pause & exit /b 1)

set /p DIST=<games\.last_dist
echo.
echo Done. Copy the PSP folder from %DIST% to the root of your memory stick.
explorer "%DIST%"
pause
