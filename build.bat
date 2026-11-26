@echo off
rem Compila DSOUND.dll (32 bit) con MinGW-w64 (i686-w64-mingw32-gcc nel PATH).
rem Builds DSOUND.dll (32-bit) with MinGW-w64 (i686-w64-mingw32-gcc in the PATH).
cd /d "%~dp0src"
i686-w64-mingw32-gcc -shared -O2 -Wall -Wno-unused-function -o ..\DSOUND.dll dsound_proxy.c -lwinmm -lgdi32 -lws2_32 -lole32 -lwindowscodecs -ld3d11 -ldxgi -static-libgcc
if errorlevel 1 exit /b 1
echo Creato / built DSOUND.dll
