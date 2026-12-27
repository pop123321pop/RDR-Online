@echo off
rem Makes RDR-Online-Setup-<version>.exe from YOUR build. Run src\build.bat (or the short build in docs\BUILDING.md) first.
rem usage: make_installer.bat <version> [number]      e.g.  make_installer.bat v61-mymod 61
setlocal EnableExtensions
set "HERE=%~dp0"
set "ROOT=%HERE%..\.."
set "VER=%~1"
if not defined VER goto usage
set "NUM=%~2"
if not defined NUM set "NUM=0"
set "BUILD=%ROOT%\src\out\build\release"
if not exist "%BUILD%\RDR.exe" echo No build found: %BUILD%\RDR.exe is missing. Build the game first, see docs\BUILDING.md.& exit /b 1
if not exist "%BUILD%\compiler\RDR.lib" echo %BUILD%\compiler\RDR.lib is missing. Build the game first, see docs\BUILDING.md.& exit /b 1
set "NSIS="
for %%P in ("%ProgramFiles(x86)%\NSIS\makensis.exe" "%ProgramFiles%\NSIS\makensis.exe") do if exist %%P set "NSIS=%%~P"
for %%P in (makensis.exe) do if not defined NSIS set "NSIS=%%~$PATH:P"
if not defined NSIS echo NSIS 3 is not installed. Get it from https://nsis.sourceforge.io and run this again.& exit /b 1
set "STAGE=%HERE%out\files"
if exist "%STAGE%" rmdir /s /q "%STAGE%"
xcopy "%HERE%files" "%STAGE%\" /e /i /q /y >nul || goto failed
set "MF=%STAGE%\Multiplayer Files"
mkdir "%MF%\compiler" "%MF%\data" "%STAGE%\docs" || goto failed
copy /y "%BUILD%\RDR.exe" "%MF%\" >nul || goto failed
copy /y "%BUILD%\compiler\RDR.lib" "%MF%\compiler\" >nul || goto failed
copy /y "%ROOT%\data\*.txt" "%MF%\data\" >nul || goto failed
copy /y "%ROOT%\docs\CONTENT-PACKS.md" "%STAGE%\docs\" >nul || goto failed
copy /y "%ROOT%\docs\EXTENDING.md" "%STAGE%\docs\" >nul || goto failed
set "OUT=%HERE%out\RDR-Online-Setup-%VER%.exe"
"%NSIS%" /V2 "/DVER=%VER%" "/DNUM=%NUM%" "/DSRC=%STAGE%" "/DOUT=%OUT%" "%HERE%rdr-online.nsi" || goto failed
echo Made %OUT%
exit /b 0
:usage
echo usage: make_installer.bat ^<version^> [number]      e.g.  make_installer.bat v61-mymod 61
exit /b 1
:failed
echo FAILED. Read the last message above.
exit /b 1
