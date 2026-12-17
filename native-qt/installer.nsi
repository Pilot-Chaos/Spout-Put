; Spout Put Native Qt Installer Script
; NSIS 3.x

!include "MUI2.nsh"

; General
Name "Spout Put"
!ifndef VERSION
!error "Pass /DVERSION=X.Y.Z to makensis; the installer version must match the packaged build."
!endif
!ifndef BUILD_BIN_DIR
!define BUILD_BIN_DIR "build\bin"
!endif
!ifndef OUTFILE
!define OUTFILE "dist\spout-put-setup.exe"
!endif
!define FIREWALL_RULE_UDP "Spout Put WebRTC UDP"
OutFile "${OUTFILE}"
InstallDir "$PROGRAMFILES64\Spout Put"
InstallDirRegKey HKLM "Software\SpoutPut" "InstallDir"
RequestExecutionLevel admin

; Version Info
VIProductVersion "${VERSION}.0"
VIAddVersionKey "ProductName" "Spout Put"
VIAddVersionKey "ProductVersion" "${VERSION}"
VIAddVersionKey "FileDescription" "Spout Put - Windows Spout Sender"
VIAddVersionKey "FileVersion" "${VERSION}"
VIAddVersionKey "CompanyName" "Pilot-Chaos"
VIAddVersionKey "LegalCopyright" "Copyright (c) 2026"

; Interface Settings
!define MUI_ABORTWARNING
!define MUI_ICON "resources\spout-put.ico"
!define MUI_UNICON "resources\spout-put.ico"

; Pages
!insertmacro MUI_PAGE_WELCOME
!insertmacro MUI_PAGE_DIRECTORY
!insertmacro MUI_PAGE_INSTFILES
!insertmacro MUI_PAGE_FINISH

!insertmacro MUI_UNPAGE_CONFIRM
!insertmacro MUI_UNPAGE_INSTFILES

; Languages
!insertmacro MUI_LANGUAGE "English"

Function EnsureSpoutPutClosed
    ; Avoid "Error opening file for writing" when Qt DLLs are still locked.
    nsExec::ExecToLog 'taskkill /F /T /IM spout-put.exe'
    Pop $0
    ; The receiver worker can outlive the publisher and lock its own executable on upgrade/uninstall.
    nsExec::ExecToLog 'taskkill /F /T /IM spout-put-receiver.exe'
    Pop $0
FunctionEnd

Function un.EnsureSpoutPutClosed
    ; Uninstaller needs its own function namespace in NSIS.
    nsExec::ExecToLog 'taskkill /F /T /IM spout-put.exe'
    Pop $0
    nsExec::ExecToLog 'taskkill /F /T /IM spout-put-receiver.exe'
    Pop $0
FunctionEnd

Function RemoveExistingInstall
    IfFileExists "$INSTDIR\uninstall.exe" 0 done
    DetailPrint "Existing install detected; running previous uninstaller..."
    ExecWait '"$INSTDIR\uninstall.exe" /S _?=$INSTDIR'
done:
FunctionEnd

Function AddFirewallRules
    DetailPrint "Adding Windows Firewall rules for Spout Put WebRTC..."
    ; Replace stale rules so upgrades keep the installed executable paths current.
    nsExec::ExecToLog 'netsh advfirewall firewall delete rule name="${FIREWALL_RULE_UDP}"'
    Pop $0
    nsExec::ExecToLog 'netsh advfirewall firewall add rule name="${FIREWALL_RULE_UDP}" dir=in action=allow program="$INSTDIR\spout-put.exe" protocol=UDP enable=yes profile=any'
    Pop $0
    StrCmp $0 "0" 0 firewall_add_failed
    nsExec::ExecToLog 'netsh advfirewall firewall add rule name="${FIREWALL_RULE_UDP}" dir=in action=allow program="$INSTDIR\spout-put-receiver.exe" protocol=UDP enable=yes profile=any'
    Pop $0
    StrCmp $0 "0" firewall_added firewall_add_failed
firewall_add_failed:
    DetailPrint "WARNING: Windows Firewall rule could not be added (netsh result: $0)."
    MessageBox MB_ICONEXCLAMATION|MB_OK "Spout Put was copied, but Windows Firewall could not be configured (result: $0). Direct viewer connections may be blocked. Allow inbound UDP for $INSTDIR\spout-put.exe and $INSTDIR\spout-put-receiver.exe in Windows Firewall, or ask your administrator if policy manages these rules." /SD IDOK
    Goto firewall_done
firewall_added:
    DetailPrint "Windows Firewall rules added for $INSTDIR\spout-put.exe and $INSTDIR\spout-put-receiver.exe."
firewall_done:
FunctionEnd

Function un.RemoveFirewallRules
    DetailPrint "Removing Windows Firewall rules for Spout Put WebRTC..."
    nsExec::ExecToLog 'netsh advfirewall firewall delete rule name="${FIREWALL_RULE_UDP}" program="$INSTDIR\spout-put.exe"'
    Pop $0
    nsExec::ExecToLog 'netsh advfirewall firewall delete rule name="${FIREWALL_RULE_UDP}" program="$INSTDIR\spout-put-receiver.exe"'
    Pop $0
    StrCmp $0 "0" firewall_removed
    DetailPrint "Windows Firewall rule was absent or could not be removed (netsh result: $0)."
firewall_removed:
FunctionEnd

