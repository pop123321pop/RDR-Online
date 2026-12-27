@echo off
rem RDR Online dedicated server: starts the game and starts it again if it ever stops. Read HOW-TO-RUN-A-SERVER.txt first.
title RDR Online server (close this window to stop it)
cd /d "%~dp0"
if not exist "RDR.exe" (
  echo  RDR.exe is not in this folder. Copy this file next to RDR.exe in your SERVER copy of the game.
  pause
  exit /b 1
)
findstr /r /i /c:"^ *dedicated *= *1" "rdr-online.ini" >nul 2>&1
if errorlevel 1 (
  echo  This folder is not set up as a server: rdr-online.ini has no line  dedicated=1
  echo  Read HOW-TO-RUN-A-SERVER.txt. Nothing was started.
  pause
  exit /b 1
)
rem The server holds 9 cowboys (its own parked body + 8 fighters): its game code needs the five hooks in server_hooks.toml.
rem They go into this copy's compiler config once; the game sees the changed config and compiles its code again at the next start
rem (a few minutes, once). The config from before is kept as compiler\game_us.toml.before-server.
if not exist "compiler\config\game_us.toml" (
  echo  compiler\config\game_us.toml is not in this folder: the server runs with 7 fighter seats.
  goto again
)
findstr /c:"ShareHealthStore" "compiler\config\game_us.toml" >nul 2>&1
if errorlevel 1 (
  if exist "server_hooks.toml" (
    copy /y "compiler\config\game_us.toml" "compiler\game_us.toml.before-server" >nul
    type "server_hooks.toml" >> "compiler\config\game_us.toml"
    echo  Server hooks added to compiler\config\game_us.toml: the first start compiles the game code again.
  ) else (
    echo  server_hooks.toml is not next to this file: the server runs with 7 fighter seats. Copy it from the "RDR Online\Server" folder.
  )
)
rem Nobody sits at a server: after that one-time compile the game would wait on its "The game is ready" box for a key press.
rem The file autostart.txt next to RDR.exe tells it to go on by itself.
if not exist "autostart.txt" type nul > "autostart.txt"
:again
echo  %date% %time%  starting the server
start "" /wait "RDR.exe"
echo  %date% %time%  the server stopped. Starting it again in 5 seconds. Close this window to stop for good.
ping -n 6 127.0.0.1 >nul
goto again
