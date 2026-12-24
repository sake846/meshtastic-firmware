---
name: t-deck-plus-mui-build
description: Build MUI-capable firmware for the LilyGO T-Deck Plus in the Meshtastic firmware repository, and flash it only when explicitly requested and the ESP32-S3 port is confirmed.
---

# T-Deck Plus MUI firmware

Use this skill for the LilyGO T-Deck Plus target in the Meshtastic firmware checkout.

## Build

- Read AGENTS.md and .github/copilot-instructions.md before source changes. Before building, run `git status --short --branch`, inspect the complete firmware diff, and commit all reviewed changes that belong to this build. Run `trunk fmt` before committing and stage only reviewed paths. Leave unrelated changes untouched; if unrelated or unexplained dirty paths remain, stop and report them rather than building from an ambiguous tree. Never stash or discard user work. Record the firmware commit used for the build.
- The MUI source is the sibling checkout `..\meshtastic-device-ui`. Check its status and `git rev-parse HEAD`. Read that checkout's agent instructions before source changes. Commit reviewed UI changes that belong to this build before resolving the dependency; if unrelated or unexplained dirty paths remain, stop and report them. Do not build from uncommitted UI changes. Record and report the resulting full UI commit SHA.
- Build MUI from that local UI checkout, even when the latest local commit has not been pushed. Keep the tracked `platformio.ini` pin portable: create a temporary copy beside it, replace only the `meshtastic-device-ui` archive URL in `[device-ui_base]` with a PlatformIO local-folder spec (`file:///` plus the resolved UI path with `/` separators), store the temporary config path in `$projectConfig`, and pass it with `pio run --project-conf $projectConfig`. Remove the temporary config in a `finally` block. Clear only `.pio/libdeps/t-deck-tft/meshtastic-device-ui` before the build so PlatformIO installs the selected local source instead of reusing a stale copy. Do not commit the temporary config or a machine-specific path.
- Include the short UI commit in the archive directory name, for example `<sanitized-branch>-<firmware-short>-ui-<ui-short>`, so the artifact identifies both source commits.
- Use the t-deck-tft environment from variants/esp32s3/t-deck/platformio.ini. It builds the 320x240 TFT target with MUI.
- From the repository root, run `pio run --project-conf <temp-file> -e t-deck-tft` and confirm PlatformIO reports SUCCESS.

- Confirm the generated manifest under .pio/build/t-deck-tft names platformioTarget t-deck-tft and has_mui true. The firmware binary is firmware-t-deck-tft-*.bin in that directory.
- Do not flash unless the user explicitly asks.
- After SUCCESS and manifest validation, before another build or clean can replace .pio output, archive every .bin listed in the successful manifest, the matching .factory.bin when present, and the .mt.json manifest. Use a new directory under release/firmware-images/<sanitized-branch>-<firmware-short>-ui-<ui-short>/t-deck-tft/<timestamp>. Confirm the destination is ignored with git check-ignore; release/ is excluded by this firmware repository's .gitignore. Never reuse or overwrite an existing archive. Compare each copied file with its source by size and SHA-256. Write one uppercase SHA-256, two spaces, and the filename per line in SHA256SUMS.txt. Stop before flashing if any archive or verification step fails. Keep the exact archive directory for the flash step.

### Windows long-path workaround

