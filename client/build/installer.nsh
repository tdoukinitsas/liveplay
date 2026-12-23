; Up to 2.6.0 a per-user install kept the server's accounts, output maps,
; preferences and encryption key beside liveplay-server.exe, and the uninstaller
; this installer is about to run deletes that whole folder. customInit is the
; last point before it does, so copy them to where the server looks from 2.6.1
; on (server/include/liveplay/core/data_dir.hpp). Never over a file that is
; already there: that one is current.
!macro keepServerFile NAME TEST
  ${if} ${FileExists} "$INSTDIR\resources\server-bin\${TEST}"
  ${andIfNot} ${FileExists} "$APPDATA\LivePlay Server\${TEST}"
    CreateDirectory "$APPDATA\LivePlay Server"
    CopyFiles /SILENT "$INSTDIR\resources\server-bin\${NAME}" "$APPDATA\LivePlay Server"
  ${endIf}
!macroend

; The server can be running with no LivePlay window open, and the stock check
; for that misses it (it looks for more than one process). The files of a
; running program can't be replaced, so the installer used to give up half way
; through with an error about uninstalling.
;
; Installing asks first, since a show may be running on it, and an update that
; installs itself in the background never stops it: that one waits for the next
; time. Uninstalling just stops it; the question was answered already.
!macro stopServer INSTALLING
  ${if} ${FileExists} "$INSTDIR\resources\server-bin\liveplay-server.exe"
    ; Opening it for writing fails while it runs, and tells the usual case, not
    ; running, without waiting for PowerShell to start.
    ClearErrors
    FileOpen $R0 "$INSTDIR\resources\server-bin\liveplay-server.exe" a
    ${ifNot} ${Errors}
      FileClose $R0
    ${else}
      ; By its path, so another copy is left alone, and through the
      ; environment, so an apostrophe in a user name doesn't end the string.
      ; Not Get-Process: this is a 32-bit PowerShell, and that can't tell the
      ; path of a 64-bit program.
      System::Call 'kernel32::SetEnvironmentVariable(t "LIVEPLAY_SERVER_EXE", t "$INSTDIR\resources\server-bin\liveplay-server.exe")'
      nsExec::Exec `"$SYSDIR\WindowsPowerShell\v1.0\powershell.exe" -NoProfile -Command "if (Get-CimInstance Win32_Process | ? { $$_.ExecutablePath -eq $$env:LIVEPLAY_SERVER_EXE }) { exit 0 } else { exit 1 }"`
      Pop $R0
      ${if} $R0 == 0
        !if ${INSTALLING} == 1
          ${if} ${Silent}
            SetErrorLevel 2
            Quit
          ${endIf}
          MessageBox MB_OKCANCEL|MB_ICONEXCLAMATION "LivePlay Server$\r$\n$\r$\n$(appRunning)" IDOK +2
          Quit
        !endif
        nsExec::Exec `"$SYSDIR\WindowsPowerShell\v1.0\powershell.exe" -NoProfile -Command "Get-CimInstance Win32_Process | ? { $$_.ExecutablePath -eq $$env:LIVEPLAY_SERVER_EXE } | % { Stop-Process -Id $$_.ProcessId -Force; Wait-Process -Id $$_.ProcessId -Timeout 10 -ErrorAction SilentlyContinue }"`
        Pop $R0
      ${endIf}
    ${endIf}
  ${endIf}
!macroend

!macro customUnInit
  !insertmacro stopServer 0
!macroend

!macro customInit
  !insertmacro stopServer 1
  !insertmacro keepServerFile "liveplay.json" "liveplay.json"
  !insertmacro keepServerFile "users.json"    "users.json"
  !insertmacro keepServerFile "outputs.json"  "outputs.json"
  !insertmacro keepServerFile "secret.key"    "secret.key"
  !insertmacro keepServerFile "prefs"         "prefs\*.*"
!macroend

!macro customInstall
  ; Desktop shortcut for LivePlay Server
  CreateShortcut "$DESKTOP\LivePlay Server.lnk" \
    "$INSTDIR\resources\server-bin\liveplay-server.exe" \
    "--port 4480" \
    "$INSTDIR\resources\server-bin\liveplay-server.exe" 0

  ; Firewall rules so LAN auto-discovery works out of the box. They need
  ; administrator rights, which a normal per-user install doesn't have: there
  ; netsh refuses, and Windows asks about the firewall the first time LivePlay
  ; runs instead. Discovery uses
  ; inbound UDP: the server receiving client solicitations, the client
  ; receiving beacons / unicast replies. Program-scoped rules cover all the
  ; ports we use (UDP/4481 discovery + TCP/4480 control). Delete any stale
  ; rules first so re-installs don't pile up duplicates.
  nsExec::Exec 'netsh advfirewall firewall delete rule name="LivePlay Server (UDP-In)"'
  nsExec::Exec 'netsh advfirewall firewall delete rule name="LivePlay Server (TCP-In)"'
  nsExec::Exec 'netsh advfirewall firewall delete rule name="LivePlay Client (UDP-In)"'
  nsExec::Exec 'netsh advfirewall firewall add rule name="LivePlay Server (UDP-In)" dir=in action=allow protocol=UDP program="$INSTDIR\resources\server-bin\liveplay-server.exe" enable=yes profile=any'
  nsExec::Exec 'netsh advfirewall firewall add rule name="LivePlay Server (TCP-In)" dir=in action=allow protocol=TCP program="$INSTDIR\resources\server-bin\liveplay-server.exe" enable=yes profile=any'
  nsExec::Exec 'netsh advfirewall firewall add rule name="LivePlay Client (UDP-In)" dir=in action=allow protocol=UDP program="$INSTDIR\${APP_EXECUTABLE_FILENAME}" enable=yes profile=any'
!macroend

!macro customUnInstall
  Delete "$DESKTOP\LivePlay Server.lnk"

  ; Remove the firewall rules we added during install.
  nsExec::Exec 'netsh advfirewall firewall delete rule name="LivePlay Server (UDP-In)"'
  nsExec::Exec 'netsh advfirewall firewall delete rule name="LivePlay Server (TCP-In)"'
  nsExec::Exec 'netsh advfirewall firewall delete rule name="LivePlay Client (UDP-In)"'
!macroend
