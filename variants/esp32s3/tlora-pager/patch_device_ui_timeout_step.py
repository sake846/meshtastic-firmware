Import("env")

from pathlib import Path

device_ui_source = (
    Path(env.subst("$PROJECT_LIBDEPS_DIR"))
    / env.subst("$PIOENV")
    / "meshtastic-device-ui"
    / "source"
    / "graphics"
    / "DeviceGUI.cpp"
)
if not device_ui_source.is_file():
    raise RuntimeError(f"Pager device UI source not found: {device_ui_source}")

source = device_ui_source.read_bytes()
newline = b"\r\n" if b"\r\n" in source else b"\n"

old = b"""        data->enc_diff = pagerMoveFocus(group, diff) ? 0 : (editingSlider ? adjustedDiff : diff);"""
new = b"""        int32_t encDiff = pagerMoveFocus(group, diff) ? 0 : (editingSlider ? adjustedDiff : diff);
        if (editingSlider && focusTarget == objects.screen_timeout_slider &&
            lv_slider_get_value(focusTarget) + encDiff > 5) {
            if (encDiff > INT16_MAX / 5)
                encDiff = INT16_MAX / 5;
            else if (encDiff < INT16_MIN / 5)
                encDiff = INT16_MIN / 5;
            encDiff *= 5;
        }
        data->enc_diff = static_cast<int16_t>(encDiff);"""

old = old.replace(b"\n", newline)
new = new.replace(b"\n", newline)
if source.count(new) == 1:
    pass
elif source.count(old) == 1:
    source = source.replace(old, new, 1)
else:
    raise RuntimeError("unexpected Pager device UI encoder handler")

device_ui_source.write_bytes(source)
