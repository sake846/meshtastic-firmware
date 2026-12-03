Import("env")

from pathlib import Path

device_ui_source = (
    Path(env.subst("$PROJECT_LIBDEPS_DIR"))
    / env.subst("$PIOENV")
    / "meshtastic-device-ui"
    / "source"
    / "graphics"
    / "TFT"
    / "TFTView_320x240.cpp"
)
if not device_ui_source.is_file():
    raise RuntimeError(f"Pager device UI source not found: {device_ui_source}")

source = device_ui_source.read_bytes()
newline = b"\r\n" if b"\r\n" in source else b"\n"

old = b"""    ui_init();
    apply_hotfix();"""
new = b"""    ui_init();
    apply_hotfix();

    lv_obj_set_height(ui_AdvancedSettingsPanel, LV_PCT(92));
    lv_obj_set_height(ui_SettingsTabView, LV_PCT(100));
    lv_tabview_set_tab_bar_size(ui_SettingsTabView, 22);
    lv_obj_set_flex_align(objects.tab_page_basic_settings, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER,
                          LV_FLEX_ALIGN_START);
    lv_obj_set_style_pad_top(objects.tab_page_basic_settings, 4, LV_PART_MAIN);
    lv_obj_set_style_pad_left(objects.tab_page_basic_settings, 0, LV_PART_MAIN);
    lv_obj_set_style_pad_right(objects.tab_page_basic_settings, 0, LV_PART_MAIN);
    lv_obj_set_style_pad_row(objects.tab_page_basic_settings, 1, LV_PART_MAIN);

    lv_obj_t *basicSettingsButtons[] = {
        objects.basic_settings_user_button, objects.basic_settings_region_button,
        objects.basic_settings_modem_preset_button, objects.basic_settings_channel_button,
        objects.basic_settings_role_button, objects.basic_settings_wifi_button,
        objects.basic_settings_timeout_button, objects.basic_settings_screen_lock_button,
        objects.basic_settings_brightness_button, objects.basic_settings_theme_button,
        objects.basic_settings_calibration_button, objects.basic_settings_input_button,
        objects.basic_settings_alert_button, objects.basic_settings_language_button,
        objects.basic_settings_timezone_button, objects.basic_settings_reset_button,
        objects.basic_settings_backup_restore_button, objects.basic_settings_reboot_button,
        objects.basic_settings_about_button};
    for (lv_obj_t *button : basicSettingsButtons) {
        if (!button)
            continue;
        lv_obj_set_height(button, 24);
    }

    lv_obj_t *advancedSettingsPages[] = {ui_TabPageGeneral, ui_TabPageRadio, ui_TabPageModules};
    for (lv_obj_t *page : advancedSettingsPages) {
        lv_obj_set_flex_align(page, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_START);
        lv_obj_set_style_pad_row(page, 1, LV_PART_MAIN);
        for (uint32_t i = 0; i < lv_obj_get_child_count(page); ++i) {
            lv_obj_t *button = lv_obj_get_child(page, i);
            if (!lv_obj_check_type(button, &lv_button_class))
                continue;
            lv_obj_set_height(button, 24);
        }
    }

    lv_obj_t *settingsDropdowns[] = {
        objects.settings_region_dropdown, objects.settings_modem_preset_dropdown,
        objects.settings_device_role_dropdown, objects.settings_theme_dropdown,
        objects.settings_mouse_input_dropdown, objects.settings_keyboard_input_dropdown,
        objects.settings_ringtone_dropdown, objects.settings_language_dropdown,
        objects.settings_backup_restore_dropdown, objects.settings_reset_dropdown};
    for (lv_obj_t *dropdown : settingsDropdowns) {
        if (!dropdown)
            continue;
        lv_obj_set_height(dropdown, 24);
    }"""

old = old.replace(b"\n", newline)
new = new.replace(b"\n", newline)
if source.count(new) == 1:
    timezone_button = b"    lv_obj_remove_flag(objects.basic_settings_timezone_button, LV_OBJ_FLAG_HIDDEN);"
    joined_lines = new + timezone_button
    if source.count(joined_lines) == 1:
        source = source.replace(joined_lines, new + newline + timezone_button, 1)
elif source.count(old) == 1:
    legacy_layout = b"    lv_obj_set_size(ui_AdvancedSettingsPanel, 260, LV_PCT(92));"
    if source.count(legacy_layout) == 1:
        start = source.index(old) + len(old)
        end = source.index(
            b"    lv_obj_remove_flag(objects.basic_settings_timezone_button, LV_OBJ_FLAG_HIDDEN);",
            start,
        )
        source = source[:start] + new[len(old) :] + newline + source[end:]
    else:
        source = source.replace(old, new, 1)
else:
    raise RuntimeError("unexpected Pager device UI screen initializer")

device_ui_source.write_bytes(source)
