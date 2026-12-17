# Install the Mynah extension for VS Code on Windows for the current user.
# Usage: powershell -ExecutionPolicy Bypass -File install-vscode.ps1 [extensions-folder]
#        default: %USERPROFILE%\.vscode\extensions
# Restart VS Code afterwards.
param([string]$TargetDir = "$env:USERPROFILE\.vscode\extensions")

$source = Join-Path $PSScriptRoot "..\vscode"
$package = Join-Path $source "package.json"
if (-not (Test-Path $package)) { Write-Output "Extension files not found: $source"; exit 1 }

$version = (Get-Content $package -Raw | ConvertFrom-Json).version
$target = Join-Path $TargetDir "sogwon.mynah-$version"

New-Item -ItemType Directory -Path $TargetDir -Force | Out-Null
Get-ChildItem -Path $TargetDir -Filter "sogwon.myna*-*" -ErrorAction SilentlyContinue | Where-Object { $_.Name -match "^sogwon\.mynah?-" } | Remove-Item -Recurse -Force
Copy-Item -Path $source -Destination $target -Recurse

Write-Output "Installed: $target"
Write-Output "Restart VS Code to use it."
