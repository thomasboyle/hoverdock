; Hoverdock NSIS installer — per-user, no elevation.
;
; Build via CMake so VERSION / paths are injected:
;   cmake -S . -B out -G "Visual Studio 17 2022" -A x64
;   cmake --build out --config Release --target installer
;
; Or directly (defaults allow a plain `makensis installer\hoverdock.nsi`):
;   makensis /DVERSION=1.1.0 installer\hoverdock.nsi
;
; Silent auto-update path: the running dock downloads this Setup exe and runs
;   Hoverdock-Setup-<ver>.exe /S
; which closes the dock, replaces files, and relaunches the new build.

!ifndef VERSION
  !define VERSION "1.1.0"
!endif
!ifndef SRCBIN
  !define SRCBIN "..\out\bin\Release\Dock.exe"
!endif
!ifndef SRCDIR
  !define SRCDIR ".."
!endif
!ifndef OUTFILE
  !define OUTFILE "..\out\Hoverdock-Setup-${VERSION}.exe"
!endif

!define APPNAME "Hoverdock"
!define APPEXE "Dock.exe"
!define PUBLISHER "Hoverdock"
!define RUNVALUE "Hoverdock"
!define UNINSTALLKEY "Software\Microsoft\Windows\CurrentVersion\Uninstall\Hoverdock"

Name "${APPNAME} ${VERSION}"
OutFile "${OUTFILE}"
Unicode True
RequestExecutionLevel user
InstallDir "$LOCALAPPDATA\Programs\Hoverdock"
InstallDirRegKey HKCU "Software\Hoverdock" "InstallDir"
SetCompressor /SOLID lzma

!include "MUI2.nsh"
!include "LogicLib.nsh"

!define MUI_ABORTWARNING
!insertmacro MUI_PAGE_WELCOME
!insertmacro MUI_PAGE_DIRECTORY
!insertmacro MUI_PAGE_INSTFILES
!define MUI_FINISHPAGE_RUN "$INSTDIR\${APPEXE}"
!define MUI_FINISHPAGE_RUN_TEXT "Launch ${APPNAME} now"
!insertmacro MUI_PAGE_FINISH
!insertmacro MUI_UNPAGE_CONFIRM
!insertmacro MUI_UNPAGE_INSTFILES
!insertmacro MUI_LANGUAGE "English"

; --- Close a running dock so the exe can be replaced -----------------------
; The dock restores the native taskbar on WM_CLOSE / normal exit, so closing
; it here is also the taskbar failsafe. Also signals any elevated
; `Dock.exe --cpu-sensor` sibling to restore fans and exit cleanly, waits on
; the exact owning PID of LiquidGlassDockWindow (never blanket taskkill /IM
; Dock.exe: F7), and waits until Dock.exe is unlocked on disk.
; Duplicated for the uninstaller: NSIS uninstaller functions must live in the
; `un.` namespace and cannot Call installer functions.
!macro CloseDockBody
  Push $0
  Push $1
  Push $2
  Push $3
  Push $4
  StrCpy $4 0

  ; 1) Signal any elevated Dock.exe --cpu-sensor worker for this user session
  ;    to restore fans to BIOS Auto and exit cleanly so Dock.exe is unlocked.
  ;    EVENT_MODIFY_STATE = 0x0002.
  System::Call 'kernel32::OpenEventW(i 0x0002, i 0, w "Local\HoverDockCpuSensor.Shutdown") p .r0'
  ${If} $0 <> 0
    System::Call 'kernel32::SetEvent(p r0)'
    System::Call 'kernel32::CloseHandle(p r0)'
    StrCpy $4 1
  ${EndIf}

  ; 2) Close the interactive dock cleanly via WM_CLOSE and wait on its exact
  ;    owning PID (never blanket-kill unrelated processes by image name).
  FindWindow $0 "LiquidGlassDockWindow" ""
  ${If} $0 <> 0
    StrCpy $2 0
    System::Call 'user32::GetWindowThreadProcessId(p r0, *i .r2)'
    StrCpy $3 0
    ${If} $2 <> 0
      ; SYNCHRONIZE (0x00100000) | PROCESS_TERMINATE (0x0001)
      System::Call 'kernel32::OpenProcess(i 0x00100001, i 0, i r2) p .r3'
    ${EndIf}
    System::Call 'user32::PostMessageW(p r0, i 16, p 0, p 0)' ; WM_CLOSE
    ${If} $3 <> 0
      System::Call 'kernel32::WaitForSingleObject(p r3, i 10000) i .r1'
      ${If} $1 <> 0 ; not WAIT_OBJECT_0: force-terminate only this exact PID
        System::Call 'kernel32::TerminateProcess(p r3, i 0)'
        System::Call 'kernel32::WaitForSingleObject(p r3, i 3000)'
      ${EndIf}
      System::Call 'kernel32::CloseHandle(p r3)'
    ${Else}
      IntOp $1 0 + 0
      ${DoWhile} $1 < 50
        Sleep 200
        IntOp $1 $1 + 1
        FindWindow $0 "LiquidGlassDockWindow" ""
        ${If} $0 = 0
          ${ExitDo}
        ${EndIf}
      ${Loop}
      Sleep 800
    ${EndIf}
  ${EndIf}

  ; 3) Wait until $INSTDIR\Dock.exe is writable (covers final image unmap and
  ;    --cpu-sensor exiting after SetEvent).
  ${If} $4 = 1
    StrCpy $3 30 ; up to 3 s when --cpu-sensor was signaled
  ${Else}
    StrCpy $3 10 ; up to 1 s otherwise
  ${EndIf}
  IntOp $1 0 + 0
  ${DoWhile} $1 < $3
    ${IfNot} ${FileExists} "$INSTDIR\${APPEXE}"
      ${ExitDo}
    ${EndIf}
    ; GENERIC_WRITE (0x40000000), share=0, OPEN_EXISTING (3), NORMAL (0x80)
    System::Call 'kernel32::CreateFileW(w "$INSTDIR\${APPEXE}", i 0x40000000, i 0, p 0, i 3, i 0x80, p 0) p .r0'
    ${If} $0 <> -1
    ${AndIf} $0 <> 0
      System::Call 'kernel32::CloseHandle(p r0)'
      ${ExitDo}
    ${EndIf}
    Sleep 100
    IntOp $1 $1 + 1
  ${Loop}

  Pop $4
  Pop $3
  Pop $2
  Pop $1
  Pop $0
