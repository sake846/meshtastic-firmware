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

old = b"""    if (lv_screen_active() == objects.blank_screen)
        return true;

    lv_obj_t *scrollPanel = nullptr;"""
new = b"""    if (lv_screen_active() == objects.blank_screen)
        return true;

    const bool editingMessage = focused && lv_obj_check_type(focused, &lv_textarea_class) &&
                                lv_group_get_editing(group);
    if (!editingMessage && !lv_obj_has_flag(objects.messages_panel, LV_OBJ_FLAG_HIDDEN) &&
        (!objects.quick_chat_tab_view || lv_obj_has_flag(objects.quick_chat_tab_view, LV_OBJ_FLAG_HIDDEN))) {
        lv_obj_t *chat = nullptr;
        for (uint32_t i = 0; i < lv_obj_get_child_count(objects.messages_panel); ++i) {
            lv_obj_t *child = lv_obj_get_child(objects.messages_panel, i);
            if (!lv_obj_has_flag(child, LV_OBJ_FLAG_HIDDEN) && lv_obj_has_flag(child, LV_OBJ_FLAG_SCROLLABLE)) {
                chat = child;
                break;
            }
        }
        if (chat) {
            int32_t lineHeight = 1;
            if (lv_obj_get_child_count(chat)) {
                lv_obj_t *bubble = lv_obj_get_child(chat, 0);
                lv_obj_t *label = lv_obj_get_child(bubble, 0);
                if (label) {
                    const lv_font_t *font = lv_obj_get_style_text_font(label, LV_PART_MAIN);
                    if (font)
                        lineHeight = lv_font_get_line_height(font);
                }
            }
            lv_obj_scroll_by_bounded(chat, 0, -static_cast<int32_t>(diff) * lineHeight, LV_ANIM_OFF);
            return true;
        }
    }

    lv_obj_t *scrollPanel = nullptr;"""

old = old.replace(b"\n", newline)
new = new.replace(b"\n", newline)
if source.count(new) == 1:
    pass
elif source.count(old) == 1:
    source = source.replace(old, new, 1)
else:
    raise RuntimeError("unexpected Pager device UI rotary handler")

device_ui_source.write_bytes(source)