; Installer Section
Section "Install"
    Call EnsureSpoutPutClosed
    Call RemoveExistingInstall
    Call EnsureSpoutPutClosed
    Sleep 600

    SetOutPath "$INSTDIR"

    ; Best effort cleanup of stale/legacy file names before copy.
    Delete /REBOOTOK "$INSTDIR\spout-put.exe"
    Delete /REBOOTOK "$INSTDIR\spout-put-receiver.exe"

    ; Main executable and receiver worker
    ClearErrors
    File "${BUILD_BIN_DIR}\spout-put.exe"
    File "${BUILD_BIN_DIR}\spout-put-receiver.exe"
    IfErrors 0 +3
    MessageBox MB_ICONSTOP|MB_OK "Spout Put is still running or files are locked. Close the app and retry setup."
    Abort
    File /nonfatal "${BUILD_BIN_DIR}\*.dll"
    File /nonfatal "${BUILD_BIN_DIR}\spout-put.ico"
    File /nonfatal "${BUILD_BIN_DIR}\RELEASE-NOTES.txt"

    ; Bundled FFmpeg - isolated under $INSTDIR\ffmpeg, never added to PATH.
    SetOutPath "$INSTDIR\ffmpeg"
    File /nonfatal /r "${BUILD_BIN_DIR}\ffmpeg\*.*"
    SetOutPath "$INSTDIR"

    Call AddFirewallRules

    ; Qt plugins - platforms
    SetOutPath "$INSTDIR\platforms"
    File "${BUILD_BIN_DIR}\platforms\qwindows.dll"

    ; Qt plugins - styles
    SetOutPath "$INSTDIR\styles"
    File /nonfatal "${BUILD_BIN_DIR}\styles\qmodernwindowsstyle.dll"

    ; Qt plugins - generic input
    SetOutPath "$INSTDIR\generic"
    File /nonfatal "${BUILD_BIN_DIR}\generic\*.dll"

    ; Qt plugins - image formats
    SetOutPath "$INSTDIR\imageformats"
    File /nonfatal "${BUILD_BIN_DIR}\imageformats\*.dll"

    ; Qt plugins - network information
    SetOutPath "$INSTDIR\networkinformation"
    File /nonfatal "${BUILD_BIN_DIR}\networkinformation\*.dll"

    ; Qt plugins - TLS
    SetOutPath "$INSTDIR\tls"
    File /nonfatal "${BUILD_BIN_DIR}\tls\*.dll"

    ; Bundled OBS scene-setup script. The app resolves it beside the exe
    ; (obs-scripts\setup-receiver-spout.lua); build-release.ps1 stages the same file into the zip
    ; and portable payload, so the installer must ship it too.
    SetOutPath "$INSTDIR\obs-scripts"
    File "${BUILD_BIN_DIR}\obs-scripts\setup-receiver-spout.lua"

    ; Create shortcuts
    SetOutPath "$INSTDIR"
    CreateDirectory "$SMPROGRAMS\Spout Put"
    CreateShortcut "$SMPROGRAMS\Spout Put\Spout Put.lnk" "$INSTDIR\spout-put.exe" "" "$INSTDIR\spout-put.exe"
    CreateShortcut "$SMPROGRAMS\Spout Put\Uninstall.lnk" "$INSTDIR\uninstall.exe"
    CreateShortcut "$DESKTOP\Spout Put.lnk" "$INSTDIR\spout-put.exe" "" "$INSTDIR\spout-put.exe"

    ; Registry
    WriteRegStr HKLM "Software\SpoutPut" "InstallDir" "$INSTDIR"
    WriteRegStr HKLM "Software\Microsoft\Windows\CurrentVersion\Uninstall\SpoutPut" "DisplayName" "Spout Put"
    WriteRegStr HKLM "Software\Microsoft\Windows\CurrentVersion\Uninstall\SpoutPut" "UninstallString" "$INSTDIR\uninstall.exe"
    WriteRegStr HKLM "Software\Microsoft\Windows\CurrentVersion\Uninstall\SpoutPut" "DisplayVersion" "${VERSION}"
    WriteRegStr HKLM "Software\Microsoft\Windows\CurrentVersion\Uninstall\SpoutPut" "DisplayIcon" "$INSTDIR\spout-put.exe"
    WriteRegStr HKLM "Software\Microsoft\Windows\CurrentVersion\Uninstall\SpoutPut" "Publisher" "Pilot-Chaos"
    WriteRegDWORD HKLM "Software\Microsoft\Windows\CurrentVersion\Uninstall\SpoutPut" "NoModify" 1
    WriteRegDWORD HKLM "Software\Microsoft\Windows\CurrentVersion\Uninstall\SpoutPut" "NoRepair" 1

    ; Create uninstaller
    WriteUninstaller "$INSTDIR\uninstall.exe"
SectionEnd

; Uninstaller Section
Section "Uninstall"
    Call un.EnsureSpoutPutClosed
    Call un.RemoveFirewallRules

    ; Remove files
    Delete "$INSTDIR\*.*"
    RMDir /r "$INSTDIR\platforms"
    RMDir /r "$INSTDIR\styles"
    RMDir /r "$INSTDIR\generic"
    RMDir /r "$INSTDIR\imageformats"
    RMDir /r "$INSTDIR\networkinformation"
    RMDir /r "$INSTDIR\tls"
    RMDir /r "$INSTDIR\ffmpeg"
    RMDir /r "$INSTDIR\obs-scripts"
    Delete "$INSTDIR\uninstall.exe"

    ; Remove directories
    RMDir "$INSTDIR"

    ; Remove shortcuts
    Delete "$SMPROGRAMS\Spout Put\Spout Put.lnk"
    Delete "$SMPROGRAMS\Spout Put\Uninstall.lnk"
    Delete "$DESKTOP\Spout Put.lnk"
    RMDir "$SMPROGRAMS\Spout Put"

    ; Remove registry
    DeleteRegKey HKLM "Software\Microsoft\Windows\CurrentVersion\Uninstall\SpoutPut"
    DeleteRegKey HKLM "Software\SpoutPut"
SectionEnd
