#!/usr/bin/env python3
"""A profiled pass's name, from the kind numbers the shaders stamp.

`xmxres.profile_totals()` keys each pass by its family and a number the recording stamps:
for `unary` and `row` passes the kind the shader names, for the GEMM kernels their flags.
The GPU report (`src/cli/gpu_report_network.py`, which `nr_gpu_probe.exe` runs from a
release) and `tools/bench/frame_profile.py` both print passes by name, so the names live
here, beside the shaders they are read from: a release carries this folder, and not
`tools/`.

    python src/engine/profile_kinds.py     # the two tables, as read from the shaders
"""
import pathlib
import re

SHADERS = pathlib.Path(__file__).resolve().parent / "shaders"


# Both tables are read from the shaders rather than written out here: a hand-kept
# copy silently mislabels every row the moment a kind is added, and frame_profile.py
# shipped one such mistake before the tables were generated.
def _kinds(name, pattern):
    # encoding is explicit: the shaders are not ASCII, and on Windows the default is
    # the ANSI code page rather than UTF-8.
    text = (SHADERS / name).read_text(encoding="utf-8")
    return {int(v): n.lower().replace("_", " ")
            for n, v in re.findall(pattern, text)}


UNARY = _kinds("resident.comp", r"([A-Z][A-Z0-9_]*)\s*=\s*(\d+)u")
ROW = _kinds("attention.comp", r"([A-Z][A-Z0-9_]*)\s*=\s*(\d+)u")
# The fused window attention is a row-family pass too, and names its own kind. Two
# shaders sharing one kind number is how it hid as "qkv prepare" for a while: both said
# 2, and only one of them was read. So both are read, and a shared number is an error.
_WINDOW = _kinds("window_attention.comp", r"(WINDOW_[A-Z0-9_]*)\s*=\s*(\d+)u")
_BLOCK = _kinds("window_block.comp", r"(WINDOW_BLOCK)\s*=\s*(\d+)u")
_GLOBAL = _kinds("global_attention.comp", r"(GLOBAL_ATTENTION)\s*=\s*(\d+)u")
if set(_WINDOW) & set(_BLOCK) or set(_GLOBAL) & (set(_WINDOW) | set(_BLOCK)):
    raise ValueError("row profile kinds collide between window_attention.comp, "
                     "window_block.comp and global_attention.comp")
_WINDOW.update(_BLOCK)
_WINDOW.update(_GLOBAL)
_CLASH = set(ROW) & set(_WINDOW)
if _CLASH:
    raise ValueError(f"row profile kinds collide between attention.comp and "
                     f"window_attention.comp: {sorted(_CLASH)}")
ROW.update(_WINDOW)


def label(family, sub):
    if family == "unary":
        return "unary: %s" % UNARY.get(sub, "kind %d" % sub)
    if family == "row":
        return "row: %s" % ROW.get(sub, "kind %d" % sub)
    if family == "gemm" and sub == 31:
        return "ffn fused"          # libxmx stamps the fused feed-forward as kind 31
    if family.startswith("gemm"):
        return "%s (flags %d)" % (family, sub)
    return family


def tables():
    """Both tables, one line each, as `frame_profile.py --tables` prints them."""
    return "\n".join(family + ": " + ", ".join(f"{k} {v}" for k, v in sorted(table.items()))
                     for family, table in (("unary", UNARY), ("row", ROW)))


if __name__ == "__main__":
    print(tables())
