@echo off
rem ============================================================
rem  xfiler - one-click build. Auto-detects MinGW-w64 (g++) or MSVC (cl).
rem  Run from the folder containing xfiler.cpp / xfiler.rc / xfiler.manifest
rem ============================================================
setlocal
where g++ >nul 2>nul
if %errorlevel%==0 goto mingw
where cl >nul 2>nul
if %errorlevel%==0 goto msvc
echo.
echo No compiler found. Install ONE of:
echo   - MinGW-w64 ^(winget install BrechtSanders.WinLibs.POSIX.UCRT^)  then reopen this window
echo   - Visual Studio Build Tools ^(Desktop development with C++^) and use "Developer Command Prompt"
exit /b 1

:mingw
echo Building with MinGW-w64...
windres xfiler.rc -O coff -o xfiler_res.o || exit /b 1
g++ -std=c++17 -Os -fno-exceptions -fno-rtti -ffunction-sections -fdata-sections ^
    -municode -mwindows -static -s -Wl,--gc-sections ^
    xfiler.cpp xfiler_res.o -o xfiler.exe ^
    -lcomctl32 -lshlwapi -lshell32 -lole32 -luuid -luxtheme -lgdi32 -luser32 || exit /b 1
goto done

:msvc
echo Building with MSVC...
cl /nologo /std:c++17 /O1 /Os /GS- /GR- /MT /D_HAS_EXCEPTIONS=0 /W3 xfiler.cpp ^
   /link /SUBSYSTEM:WINDOWS /OPT:REF /OPT:ICF /MANIFEST:EMBED || exit /b 1

:done
if exist xfiler.exe echo.& echo Build OK: xfiler.exe
