; c-dshnc Windows installer (NSIS, per-user, no admin rights).
; Build: makensis /DVERSION=0.1.23 /DDISTDIR=<abs dist> /DOUTFILE=<abs out.exe> c-dshnc.nsi

!ifndef VERSION
  !define VERSION "dev"
!endif
!ifndef DISTDIR
  !define DISTDIR "dist"
!endif
!ifndef OUTFILE
  !define OUTFILE "c-dshnc-setup-x64.exe"
!endif

Unicode true
Name "c-dshnc ${VERSION}"
Caption "Install c-dshnc ${VERSION}"
OutFile "${OUTFILE}"
InstallDir "$LOCALAPPDATA\Programs\dshnc"
InstallDirRegKey HKCU "Software\c-dshnc" "InstallDir"
RequestExecutionLevel user
SetCompressor /SOLID lzma

!include "MUI2.nsh"
!include "StrFunc.nsh"
${StrRep}
${UnStrRep}

!define MUI_ABORTWARNING
!insertmacro MUI_PAGE_WELCOME
!insertmacro MUI_PAGE_DIRECTORY
!insertmacro MUI_PAGE_INSTFILES
!insertmacro MUI_PAGE_FINISH
!insertmacro MUI_UNPAGE_CONFIRM
!insertmacro MUI_UNPAGE_INSTFILES

!insertmacro MUI_LANGUAGE "English"
!insertmacro MUI_LANGUAGE "Russian"

Function AddToPath
  ReadRegStr $0 HKCU "Environment" "Path"
  StrCmp $0 "" path_empty
  StrCpy $1 "$0;"
  ${StrRep} $2 $1 "$INSTDIR;" ""
  StrCmp $2 $1 0 path_done
  StrCpy $0 "$0;$INSTDIR"
  Goto path_write
path_empty:
  StrCpy $0 "$INSTDIR"
path_write:
  WriteRegExpandStr HKCU "Environment" "Path" "$0"
  System::Call 'user32::SendMessageTimeoutW(i 0xffff, i 0x1A, i 0, w "Environment", i 2, i 5000, *i .r0)'
path_done:
FunctionEnd

Function un.RemoveFromPath
  ReadRegStr $0 HKCU "Environment" "Path"
  ${UnStrRep} $1 $0 ";$INSTDIR" ""
  StrCpy $0 $1
  ${UnStrRep} $1 $0 "$INSTDIR;" ""
  StrCpy $0 $1
  StrCmp $0 "$INSTDIR" 0 +2
    StrCpy $0 ""
  WriteRegExpandStr HKCU "Environment" "Path" "$0"
  System::Call 'user32::SendMessageTimeoutW(i 0xffff, i 0x1A, i 0, w "Environment", i 2, i 5000, *i .r0)'
FunctionEnd

Section "c-dshnc" SecMain
  SetShellVarContext current
  SetOutPath "$INSTDIR"
  File "${DISTDIR}\c-dshnc.exe"
  File /nonfatal "${DISTDIR}\c-dshnc-gui.exe"
  File /nonfatal "${DISTDIR}\*.dll"

  WriteUninstaller "$INSTDIR\uninstall.exe"
  WriteRegStr HKCU "Software\c-dshnc" "InstallDir" "$INSTDIR"
  WriteRegStr HKCU "Software\Microsoft\Windows\CurrentVersion\Uninstall\c-dshnc" "DisplayName" "c-dshnc"
  WriteRegStr HKCU "Software\Microsoft\Windows\CurrentVersion\Uninstall\c-dshnc" "DisplayVersion" "${VERSION}"
  WriteRegStr HKCU "Software\Microsoft\Windows\CurrentVersion\Uninstall\c-dshnc" "Publisher" "unera"
  WriteRegStr HKCU "Software\Microsoft\Windows\CurrentVersion\Uninstall\c-dshnc" "InstallLocation" "$INSTDIR"
  WriteRegStr HKCU "Software\Microsoft\Windows\CurrentVersion\Uninstall\c-dshnc" "UninstallString" '"$INSTDIR\uninstall.exe"'
  WriteRegStr HKCU "Software\Microsoft\Windows\CurrentVersion\Uninstall\c-dshnc" "QuietUninstallString" '"$INSTDIR\uninstall.exe" /S'
  WriteRegDWORD HKCU "Software\Microsoft\Windows\CurrentVersion\Uninstall\c-dshnc" "NoModify" 1
  WriteRegDWORD HKCU "Software\Microsoft\Windows\CurrentVersion\Uninstall\c-dshnc" "NoRepair" 1
  Call AddToPath
SectionEnd

Section "Uninstall"
  SetShellVarContext current
  Call un.RemoveFromPath
  Delete "$INSTDIR\c-dshnc.exe"
  Delete "$INSTDIR\c-dshnc-gui.exe"
  Delete "$INSTDIR\*.dll"
  Delete "$INSTDIR\uninstall.exe"
  RMDir "$INSTDIR"
  DeleteRegKey HKCU "Software\Microsoft\Windows\CurrentVersion\Uninstall\c-dshnc"
  DeleteRegKey HKCU "Software\c-dshnc"
SectionEnd
