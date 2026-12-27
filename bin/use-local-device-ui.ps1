$ErrorActionPreference = 'Stop'

$firmwareRoot = Split-Path -Parent $PSScriptRoot
$uiRepo = Join-Path (Split-Path -Parent $firmwareRoot) 'meshtastic-device-ui'
$uiCommit = git -C $uiRepo rev-parse --verify HEAD
if ($LASTEXITCODE -ne 0) { throw 'Could not resolve the local meshtastic-device-ui commit.' }

$pioDir = Join-Path $firmwareRoot '.pio'
New-Item -ItemType Directory -Path $pioDir -Force | Out-Null
$archive = Join-Path $pioDir "meshtastic-device-ui-$uiCommit.zip"
if (-not (Test-Path -LiteralPath $archive)) {
    $tempArchive = "$archive.$PID.tmp"
    try {
        git -C $uiRepo archive --format=zip --output=$tempArchive $uiCommit
        if ($LASTEXITCODE -ne 0) { throw "Could not export meshtastic-device-ui commit $uiCommit." }
        Move-Item -LiteralPath $tempArchive -Destination $archive
    } finally {
        if (Test-Path -LiteralPath $tempArchive) { Remove-Item -LiteralPath $tempArchive }
    }
}

$package = 'meshtastic-device-ui=file://' + $archive.Replace('\', '/')
$config = @'
[env:t-deck-tft]
lib_deps =
  ${env:t-deck.lib_deps}
  {device-ui}

[env:tlora-pager-tft]
lib_deps =
  ${env:tlora-pager.lib_deps}
  {device-ui}

[env:t-watch-ultra-tft]
lib_deps =
  ${env:t-watch-ultra.lib_deps}
  {device-ui}
'@
[IO.File]::WriteAllText((Join-Path $pioDir 'device-ui-local.ini'), $config.Replace('{device-ui}', $package))
Write-Output $uiCommit