!macroend

Function CloseRunningDock
  !insertmacro CloseDockBody
FunctionEnd

Function un.CloseRunningDock
  !insertmacro CloseDockBody
FunctionEnd

Section "Install"
  SetOutPath "$INSTDIR"
  Call CloseRunningDock
  ; Remove any leftover backups from earlier rename-aside updates.
  Delete "$INSTDIR\${APPEXE}.*.old"
  Delete "$INSTDIR\${APPEXE}.old"
  ClearErrors
  File "${SRCBIN}"
  IfErrors 0 exe_replaced
    ; Dock.exe is still mapped (e.g. an older elevated --cpu-sensor worker that
    ; predates the shutdown event). Windows allows renaming a running image in
    ; the same directory so the new binary can take its place cleanly.
    System::Call 'kernel32::GetTickCount64() l .r0'
    StrCpy $1 "$INSTDIR\${APPEXE}.$0.old"
    ClearErrors
    Rename "$INSTDIR\${APPEXE}" "$1"
    IfErrors replace_failed
      Delete /REBOOTOK "$1"
      ClearErrors
      File "${SRCBIN}"
      IfErrors 0 exe_replaced
        Rename "$1" "$INSTDIR\${APPEXE}"
        Goto replace_failed
  replace_failed:
    DetailPrint "Failed to replace ${APPEXE} (file in use?). Aborting without changing Version."
    Abort
  exe_replaced:
  WriteUninstaller "$INSTDIR\Uninstall.exe"

  ; Install location + Add/Remove Programs entry (per-user hive, no admin).
  WriteRegStr HKCU "Software\Hoverdock" "InstallDir" "$INSTDIR"
  WriteRegStr HKCU "Software\Hoverdock" "Version" "${VERSION}"
  WriteRegStr HKCU "${UNINSTALLKEY}" "DisplayName" "${APPNAME}"
  WriteRegStr HKCU "${UNINSTALLKEY}" "DisplayVersion" "${VERSION}"
  WriteRegStr HKCU "${UNINSTALLKEY}" "Publisher" "${PUBLISHER}"
  WriteRegStr HKCU "${UNINSTALLKEY}" "InstallLocation" "$INSTDIR"
  WriteRegStr HKCU "${UNINSTALLKEY}" "UninstallString" "$INSTDIR\Uninstall.exe"
  WriteRegDWORD HKCU "${UNINSTALLKEY}" "NoModify" 1
  WriteRegDWORD HKCU "${UNINSTALLKEY}" "NoRepair" 1

  ; Start Menu shortcuts.
  CreateDirectory "$SMPROGRAMS\${APPNAME}"
  CreateShortcut "$SMPROGRAMS\${APPNAME}\${APPNAME}.lnk" "$INSTDIR\${APPEXE}"
  CreateShortcut "$SMPROGRAMS\${APPNAME}\Uninstall.lnk" "$INSTDIR\Uninstall.exe"

  ; Desktop shortcut on interactive installs only (IfSilent = /S auto-update).
  IfSilent skipDesktop 0
    CreateShortcut "$DESKTOP\${APPNAME}.lnk" "$INSTDIR\${APPEXE}"
  skipDesktop:

  ; Launch-at-startup default: on for fresh installs so the dock survives
  ; reboot; the in-app Settings toggle owns both entries afterwards. Silent
  ; re-installs (auto-update) never clobber an explicit user choice.
  ;
  ; Two channels for speed: the Run key alone is delayed by Explorer after
  ; logon (~10-30 s of visible native taskbar). A logon-triggered scheduled
  ; task with no delay fires much earlier, so the dock hides the taskbar
  ; sooner. Both launch the same exe; the single-instance mutex makes the
  ; loser exit instantly. StartupDelayInMSec=0 removes the Explorer delay
  ; for the Run fallback.
  ReadRegStr $0 HKCU "Software\Microsoft\Windows\CurrentVersion\Run" "${RUNVALUE}"
  ${If} $0 == ""
    ; No prior choice: enable. An existing value (even for an older path) is
    ; left alone here; the dock repairs stale paths on next launch.
    WriteRegStr HKCU "Software\Microsoft\Windows\CurrentVersion\Run" "${RUNVALUE}" '"$INSTDIR\${APPEXE}"'
    WriteRegDWORD HKCU "Software\Microsoft\Windows\CurrentVersion\Explorer\Serialize" "StartupDelayInMSec" 0
    WriteRegDWORD HKCU "Software\Microsoft\Windows\CurrentVersion\Explorer\Serialize" "WaitForIdleState" 0
  ${EndIf}
  ; Startup::SyncWithConfig in Dock.exe creates/repairs the COM logon task
  ; asynchronously with DisallowStartIfOnBatteries=false and PT0S delay.
