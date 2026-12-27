; RDR Online installer (NSIS). Build it with make_installer.bat (Windows) or make_installer.sh (Linux); see docs/BUILDING.md.
; Defines: VER = version text, NUM = version number (digits only), SRC = the staged files, OUT = the Setup exe to write.
; It only lets a recomp folder through, backs the original files up once, adds shortcuts, an entry in Windows' "Installed apps" and an uninstaller.
; Nothing is downloaded. Nothing is written outside the game folder, the shortcuts and HKCU\Software\RDR Online + its uninstall key.
; /NOSHORTCUTS = no shortcuts. Silent: Setup.exe /S /D=C:\path\to\recomp   -> exit code 0 = installed, 2 = refused (reason in <folder>\rdr-online-installer.log)
Unicode true
!include "MUI2.nsh"
!include "LogicLib.nsh"
!include "FileFunc.nsh"
!include "Sections.nsh"

!ifndef VER
  !error "VER not set"
!endif
!define APP "RDR Online"
!define STOCKLIB 94018            ; compiler\RDR.lib of recomp release V2 (the only version this build hooks)
!define UNKEY "Software\Microsoft\Windows\CurrentVersion\Uninstall\RDR Online"
!define EXTRA "$INSTDIR\RDR Online"   ; notes, the server files, the content docs

Name "${APP} ${VER}"
OutFile "${OUT}"
RequestExecutionLevel user
SetCompressor /SOLID lzma
InstallDir ""
BrandingText "${APP} ${VER}"
ShowInstDetails show
ShowUninstDetails show
VIProductVersion "0.${NUM}.0.0"
VIAddVersionKey "ProductName" "${APP}"
VIAddVersionKey "FileDescription" "${APP} installer (multiplayer for the Red Dead Revolver PC recomp)"
VIAddVersionKey "FileVersion" "${VER}"
VIAddVersionKey "ProductVersion" "${VER}"
VIAddVersionKey "LegalCopyright" "No game data and no game code inside"

Var Why      ; the reason a folder is refused ("" = fine)
Var LibSize
Var Intro    ; welcome page, first paragraph: a first install, or an update of the version found
Var OldVer

!define MUI_ABORTWARNING
!define MUI_ABORTWARNING_TEXT "Stop the ${APP} installer?$\r$\n$\r$\nIf the files were not copied yet, nothing in your game folder has been changed."
!define MUI_WELCOMEPAGE_TITLE "${APP} ${VER}"
!define MUI_WELCOMEPAGE_TEXT "$Intro$\r$\n$\r$\nYou need your own working recomp install (release V2). This installer has no game data and no game code.$\r$\n$\r$\nIt copies the multiplayer files into your recomp folder. Your original files are saved first in a folder called $\"Multiplayer Backup$\", and the uninstaller puts them back.$\r$\n$\r$\nNothing is downloaded. Close the game before you go on."
!insertmacro MUI_PAGE_WELCOME
!define MUI_PAGE_HEADER_TEXT "Where is your game?"
!define MUI_PAGE_HEADER_SUBTEXT "Pick your recomp folder: the one with RDR.exe in it."
!define MUI_DIRECTORYPAGE_TEXT_TOP "${APP} goes into your recomp folder: the folder that holds RDR.exe and a folder called compiler. Click Browse and pick it.$\r$\n$\r$\nThe Next button stays grey until the folder below is a recomp folder. If you installed ${APP} before, the folder is already filled in."
!define MUI_DIRECTORYPAGE_TEXT_DESTINATION "Your recomp folder"
!define MUI_PAGE_CUSTOMFUNCTION_LEAVE DirLeave
!insertmacro MUI_PAGE_DIRECTORY
!define MUI_PAGE_HEADER_TEXT "What to install"
!define MUI_PAGE_HEADER_SUBTEXT "The multiplayer files always; the shortcuts if you want them."
!define MUI_COMPONENTSPAGE_TEXT_TOP "Untick a shortcut you do not want, then click Install. Your original game files are backed up before anything is copied."
!insertmacro MUI_PAGE_COMPONENTS
!define MUI_PAGE_HEADER_TEXT "Installing"
!define MUI_PAGE_HEADER_SUBTEXT "Backing up your original files, then copying the multiplayer files."
!insertmacro MUI_PAGE_INSTFILES
!define MUI_FINISHPAGE_TITLE "${APP} is installed"
!define MUI_FINISHPAGE_TEXT_LARGE
!define MUI_FINISHPAGE_TEXT "Start the game with the $\"RDR Online$\" icon on your desktop (or RDR.exe in your recomp folder).$\r$\n$\r$\nThe FIRST start rebuilds the game code once: 1 to 5 minutes. If Windows asks about the firewall, click Allow.$\r$\n$\r$\nTo remove it: Windows Settings > Apps > RDR Online."
!define MUI_FINISHPAGE_RUN
!define MUI_FINISHPAGE_RUN_TEXT "Start RDR Online now"
!define MUI_FINISHPAGE_RUN_FUNCTION RunGame
!define MUI_FINISHPAGE_SHOWREADME "$INSTDIR\HOW-TO-PLAY.txt"
!define MUI_FINISHPAGE_SHOWREADME_TEXT "Open HOW-TO-PLAY.txt"
!define MUI_FINISHPAGE_SHOWREADME_NOTCHECKED
!insertmacro MUI_PAGE_FINISH
!define MUI_UNCONFIRMPAGE_TEXT_TOP "${APP} will be removed from the folder below. Your original game files are put back from $\"Multiplayer Backup$\". Your settings (rdr-online.ini, your modes, logs) stay. Close the game first."
!insertmacro MUI_UNPAGE_CONFIRM
!insertmacro MUI_UNPAGE_INSTFILES
!insertmacro MUI_LANGUAGE "English"

