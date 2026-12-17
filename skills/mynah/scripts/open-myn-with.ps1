# Make an app the default for opening .myn files on Windows, for the current user.
# Usage: powershell -ExecutionPolicy Bypass -File open-myn-with.ps1 [C:\path\to\app.exe]
#        default: Visual Studio Code
# If you already picked an app for .myn through "Open with > Always", Windows keeps that choice;
# change it there instead.
param([string]$App = "")

if (-not $App) {
  $candidates = @(
    "$env:LOCALAPPDATA\Programs\Microsoft VS Code\Code.exe",
    "$env:ProgramFiles\Microsoft VS Code\Code.exe"
  )
  $App = $candidates | Where-Object { Test-Path $_ } | Select-Object -First 1
  if (-not $App) { Write-Output "Visual Studio Code not found. Give the path of the app."; exit 1 }
}
if (-not (Test-Path $App)) { Write-Output "App not found: $App"; exit 1 }

$classes = "HKCU:\Software\Classes"
$type = "Mynah.Script"
$command = '"' + $App + '" "%1"'

New-Item -Path "$classes\.myn" -Force | Out-Null
Set-ItemProperty -Path "$classes\.myn" -Name "(default)" -Value $type
Set-ItemProperty -Path "$classes\.myn" -Name "Content Type" -Value "text/plain"
Set-ItemProperty -Path "$classes\.myn" -Name "PerceivedType" -Value "text"

New-Item -Path "$classes\$type" -Force | Out-Null
Set-ItemProperty -Path "$classes\$type" -Name "(default)" -Value "Mynah script"
New-Item -Path "$classes\$type\shell\open\command" -Force | Out-Null
Set-ItemProperty -Path "$classes\$type\shell\open\command" -Name "(default)" -Value $command

# Tell Explorer that file associations changed.
$signature = '[DllImport("shell32.dll")] public static extern void SHChangeNotify(int eventId, int flags, IntPtr item1, IntPtr item2);'
$shell = Add-Type -MemberDefinition $signature -Name "MynahShell" -Namespace "Win32" -PassThru
$shell::SHChangeNotify(0x08000000, 0, [IntPtr]::Zero, [IntPtr]::Zero)

$now = (Get-ItemProperty -Path "$classes\$type\shell\open\command")."(default)"
Write-Output ".myn files now open with: $now"

$choice = "HKCU:\Software\Microsoft\Windows\CurrentVersion\Explorer\FileExts\.myn\UserChoice"
if (Test-Path $choice) {
  Write-Output "Note: an app was already chosen for .myn through 'Open with'. Windows uses that choice first."
}