SectionEnd

Section "Uninstall"
  Call un.CloseRunningDock
  ExecWait '"$SYSDIR\schtasks.exe" /Delete /TN "${RUNVALUE}" /F' $0
  Delete "$INSTDIR\${APPEXE}"
  Delete "$INSTDIR\${APPEXE}.*.old"
  Delete "$INSTDIR\${APPEXE}.old"
  RMDir /r "$INSTDIR\cpu-temp"
  ; Stop elevated CPU sensor (Dock.exe --cpu-sensor) and legacy .NET helper.
  ExecWait '"$SYSDIR\schtasks.exe" /End /TN "HoverDockCpuSensor"' $0
  ExecWait '"$SYSDIR\schtasks.exe" /Delete /F /TN "HoverDockCpuSensor"' $0
  ExecWait '"$SYSDIR\schtasks.exe" /End /TN "HoverDockCpuTemp"' $0
  ExecWait '"$SYSDIR\taskkill.exe" /F /IM DockCpuTemp.exe' $0
  ExecWait '"$SYSDIR\schtasks.exe" /Delete /F /TN "HoverDockCpuTemp"' $0
  ; Search full-disk indexer task (per-user, user may delete it). The indexer
  ; copy under Program Files is admin-owned and stays until removed by an admin.
  nsExec::Exec `"$SYSDIR\WindowsPowerShell\v1.0\powershell.exe" -NoProfile -NonInteractive -Command "Get-ScheduledTask -TaskName 'HoverdockMftIndex-*' -ErrorAction SilentlyContinue | Unregister-ScheduledTask -Confirm:$$false"`
  Pop $0
  ; Legacy "Hoverdock Automatic" plan from older versions (fixed GUID): hand
  ; the machine back to Balanced when it is the active plan, then delete it.
  nsExec::Exec `"$SYSDIR\WindowsPowerShell\v1.0\powershell.exe" -NoProfile -NonInteractive -Command "if ((powercfg /getactivescheme) -match 'a5cc14c9-7d82-4ffc-a698-225beed1e73f') { powercfg /setactive SCHEME_BALANCED }; powercfg /delete a5cc14c9-7d82-4ffc-a698-225beed1e73f"`
  Pop $0
  Delete "$INSTDIR\Uninstall.exe"
  RMDir "$INSTDIR"
  Delete "$SMPROGRAMS\${APPNAME}\${APPNAME}.lnk"
  Delete "$SMPROGRAMS\${APPNAME}\Uninstall.lnk"
  RMDir "$SMPROGRAMS\${APPNAME}"
  Delete "$DESKTOP\${APPNAME}.lnk"
  DeleteRegValue HKCU "Software\Microsoft\Windows\CurrentVersion\Run" "${RUNVALUE}"
  DeleteRegKey HKCU "${UNINSTALLKEY}"
  DeleteRegKey HKCU "Software\Hoverdock"
SectionEnd

; Silent installs (auto-update) always relaunch so the new build opens.
Function .onInstSuccess
  IfSilent 0 +2
    Exec '"$INSTDIR\${APPEXE}"'
FunctionEnd
