---
name: tlora-pager-mui-build
description: Build and flash MUI-capable firmware for the Meshtastic T-Lora Pager. Use for this Pager target when the MUI menu must be present.
---

# Build MUI firmware for T-Lora Pager

Use this skill only in the Meshtastic firmware checkout when the requested target is a T-Lora Pager and MUI support is required.

## Select the correct environment

- Read the repository's `AGENTS.md` and `.github/copilot-instructions.md` before source changes. Before building, run `git status --short --branch`, inspect the complete firmware diff, and commit all reviewed changes that belong to this build. Run `trunk fmt` before committing and stage only reviewed paths. Leave unrelated changes untouched; if unrelated or unexplained dirty paths remain, stop and report them rather than building from an ambiguous tree. Never stash or discard user work. Record the firmware commit used for the build.
- Use `[env:tlora-pager-tft]` in `variants/esp32s3/tlora-pager/platformio.ini`. It enables `HAS_TFT` and pulls in the MUI display dependencies.
- Do not use `[env:tlora-pager]` for this task. It is the non-TFT Pager environment and does not include the `Switch to MUI` menu item.

## Use the latest local UI commit

- The MUI source is the sibling checkout `..\meshtastic-device-ui`. Check its status and `git rev-parse HEAD`. Read that checkout's agent instructions before source changes. Commit reviewed UI changes that belong to this build before resolving the dependency; if unrelated or unexplained dirty paths remain, stop and report them. Do not build from uncommitted UI changes. Record and report the resulting full UI commit SHA.
- Build from that local UI checkout, including commits that have not been pushed. Keep tracked `platformio.ini` portable: create a temporary copy beside it, replace only the `meshtastic-device-ui` archive URL in `[device-ui_base]` with a PlatformIO local-folder spec (`file:///` plus the resolved UI path with `/` separators), store its path in `$projectConfig`, and pass it with `pio run --project-conf $projectConfig`. Remove the temporary config in a `finally` block. Clear only `.pio/libdeps/tlora-pager-tft/meshtastic-device-ui` before the build so PlatformIO installs the selected local source instead of reusing a stale copy. Do not commit the temporary config or a machine-specific path.
- Include the short UI commit in the archive directory name, for example `<sanitized-branch>-<firmware-short>-ui-<ui-short>`, so the artifact identifies both source commits.

## Build and verify

Run `pio run --project-conf <temp-file> -e tlora-pager-tft` from the firmware repository root.

If `pio` is not on `PATH`, use `python -m platformio run --project-conf $projectConfig -e tlora-pager-tft` with the environment setup described in [Windows PlatformIO notes](references/windows-pio.md).

Confirm the build ends with `[SUCCESS]`. Read the newest `.mt.json` manifest under `.pio/build/tlora-pager-tft/` and select the firmware file whose `part_name` is `app0`. Verify the manifest reports MCU `esp32s3`, app0 offset `0x10000`, and that the app binary contains `Switch to MUI`. Do not select the `.factory.bin` for a normal app update.

```powershell
$buildDir = '.pio\build\tlora-pager-tft'
$manifestFile = Get-ChildItem $buildDir -Filter '*.mt.json' |
    Sort-Object LastWriteTime -Descending |
    Select-Object -First 1
if (-not $manifestFile) { throw 'Firmware manifest was not generated.' }
$manifest = Get-Content $manifestFile.FullName -Raw | ConvertFrom-Json
$appPartition = $manifest.part | Where-Object name -eq 'app0' | Select-Object -First 1
$appFile = $manifest.files | Where-Object part_name -eq 'app0' | Select-Object -First 1
if ($manifest.mcu -ne 'esp32s3' -or -not $appPartition -or $appPartition.offset -ne '0x10000' -or -not $appFile) {
    throw 'Unexpected T-Lora Pager app partition; do not flash.'
}
$appBin = Join-Path $buildDir $appFile.name
$ascii = [Text.Encoding]::ASCII.GetString([IO.File]::ReadAllBytes($appBin))
if (-not $ascii.Contains('Switch to MUI')) { throw 'MUI menu label is missing from the app binary.' }
```

`src/graphics/draw/MenuHandler.cpp` adds the option under `#if HAS_TFT`.

## Preserve build images

Immediately after SUCCESS and the manifest/MUI checks, before any later build or clean can replace .pio output, archive every .bin listed in the successful manifest, the matching .factory.bin when present, and the .mt.json manifest. Use a new directory under release/firmware-images/<sanitized-branch>-<firmware-short>-ui-<ui-short>/tlora-pager-tft/<timestamp>. Confirm the destination is ignored with git check-ignore; release/ is excluded by this firmware repository's .gitignore. Never reuse or overwrite an existing archive. Compare each copied file with its source by size and SHA-256. Write one uppercase SHA-256, two spaces, and the filename per line in SHA256SUMS.txt. Stop before flashing if any archive or verification step fails. Keep the exact archive directory for the flash step.