Function IsRecomp   ; $INSTDIR -> error flag set when it is not a recomp folder
  ClearErrors
  IfFileExists "$INSTDIR\RDR.exe" 0 no
  IfFileExists "$INSTDIR\compiler\RDR.lib" yes no
  no:
    SetErrors
  yes:
FunctionEnd

Function .onVerifyInstDir
  Call IsRecomp
  ${If} ${Errors}
    Abort
  ${EndIf}
FunctionEnd

; the reasons a folder is refused. $Why = "" when the folder is fine.
Function CheckTarget
  StrCpy $Why ""
  Call IsRecomp
  ${If} ${Errors}
    StrCpy $Why "$\"$INSTDIR$\" does not look like a recomp folder (RDR.exe and compiler\RDR.lib are needed). Nothing was changed."
    Return
  ${EndIf}
  StrCpy $LibSize 0
  ClearErrors
  FileOpen $0 "$INSTDIR\compiler\RDR.lib" r
  ${IfNot} ${Errors}
    FileSeek $0 0 END $LibSize
    FileClose $0
  ${EndIf}
  ${If} $LibSize != ${STOCKLIB}
  ${AndIfNot} ${FileExists} "$INSTDIR\Multiplayer Backup\backup-complete.txt"
    StrCpy $Why "This recomp folder is not the version ${APP} was made for (compiler\RDR.lib is $LibSize bytes, expected ${STOCKLIB} = recomp release V2).$\r$\n$\r$\nNothing was changed. If you ticked $\"Delete the compiler files$\" in the recomp, extract recomp V2 again first, then run this installer again."
    Return
  ${EndIf}
  ClearErrors
  FileOpen $0 "$INSTDIR\RDR.exe" a
  ${If} ${Errors}
    StrCpy $Why "The game from this folder is running (or RDR.exe is locked, or the folder is read-only). Close the game and run this installer again. Nothing was changed."
    Return
  ${EndIf}
  FileClose $0
FunctionEnd

