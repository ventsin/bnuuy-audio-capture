# Plays scripts/tone.wav in a loop for the given number of seconds, then exits.
# Usage: powershell -File scripts\play.ps1 <seconds>
param([int]$Seconds = 60)
$ErrorActionPreference = "Stop"
$wav = "$PSScriptRoot\tone.wav"
if (-not (Test-Path $wav)) { Write-Error "missing $wav (run gen-tone.ps1 first)"; exit 1 }
$player = New-Object System.Media.SoundPlayer($wav)
$player.PlayLooping()
Write-Output "playing $wav (pid $PID) for ${Seconds}s..."
Start-Sleep -Seconds $Seconds
$player.Stop()
