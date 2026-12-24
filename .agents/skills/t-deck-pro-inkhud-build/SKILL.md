---
name: t-deck-pro-inkhud-build
description: Build InkHUD firmware for the LilyGO T-Deck Pro in the Meshtastic firmware checkout. Use the t-deck-pro-inkhud target.
---

# T-Deck Pro InkHUD

Use only the InkHUD configuration requested for T-Deck Pro.

## Build

- Read AGENTS.md and .github/copilot-instructions.md before source changes. Before building, run `git status --short --branch`, inspect the complete diff, and commit all reviewed changes that belong to this build. Run `trunk fmt` before committing and stage only reviewed paths. Leave unrelated changes untouched; if unrelated or unexplained dirty paths remain, stop and report them rather than building from an ambiguous tree. Never stash or discard user work. Record the firmware commit used for the build.
- Run `pio run -e t-deck-pro-inkhud` from `variants/esp32s3/t-deck-pro/platformio.ini`. Do not substitute `t-deck-pro`; it omits InkHUD.
- Build one PlatformIO target at a time.
- Require a successful manifest under `.pio/build/t-deck-pro-inkhud/` matching target `t-deck-pro-inkhud`, MCU `esp32s3`, `has_inkhud=true`, `has_mui=false`, and app0 offset `0x10000`.
- This InkHUD target has `has_mui=false`; it does not use the MUI library dependency. Do not change the `meshtastic-device-ui` dependency for this target.
- Archive every manifest-listed artifact and the manifest to a new ignored directory at `release/firmware-images/<branch>-<short-commit>/t-deck-pro-inkhud/<timestamp>/`. Confirm the path with `git check-ignore`; verify copied sizes and SHA-256 hashes and write `SHA256SUMS.txt`. Never overwrite an archive.

## Known USB identity

The connected T-Deck Pro was observed as `COM19`, USB Serial/JTAG `VID:PID=303A:1001`, `SER=28:37:2F:91:52:6C` on 2026-12-20. `SER` is the stable USB hardware address (MAC-format); COM numbers can change. Immediately before flashing, run `pio device list`, ignore `com0com`, and select the physical device by matching both VID/PID and the full SER value. Do not rely on COM19 alone.

## Flash

Flash only when explicitly requested. Identify the current device/port and confirm ESP32-S3 before writing. Verify the archived manifest and checksum; write only app0 at its manifest offset for routine updates. Follow the board's DFU/download-mode requirements. Do not flash factory or filesystem images, or run PlatformIO upload just to repeat the build. Require esptool hash verification and reset before reporting success.