Only use this if the first build fails while extracting a deeply nested ESP32 framework file because Windows long-path support is disabled. Map the PlatformIO core to a free drive letter; never overwrite an existing drive mapping. For example:

    $pioCore = Join-Path $env:USERPROFILE '.platformio'
    if (Test-Path 'X:\') { throw 'X: is already in use; choose a free drive letter.' }
    subst X: $pioCore
    $env:PLATFORMIO_CORE_DIR = 'X:\'
    if (Test-Path '.pio\pio-core-stable') {
        $env:PYTHONPATH = Join-Path (Get-Location) '.pio\pio-core-stable'
    }
    $env:PYTHONUTF8 = '1'
    $env:PYTHONIOENCODING = 'utf-8'
    python -m platformio run --project-conf $projectConfig -e t-deck-tft

If X: is occupied, choose another unused letter and use it consistently. Keep the mapping while using PlatformIO packages under that core.

## Known USB identity

The connected T-Deck Plus was observed as `COM16`, USB Serial/JTAG `VID:PID=303A:1001`, `SER=CC:BA:97:00:47:2C` on 2026-12-20. `SER` is the stable USB hardware address (MAC-format); COM numbers can change. Immediately before `chip-id` and again after its reset, run `python -m platformio device list`, ignore `com0com`, and select the physical device by matching both VID/PID and the full SER value. Do not rely on COM16 alone.

## Flash

- Enumerate ports immediately before flashing with python -m platformio device list. Select the current USB serial port whose hardware ID is Espressif VID:PID 303A:1001; do not guess a remembered COM number.
- If Windows lists the port but opening it fails with device error 31, stop retrying. Ask the user to reconnect the USB cable and enter download mode, then enumerate ports again.
- Do not invoke PlatformIO's `upload` target for this workflow; it also runs the build. Flash only a previously built app image. Stop if a matching successful image is not available.
- Use the exact archive directory printed by the build step. If flashing in a later turn, choose the archive matching the requested branch, commit, and environment, then use its copied manifest; do not select an image only because its timestamp is newest.
- Require the manifest to identify target `t-deck-tft`, MCU `esp32s3`, `has_mui=true`, and standard app0 offset `0x10000`. Flash only the non-factory app `.bin`; this preserves the bootloader, partition table, NVS, and LittleFS.
- Verify the device with esptool `chip-id`, then enumerate ports again because that command resets the board. Confirm the current port still has VID/PID `303A:1001` before flashing:

  $env:PYTHONUTF8 = '1'
  $env:PYTHONIOENCODING = 'utf-8'
  $pioCore = $env:PLATFORMIO_CORE_DIR
  if (-not $pioCore) { $pioCore = Join-Path $env:USERPROFILE '.platformio' }
  $esptoolPath = Join-Path $pioCore 'packages\tool-esptoolpy\esptool.py'
  $expectedUsbSerial = 'CC:BA:97:00:47:2C'
  $port = 'COM16' # Current mapping only; set from the latest list by matching $expectedUsbSerial.
  $archiveDir = 'release\firmware-images\<sanitized-branch>-<firmware-short>-ui-<ui-short>\t-deck-tft\<timestamp>' # Set to the exact directory printed by the build step.
  $manifestFile = Get-ChildItem $archiveDir -Filter '*.mt.json' -File | Sort-Object LastWriteTime -Descending | Select-Object -First 1
  if (-not $manifestFile) { throw 'The successful T-Deck Plus build manifest is missing.' }
  $manifest = Get-Content -Raw $manifestFile.FullName | ConvertFrom-Json
  if ($manifest.platformioTarget -ne 't-deck-tft' -or $manifest.mcu -ne 'esp32s3' -or -not $manifest.has_mui) { throw 'Build manifest does not match the T-Deck Plus MUI target.' }
  $app0 = @($manifest.part | Where-Object name -eq 'app0')
  $appImage = @($manifest.files | Where-Object { $_.part_name -eq 'app0' -and $_.name -like '*.bin' -and $_.name -notlike '*.factory.bin' })
  if ($app0.Count -ne 1 -or $app0[0].offset -ne '0x10000' -or $appImage.Count -ne 1) { throw 'Build manifest does not describe a standard T-Deck app0 image.' }
  $image = Join-Path $archiveDir $appImage[0].name
  $sumLine = Get-Content (Join-Path $archiveDir 'SHA256SUMS.txt') | Where-Object { $_ -match (' ' + [regex]::Escape($appImage[0].name) + '$') } | Select-Object -First 1
  if (-not $sumLine) { throw 'Archived T-Deck Plus app image checksum is missing.' }
  $expectedHash = ($sumLine -split '\s+')[0]
  $actualHash = (Get-FileHash -Algorithm SHA256 -LiteralPath $image).Hash
  if ($expectedHash -ne $actualHash) { throw 'Archived T-Deck Plus app image SHA-256 mismatch.' }
  if (-not (Test-Path -LiteralPath $image) -or (Get-Item -LiteralPath $image).Length -ne $appImage[0].bytes) { throw 'The manifest-matched T-Deck Plus app image is missing or incomplete.' }
  python $esptoolPath --chip esp32s3 --port $port --baud 460800 chip-id
  if ($LASTEXITCODE -ne 0) { throw 'T-Deck chip verification failed.' }
  # Confirm the esptool MAC matches $expectedUsbSerial.
  python -m platformio device list
  if ($LASTEXITCODE -ne 0) { throw 'Could not re-enumerate serial ports after chip verification.' }
  $port = 'COM16' # Reassign from the latest list to the port matching $expectedUsbSerial.
  python $esptoolPath --chip esp32s3 --port $port --baud 460800 --after hard-reset write-flash --compress 0x10000 $image
  if ($LASTEXITCODE -ne 0) { throw 'T-Deck Plus app flash failed.' }

  Do not use this app-only path for a factory install or a nonstandard partition layout.

- Do not flash the .factory.bin or LittleFS image for a routine firmware update. The LittleFS partition can contain user data such as maps.
- Treat upload as complete only after esptool reports “Hash of data verified.” and the board resets. A cp932 UnicodeEncodeError in progress output means the transfer was interrupted; set the UTF-8 environment variables above, recheck the port, and repeat the write before reporting success.
- Report the environment and verified upload result. Do not claim the MUI screen was visually checked unless it was observed live.
