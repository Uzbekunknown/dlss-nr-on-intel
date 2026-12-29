#!/usr/bin/env python3
"""Render the generated parts of `docs/SETTINGS.md`, so the manual cannot drift from the program.

Three blocks: the knobs and the measured frame times, which come from `nr_knobs`, the table the
control tools read as well; and the network's time on each GPU, from the players' reports in
`notes/measurements/players.json` (`player_reports.py`). The page cannot disagree with either.

    python3 tests/checks/knob_doc.py            print them
    python3 tests/checks/knob_doc.py --check    exit 1 if docs/SETTINGS.md is out of date
    python3 tests/checks/knob_doc.py --write    put them back into docs/SETTINGS.md

`test_toggle.py` runs the check, so a knob added to `nr_knobs` and not to the page is a
failing test rather than a surprise for whoever reads it next. The rates table is here for a
worse reason: the hand-written one, then in the README, survived the host passes moving to C
and was understating this machine by a third, and at 1080p by half, for a week. Both blocks
lived in the README until 2026-11-02, when it was rewritten for players.
"""
import pathlib
import sys

ROOT = pathlib.Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "src" / "daemon"))
sys.path.insert(0, str(ROOT / "tests" / "checks"))
import nr_knobs  # noqa: E402
import player_reports  # noqa: E402

PAGE = ROOT / "docs" / "SETTINGS.md"
ISSUES = "https://github.com/Uzbekunknown/dlss-nr-on-intel/issues"
# The speed test's cases the players' table shows: (window, render scale).
SHOWN = (((640, 360), 0.4), ((1280, 720), 0.4), ((1920, 1080), 0.4), ((1920, 1080), 1.0))


def knobs():
    lines = []
    for knob in nr_knobs.KNOBS:
        if knob.kind == "choice":
            span = " / ".join(f"`{name}`" for name in nr_knobs.PROFILES)
        else:
            span = (f"`{knob.low:g}` to `{knob.high:g}`, step `{knob.step:g}`, "
                    f"default `{knob.default:g}`")
        lines += [f"### `{knob.name}` — {knob.summary}", "", span, "",
                  knob.detail.replace(" -> ", " → "), ""]
    return lines


def rates():
    lines = [f"Measured on this project's Arc 140V under Linux, through the socket on "
             f"{nr_knobs.RATES_MEASURED} by `python3 tools/bench/live_rates.py`, on network A — the "
             "whole round trip a game waits for, median of nine frames, not graph time alone:", "",
             "| swapchain | render scale | ms | fps |", "| --- | ---: | ---: | ---: |"]
    for width, height, scale, ms in nr_knobs.RATES:
        lines.append(f"| {width}x{height} | {scale:.2f} | {ms:.0f} | {1000 / ms:.1f} |")
    if nr_knobs.RATES_NOTE:
        lines += ["", nr_knobs.RATES_NOTE]
    lines += ["",
              "That is the daemon's own cost with nothing else on the GPU. A game adds its "
              "own frame to it: **Tekken 7** ran at **30 fps at 800x450** with the render "
              "scale at 0.35, and 27 at 0.6, in a live session on 2026-09-27 — against 10.5 fps "
              "at 640x360 on 2026-09-16 (`notes/phase59`).", ""]
    return lines


