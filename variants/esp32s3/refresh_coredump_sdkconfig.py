from pathlib import Path

Import("env")

# Let sdkconfig.defaults select the configured flash/ELF coredump settings.
config_path = Path(env.subst("$PROJECT_DIR")) / f"sdkconfig.{env.subst('$PIOENV')}"
if config_path.is_file():
    config = config_path.read_text(encoding="utf-8")
    required = {
        "CONFIG_ESP_COREDUMP_ENABLE=y",
        "CONFIG_ESP_COREDUMP_ENABLE_TO_FLASH=y",
        "CONFIG_ESP_COREDUMP_DATA_FORMAT_ELF=y",
        "CONFIG_ESP32_ENABLE_COREDUMP=y",
        "CONFIG_ESP32_ENABLE_COREDUMP_TO_FLASH=y",
        "CONFIG_ESP32_COREDUMP_DATA_FORMAT_ELF=y",
    }
    if not required.issubset(config.splitlines()):
        coredump_prefixes = (
            "CONFIG_ESP_COREDUMP_ENABLE=",
            "CONFIG_ESP_COREDUMP_ENABLE_TO_",
            "CONFIG_ESP_COREDUMP_DATA_FORMAT_",
            "CONFIG_ESP32_ENABLE_COREDUMP=",
            "CONFIG_ESP32_ENABLE_COREDUMP_TO_",
            "CONFIG_ESP32_COREDUMP_DATA_FORMAT_",
        )
        lines = config.splitlines(keepends=True)
        updated = "".join(
            line
            for line in lines
            if not line.removeprefix("# ").strip().startswith(coredump_prefixes)
        )
        if updated != config:
            config_path.write_text(updated, encoding="utf-8")