Function Refuse   ; $Why -> a box (or, silent, a line in the folder's log) and the installer stops with exit code 2
  IfSilent 0 box
    ClearErrors
    FileOpen $0 "$INSTDIR\rdr-online-installer.log" w
    ${IfNot} ${Errors}
      FileWrite $0 "REFUSED: $Why$\r$\n"
      FileClose $0
    ${EndIf}
  box:
  MessageBox MB_OK|MB_ICONSTOP "$Why" /SD IDOK
  SetErrorLevel 2
  Abort "$Why"
FunctionEnd

Function DirLeave
  Call CheckTarget
  ${If} $Why != ""
    MessageBox MB_OK|MB_ICONSTOP "$Why"
    Abort
  ${EndIf}
FunctionEnd

Function RunGame
  SetOutPath "$INSTDIR"
  Exec '"$INSTDIR\RDR.exe"'
FunctionEnd

Section "Multiplayer files" SecMain
  SectionIn RO
  Call CheckTarget
  ${If} $Why != ""
    Call Refuse
  ${EndIf}
  DetailPrint "Recomp folder: $INSTDIR"
  ; 1. the originals, once
  ${IfNot} ${FileExists} "$INSTDIR\Multiplayer Backup\backup-complete.txt"
    DetailPrint "Backing up your original files to $\"Multiplayer Backup$\" ..."
    CreateDirectory "$INSTDIR\Multiplayer Backup\compiler"
    CopyFiles /SILENT "$INSTDIR\RDR.exe" "$INSTDIR\Multiplayer Backup\RDR.exe"
    ${If} ${FileExists} "$INSTDIR\RDR.dll"
      CopyFiles /SILENT "$INSTDIR\RDR.dll" "$INSTDIR\Multiplayer Backup\RDR.dll"
    ${EndIf}
    ${If} ${FileExists} "$INSTDIR\RDR_built.txt"
      CopyFiles /SILENT "$INSTDIR\RDR_built.txt" "$INSTDIR\Multiplayer Backup\RDR_built.txt"
    ${EndIf}
    CopyFiles /SILENT "$INSTDIR\compiler\RDR.lib" "$INSTDIR\Multiplayer Backup\compiler\RDR.lib"
    ${IfNot} ${FileExists} "$INSTDIR\Multiplayer Backup\RDR.exe"
    ${OrIfNot} ${FileExists} "$INSTDIR\Multiplayer Backup\compiler\RDR.lib"
      StrCpy $Why "Could not back up your files (is the folder read-only?). Nothing was changed."
      Call Refuse
    ${EndIf}
    ${If} ${FileExists} "$INSTDIR\RDR.dll"
    ${AndIfNot} ${FileExists} "$INSTDIR\Multiplayer Backup\RDR.dll"
      StrCpy $Why "Could not back up RDR.dll (is the disk full?). Nothing was changed."
      Call Refuse
    ${EndIf}
    FileOpen $0 "$INSTDIR\Multiplayer Backup\backup-complete.txt" w
    FileWrite $0 "backed up by the RDR Online installer$\r$\n"
    FileClose $0
  ${EndIf}
  ; 2. the multiplayer files
  SetOverwrite on
  SetOutPath "$INSTDIR"
  File "${SRC}\Multiplayer Files\RDR.exe"
  File "${SRC}\Multiplayer Files\RDR_built.txt"
  File "${SRC}\HOW-TO-PLAY.txt"
  SetOutPath "$INSTDIR\compiler"
  File "${SRC}\Multiplayer Files\compiler\RDR.lib"
  SetOutPath "$INSTDIR\data"
  File "${SRC}\Multiplayer Files\data\*.txt"
  ; your own settings and modes are never overwritten
  ${IfNot} ${FileExists} "$INSTDIR\modes\*.*"
    SetOutPath "$INSTDIR\modes"
    File "${SRC}\Multiplayer Files\modes\*.ini"
  ${EndIf}
  ${IfNot} ${FileExists} "$INSTDIR\rdr-online.ini"
    SetOutPath "$INSTDIR"
    File "${SRC}\Multiplayer Files\rdr-online.ini"
  ${EndIf}
  ; 3. notes, the server files, the content docs
  SetOutPath "${EXTRA}"
  File "${SRC}\KNOWN-ISSUES.txt"
  File "${SRC}\RELEASE-NOTES.txt"
  File "${SRC}\HOW-TO-RUN-A-SERVER.txt"
  SetOutPath "${EXTRA}\Server"
  File "${SRC}\Server\Start Server.bat"
  File "${SRC}\Server\server_hooks.toml"
  SetOutPath "${EXTRA}\docs"
  File "${SRC}\docs\*.md"
  ; 4. the uninstaller and the entry in Windows' list of installed apps (this user only)
  SetOutPath "$INSTDIR"
  WriteUninstaller "$INSTDIR\Uninstall RDR Online.exe"
  WriteRegStr HKCU "Software\RDR Online" "InstallDir" "$INSTDIR"
  WriteRegStr HKCU "Software\RDR Online" "Version" "${VER}"
  WriteRegStr HKCU "${UNKEY}" "DisplayName" "${APP} ${VER}"
  WriteRegStr HKCU "${UNKEY}" "DisplayVersion" "${VER}"
  WriteRegStr HKCU "${UNKEY}" "DisplayIcon" "$INSTDIR\RDR.exe"
  WriteRegStr HKCU "${UNKEY}" "InstallLocation" "$INSTDIR"
  WriteRegStr HKCU "${UNKEY}" "UninstallString" '"$INSTDIR\Uninstall RDR Online.exe"'
  WriteRegStr HKCU "${UNKEY}" "QuietUninstallString" '"$INSTDIR\Uninstall RDR Online.exe" /S'
  WriteRegDWORD HKCU "${UNKEY}" "NoModify" 1
  WriteRegDWORD HKCU "${UNKEY}" "NoRepair" 1
  WriteRegDWORD HKCU "${UNKEY}" "EstimatedSize" 8000
  Delete "$INSTDIR\rdr-online-installer.log"
  FileOpen $0 "$INSTDIR\rdr-online-installer.log" w
  FileWrite $0 "INSTALLED: ${APP} ${VER}$\r$\n"
  FileClose $0
SectionEnd

Section "Desktop shortcut" SecDesk
  SetOutPath "$INSTDIR"
  Delete "$DESKTOP\RDR Online.bat"   ; the old .bat installer's shortcut
  CreateShortCut "$DESKTOP\RDR Online.lnk" "$INSTDIR\RDR.exe" "" "$INSTDIR\RDR.exe" 0
SectionEnd

Section "Start menu shortcut" SecStart
  SetOutPath "$INSTDIR"
  CreateShortCut "$SMPROGRAMS\RDR Online.lnk" "$INSTDIR\RDR.exe" "" "$INSTDIR\RDR.exe" 0
SectionEnd

Function .onInit
  ; one installer at a time (a second copy started by a double double-click would fight over the same files)
  System::Call 'kernel32::CreateMutexW(p 0, i 0, w "RDROnlineInstaller") p .r1 ?e'
  Pop $0
  ${If} $0 = 183
    MessageBox MB_OK|MB_ICONEXCLAMATION "The ${APP} installer is already open. Look for its window in the taskbar." /SD IDOK
    Abort
  ${EndIf}
  StrCpy $Intro "Multiplayer for the Red Dead Revolver PC recomp (2 to 8 players)."
  ReadRegStr $OldVer HKCU "Software\RDR Online" "Version"
  ${If} $OldVer != ""
  ${AndIf} $OldVer != "${VER}"
    StrCpy $Intro "This updates your ${APP} $OldVer to ${VER}. Your settings, your modes and the backup of your original files are kept."
  ${ElseIf} $OldVer == "${VER}"
    StrCpy $Intro "${APP} ${VER} is already installed here. Going on installs it again over itself (a repair). Your settings and the backup of your original files are kept."
  ${EndIf}
  ; where the game is: /D= (given), the last install, the folder this file sits in
  ${If} $INSTDIR == ""
    ReadRegStr $0 HKCU "Software\RDR Online" "InstallDir"
    ${If} $0 != ""
      StrCpy $INSTDIR $0
      Call IsRecomp
      ${If} ${Errors}
        StrCpy $INSTDIR ""
      ${EndIf}
    ${EndIf}
  ${EndIf}
  ${If} $INSTDIR == ""
    StrCpy $INSTDIR $EXEDIR
    Call IsRecomp
    ${If} ${Errors}
      StrCpy $INSTDIR ""
    ${EndIf}
  ${EndIf}
  ${GetParameters} $0
  ClearErrors
  ${GetOptions} $0 "/NOSHORTCUTS" $1
  ${IfNot} ${Errors}
    !insertmacro UnselectSection ${SecDesk}
    !insertmacro UnselectSection ${SecStart}
  ${EndIf}
  ClearErrors
FunctionEnd

LangString D_Main ${LANG_ENGLISH} "The multiplayer game program and its files. Your originals are backed up first."
LangString D_Desk ${LANG_ENGLISH} "An $\"RDR Online$\" icon on your desktop."
LangString D_Start ${LANG_ENGLISH} "An $\"RDR Online$\" entry in the Start menu."
!insertmacro MUI_FUNCTION_DESCRIPTION_BEGIN
  !insertmacro MUI_DESCRIPTION_TEXT ${SecMain} $(D_Main)
  !insertmacro MUI_DESCRIPTION_TEXT ${SecDesk} $(D_Desk)
  !insertmacro MUI_DESCRIPTION_TEXT ${SecStart} $(D_Start)
!insertmacro MUI_FUNCTION_DESCRIPTION_END

; ---- uninstall: the originals back, our files gone, your settings stay ----
Function un.Refuse
  MessageBox MB_OK|MB_ICONSTOP "$Why" /SD IDOK
  SetErrorLevel 2
  Abort "$Why"
FunctionEnd

Section "Uninstall"
  ClearErrors
  FileOpen $0 "$INSTDIR\RDR.exe" a
  ${If} ${Errors}
    StrCpy $Why "The game from this folder is running (or RDR.exe is locked). Close it and run this again. Nothing was changed."
    Call un.Refuse
  ${EndIf}
  FileClose $0
  ${If} ${FileExists} "$INSTDIR\Multiplayer Backup\backup-complete.txt"
    DetailPrint "Restoring your original files ..."
    ClearErrors
    CopyFiles /SILENT "$INSTDIR\Multiplayer Backup\RDR.exe" "$INSTDIR\RDR.exe"
    CopyFiles /SILENT "$INSTDIR\Multiplayer Backup\compiler\RDR.lib" "$INSTDIR\compiler\RDR.lib"
    IfErrors restore_failed
    ${If} ${FileExists} "$INSTDIR\Multiplayer Backup\RDR.dll"
      ClearErrors
      CopyFiles /SILENT "$INSTDIR\Multiplayer Backup\RDR.dll" "$INSTDIR\RDR.dll"
      IfErrors restore_failed
    ${Else}
      Delete "$INSTDIR\RDR.dll"
    ${EndIf}
    ${If} ${FileExists} "$INSTDIR\Multiplayer Backup\RDR_built.txt"
      ClearErrors
      CopyFiles /SILENT "$INSTDIR\Multiplayer Backup\RDR_built.txt" "$INSTDIR\RDR_built.txt"
      IfErrors restore_failed
    ${Else}
      Delete "$INSTDIR\RDR_built.txt"
    ${EndIf}
    ClearErrors
    Goto restored
  restore_failed:
      StrCpy $Why "Could not put your original files back (is the folder read-only?). Your originals are still in $\"Multiplayer Backup$\"."
      Call un.Refuse
  restored:
    RMDir /r "$INSTDIR\Multiplayer Backup"
  ${Else}
    DetailPrint "No $\"Multiplayer Backup$\" folder here: the game files are left as they are."
  ${EndIf}
  Delete "$INSTDIR\HOW-TO-PLAY.txt"
  Delete "$INSTDIR\rdr-online-installer.log"
  Delete "$INSTDIR\data\characters.txt"
  Delete "$INSTDIR\data\maps.txt"
  Delete "$INSTDIR\data\weapons.txt"
  RMDir "$INSTDIR\data"              ; only if empty
  Delete "${EXTRA}\KNOWN-ISSUES.txt"
  Delete "${EXTRA}\RELEASE-NOTES.txt"
  Delete "${EXTRA}\HOW-TO-RUN-A-SERVER.txt"
  Delete "${EXTRA}\Server\Start Server.bat"
  Delete "${EXTRA}\Server\server_hooks.toml"
  RMDir "${EXTRA}\Server"
  Delete "${EXTRA}\docs\CONTENT-PACKS.md"
  Delete "${EXTRA}\docs\EXTENDING.md"
  RMDir "${EXTRA}\docs"
  RMDir "${EXTRA}"
  Delete "$DESKTOP\RDR Online.lnk"
  Delete "$DESKTOP\RDR Online.bat"
  Delete "$SMPROGRAMS\RDR Online.lnk"
  DeleteRegKey HKCU "${UNKEY}"
  DeleteRegKey HKCU "Software\RDR Online"
  Delete "$INSTDIR\Uninstall RDR Online.exe"
  DetailPrint "Done. Your settings (rdr-online.ini, your modes, logs) are left in the folder."
SectionEnd