def players():
    """The latest speed test for each GPU, network and backend, in the order the data file names them."""
    backends = ("vulkan", "opencl", "opencl-fast")
    backend_labels = {"opencl": ", OpenCL exact", "opencl-fast": ", OpenCL fast"}
    latest = {}
    for test in player_reports.load()["speed_tests"]:
        key = (test["gpu"], test["network"], test.get("backend", "vulkan"))
        if key not in latest or test["date"] >= latest[key]["date"]:
            latest[key] = test
    order = list(dict.fromkeys(gpu for gpu, _, _ in latest))
    fitted = {id(row["test"]): row for row in player_reports.fits({"speed_tests": list(latest.values())})}

    def ms(value):
        return f"{value[0]:g}-{value[1]:g}" if isinstance(value, list) else f"{value:g}"
    lines = ["The network's own time a frame, in ms, from the setup window's speed test: the "
             "latest report for each GPU and network, from players and from this project's Arc "
             "140V (`notes/archive/topics/players-20261103.md`). Since 0.0.2 the Windows release keeps a game's "
             "frames on the GPU, and each frame waits for this time plus a few ms of NR's passes "
             "around the network before the game draws its next. The test's round trip, which the "
             "setup window also shows, takes that path too since 2026-12-01, from the frame's first "
             "submission to its answer, wherever setup's GPU path is on; before, it went through the "
             "CPU and read higher. The fixed part is what a frame "
             "costs whatever its size, fitted over fields up to "
             f"{player_reports.GAME_FIELDS_MP:g} megapixels, the sizes games run at.", "",
             "| GPU | network | " + " | ".join(f"{w}x{h}, {s:.1f}" for (w, h), s in SHOWN)
             + " | fixed + per megapixel, ms | report |",
             "| --- | --- | " + " | ".join("---:" for _ in SHOWN) + " | --- | --- |"]
    for gpu in order:
        for network in ("A", "B"):
            for backend in backends:
                test = latest.get((gpu, network, backend))
                if test is None:
                    continue
                row = fitted[id(test)]
                cases = {(tuple(c["size"]), c["render_scale"]): c["network_ms"] for c in test["cases"]}
                where = (f"[#{test['issue']}]({ISSUES}/{test['issue']}), {test['release']}"
                         if test["issue"] else "this project's laptop, Windows")
                told = ", inferred" if test.get("network_how", "").startswith("inferred") else ""
                btag = backend_labels.get(backend, "")
                lines.append(f"| {gpu} | {network}{told}{btag} | "
                             + " | ".join(ms(cases[case]) for case in SHOWN)
                             + f" | {row['fixed']:.0f} + {row['slope']:.0f} | {where}, {test['date']} |")
    return lines + [""]


BLOCKS = {"knobs": knobs, "rates": rates, "players": players}


def markdown(name):
    return "\n".join([f"<!-- {name}:begin -->", ""] + BLOCKS[name]() + [f"<!-- {name}:end -->"])


def rendered(text):
    """`text` with every generated block replaced by what the program says now."""
    for name in BLOCKS:
        begin, end = f"<!-- {name}:begin -->", f"<!-- {name}:end -->"
        if begin not in text or end not in text:
            raise LookupError(f"{PAGE.name} has no {begin} ... {end} block")
        head, rest = text.split(begin, 1)
        _stale, tail = rest.split(end, 1)
        text = head + markdown(name) + tail
    return text


def main():
    what = sys.argv[1] if len(sys.argv) > 1 else "--print"
    if what == "--print":
        print("\n\n".join(markdown(name) for name in BLOCKS))
        return 0
    # UTF-8 explicitly, both ways.
    #
    # `Path.read_text()` with no encoding uses the LOCALE's preferred encoding - UTF-8 on the Linux
    # box this was written on, GBK on a Chinese Windows. The page is UTF-8, so there the read threw
    # `UnicodeDecodeError: 'gbk' codec can't decode byte 0x94`, and the tool that is supposed to say
    # "the page is out of date" instead reported a codec error. `write_text` had the same problem
    # in the other direction: it would have re-encoded the whole file to GBK on the way out.
    #
    # A generated-file tool has to pin its encoding, because the file it edits is not in the
    # locale's encoding and the locale is not something the tool can know.
    text = PAGE.read_text(encoding="utf-8") if PAGE.exists() else ""
    try:
        fresh = rendered(text)
    except LookupError as missing:
        print(missing)
        return 1
    if what == "--check":
        if fresh != text:
            print("docs/SETTINGS.md is out of date: python3 tests/checks/knob_doc.py --write")
            return 1
        return 0
    if what == "--write":
        PAGE.write_text(fresh, encoding="utf-8", newline="\n")
        print(f"wrote the generated blocks into {PAGE}")
        return 0
    print(__doc__.strip())
    return 2


if __name__ == "__main__":
    raise SystemExit(main())