A string check confirms the correct build target, but does not prove the device display was visually checked.

## Known USB identity

The connected T-Lora Pager was observed as `COM11`, USB Serial/JTAG `VID:PID=303A:1001`, `SER=10:20:BA:34:0F:7C` on 2026-12-20. During its flash, esptool reported the same value as the chip MAC. Match the full SER value from the current `pio device list`; COM numbers can change, so do not rely on COM11 alone.

## Flash only when requested

Flash only when the user explicitly requests writing. Immediately before the write, run `pio device list` and identify the Pager's physical ESP32-S3 USB-Serial/JTAG port by VID/PID `303A:1001`; ignore virtual `com0com` ports. Never hard-code a COM number from an earlier session.

Write only the archived app0 image at the app0 offset in the archived manifest. Never flash directly from .pio/build. When flashing in a later turn, use the exact archive for the requested branch, commit, and target. This avoids re-running PlatformIO's build graph and preserves NVS and the filesystem. Do not flash the `.factory.bin`, erase the device, or upload a filesystem image for a normal firmware update.

```powershell
$port = 'COMx' # Set to the port just verified with pio device list.
$archiveDir = 'release\firmware-images\<sanitized-branch>-<firmware-short>-ui-<ui-short>\tlora-pager-tft\<timestamp>' # Set this to the exact directory printed by the archive step.
$archiveManifestFile = Get-ChildItem $archiveDir -Filter '*.mt.json' -File | Select-Object -First 1
if (-not $archiveManifestFile) { throw 'Archived Pager build manifest is missing.' }
$manifest = Get-Content $archiveManifestFile.FullName -Raw | ConvertFrom-Json
$appPartition = $manifest.part | Where-Object name -eq 'app0' | Select-Object -First 1
$appFile = $manifest.files | Where-Object part_name -eq 'app0' | Select-Object -First 1
if ($manifest.mcu -ne 'esp32s3' -or -not $appPartition -or $appPartition.offset -ne '0x10000' -or -not $appFile) {
    throw 'Archived Pager manifest does not describe the expected app0 image.'
}
$appBin = Join-Path $archiveDir $appFile.name
$sumLine = Get-Content (Join-Path $archiveDir 'SHA256SUMS.txt') | Where-Object { $_ -match ('  ' + [regex]::Escape($appFile.name) + '$') } | Select-Object -First 1
if (-not $sumLine) { throw 'Archived Pager app image checksum is missing.' }
$expectedHash = ($sumLine -split '\s+')[0]
$actualHash = (Get-FileHash -Algorithm SHA256 -LiteralPath $appBin).Hash
if ($expectedHash -ne $actualHash) { throw 'Archived Pager app image SHA-256 mismatch.' }
if (-not (Test-Path -LiteralPath $appBin) -or (Get-Item -LiteralPath $appBin).Length -ne $appFile.bytes) { throw 'Archived Pager app image is missing or incomplete.' }
$ascii = [Text.Encoding]::ASCII.GetString([IO.File]::ReadAllBytes($appBin))
if (-not $ascii.Contains('Switch to MUI')) { throw 'MUI menu label is missing from the archived app binary.' }
$python = (Get-Command python -ErrorAction Stop).Source
$esptool = Join-Path $env:USERPROFILE '.platformio\packages\tool-esptoolpy\esptool.py'
if (-not (Test-Path $esptool)) { throw "esptool.py not found: $esptool" }
$env:PYTHONIOENCODING = 'utf-8' # Prevent cp932 from failing on esptool's progress bar.
$esptoolArgs = @('--chip', 'esp32s3', '--port', $port, '--baud', '460800', '--before', 'default-reset', '--after', 'hard-reset', 'write-flash', '-z', '--flash-mode', 'dio', '--flash-freq', '80m', '--flash-size', 'detect', $appPartition.offset, $appBin)
& $python $esptool @esptoolArgs
if ($LASTEXITCODE -ne 0) { throw 'Pager firmware flash failed.' }
```

Confirm output contains `Hash of data verified.` and `Hard resetting via RTS pin...`. If a write attempt fails after flashing starts and before hash verification, treat the image as incomplete; re-detect the port and repeat the same app0 write once. Stop if verification fails again. Do not claim the screen shows `Switch to MUI` unless the live display was observed.

## Build errors

- For Windows PlatformIO cache-lock, serial-port permission, or Python encoding failures, read [Windows PlatformIO notes](references/windows-pio.md).
- Fix MUI source errors in the `meshtastic-device-ui` repository/branch and pin that exact commit in the firmware `lib_deps`. Never patch the cached source under `.pio/libdeps`.
- Keep firmware-specific workarounds in the firmware checkout's tracked variant scripts. Do not edit generated files under `.pio/libdeps` as a persistent fix.
