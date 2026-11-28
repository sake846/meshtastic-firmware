#!/usr/bin/env python3
# trunk-ignore-all(ruff/F821)
# trunk-ignore-all(flake8/F821): For SConstruct imports

from pathlib import Path

Import("env")

project_dir = Path(env.subst("$PROJECT_DIR"))
library_script = (
    project_dir
    / ".pio"
    / "libdeps"
    / env.get("PIOENV")
    / "meshtastic-device-ui"
    / "extra_script.py"
)
source = library_script.read_text(encoding="utf-8")
old = "glyphs[codepoint] = dict(\n            source,\n            advance="
new = "glyphs[codepoint] = dict(\n            source,\n            codepoint=codepoint,\n            advance="

if new in source:
    print("MUI Japanese font ASCII glyph mapping is already patched")
elif old in source:
    library_script.write_text(source.replace(old, new, 1), encoding="utf-8")
    print("Patched MUI Japanese font ASCII glyph mapping")
else:
    raise RuntimeError(f"Unexpected MUI Japanese font generator: {library_script}")
