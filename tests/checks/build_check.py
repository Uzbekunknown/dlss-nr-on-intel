#!/usr/bin/env python3
"""build_check — CMakeLists.txt is the one build, and it builds what the runtime needs.

There were three build descriptions until 2026-12 - the Makefile, CMakeLists.txt and
tools/build_win.bat - and one drifted whenever a change landed in another: on 2026-09-27
CMake built 10 of the 19 shaders the runtime loads, compiled the native passes without OpenMP
or `-fno-trapping-math`, and registered 13 fewer tests than `make test` runs. Now CMakeLists.txt
is the only one, and the Makefile and build_win.bat only drive it. This fails the suite when:

- a shader the runtime, the layer or a release names is not built by CMake, or is built from a
  source that is not there;
- a script `make test` runs is not registered with CTest;
- the native passes lose a flag their bytes rest on, with gcc or with MSVC, or the CPU floor
  becomes this machine's;
- the Makefile or build_win.bat starts compiling something itself again.
"""
import pathlib
import re
import sys

ROOT = pathlib.Path(__file__).resolve().parents[2]
FAILURES = []


def check(name, ok, detail=""):
    print(f"  [{'ok  ' if ok else 'FAIL'}] {name}{'  ' + detail if detail else ''}", flush=True)
    if not ok:
        FAILURES.append(name)


def named_shaders():
    """The SPIR-V the runtime and the layer open, and the ones a release carries for the daemon's
    probe and the GPU report: the files packaging/release/build_release.py scans, by the same rule."""
    names = {"half_probe.spv", "coopmat_bench8.spv", "coopmat_bench16.spv"}
    sources = [ROOT / "src/engine/xmxres.py", ROOT / "src/engine/xmx.py", ROOT / "src/engine/libxmx.c"]
    for subdir in ("layer", "daemon", "ipc", "overlay"):
        directory = ROOT / "src" / subdir
        if directory.is_dir():
            sources += sorted(directory.glob("*.c")) + sorted(directory.glob("*.h"))
    for path in sources:
        names |= set(re.findall(r"([A-Za-z0-9_]+\.spv)", path.read_text(encoding="utf-8")))
    return names


def cmake_shaders(text):
    """{spv: source} from nr_shader(...) and nr_shader_env(<env> ...)."""
    rules = {}
    for match in re.finditer(r"^\s*nr_shader\(([^\s)]+)\s+([^\s)]+)", text, re.M):
        rules[match.group(1)] = match.group(2)
    for match in re.finditer(r"^\s*nr_shader_env\(\S+\s+([^\s)]+)\s+([^\s)]+)", text, re.M):
        rules[match.group(1)] = match.group(2)
    return {spv: source for spv, source in rules.items() if "$" not in spv}   # not the macro


def make_tests():
    """The scripts `make test` runs: tests/run_tests.py's list."""
    sys.path.insert(0, str(ROOT / "tests"))
    import run_tests
    return {check.name.split()[0] for check in run_tests.CHECKS
            if check.name.split()[0].endswith(".py")}


def cmake_tests(text):
    scripts = set()
    for match in re.finditer(r"foreach\(name ([^)]*)\)(.*?)endforeach\(\)", text, re.S):
        names = match.group(1).split()
        template = re.search(r"\$\{PROJECT_SOURCE_DIR\}/((?:tests|tools|src)/\S*\$\{name\}\S*?\.py)", match.group(2))
        if template:
            scripts |= {template.group(1).replace("${name}", name) for name in names}
    scripts |= set(re.findall(r'nr_test\([^\n]*"\$\{PROJECT_SOURCE_DIR\}/((?:tests|tools|src)/[^"$]+\.py)"', text))
    return scripts


def branch(text, condition):
    """The body of the first `if(<condition>)` ... `else()` in the native passes' section."""
    start = text.index("add_library(nr_image SHARED")
    section = text[start:text.index("\nendif()", start)]
    head = section.index(f"if({condition})")
    return section[head:section.index("else()", head)] if "else()" in section[head:] else section[head:]


def uncommented(text):
    """CMake's code without its comments, which name the very flags they explain."""
    return "\n".join(re.sub(r"(^|\s)#.*$", "", line) for line in text.splitlines())


def all_cmake_text():
    """Concatenate the root CMakeLists.txt and its modular includes/subdirectories."""
    files = [ROOT / "CMakeLists.txt"]
    files += sorted((ROOT / "cmake").glob("*.cmake"))
    files += sorted((ROOT / "src").glob("*/CMakeLists.txt"))
    files += [ROOT / "tests" / "CMakeLists.txt"]
    return "\n".join(uncommented(p.read_text(encoding="utf-8")) for p in files if p.is_file())


def main():
    cmake = all_cmake_text()
    ref_cmake = uncommented((ROOT / "src" / "ref" / "CMakeLists.txt").read_text(encoding="utf-8"))
    named, built = named_shaders(), cmake_shaders(cmake)
    check(f"the {len(named)} shaders the runtime, the layer and a release name are built by CMake",
          named <= set(built), ", ".join(sorted(named - set(built))))
    missing = sorted(f"{spv} from {source}" for spv, source in built.items()
                     if not (ROOT / source).is_file())
    check(f"each of its {len(built)} from a source that is there", not missing, "; ".join(missing))

    ran, registered = make_tests(), cmake_tests(cmake)
    check(f"CTest registers every script `make test` runs ({len(ran)})", ran <= registered,
          ", ".join(sorted(ran - registered)))

    gcc = ref_cmake[ref_cmake.index("add_library(nr_image SHARED"):]
    gcc = gcc[gcc.index("else()"):gcc.index("\nendif()", gcc.index("else()"))]
    for flag in ("-ffp-contract=off", "-fno-fast-math", "-fno-trapping-math"):
        check(f"the native passes get {flag} from gcc", flag in gcc)
    check("and OpenMP", "OpenMP::OpenMP_C" in gcc)
    msvc = branch(ref_cmake, "MSVC")
    for flag in ("/fp:precise", "NR_F16C", "OpenMP::OpenMP_CXX", "LANGUAGE CXX"):
        check(f"and {flag} from MSVC", flag in msvc)
    # A release copies the library to other machines, so it may not be built for this one.
    floor = re.search(r'set\(NR_IMAGE_ARCH "([^"]+)" CACHE', cmake)
    floor = floor.group(1) if floor else None
    check("the CPU floor is a fixed one", bool(floor) and "native" not in floor, floor or "none")

    make = (ROOT / "Makefile").read_text(encoding="utf-8")
    compiles = re.findall(r"^\t.*(?:\$\(CC\)|\$\(CXX\)|\bcc |\bgcc |glslangValidator|\$\(GLSL\)).*$",
                          make, re.M)
    check("the Makefile compiles nothing itself", not compiles, "; ".join(compiles[:3]))
    windows = (ROOT / "packaging" / "windows" / "build_win.bat").read_text(encoding="utf-8")
    compiles = [line for line in windows.splitlines()
                if not line.lstrip().lower().startswith("rem")
                and re.search(r"(?:^\s*|&&\s*)(?:cl|link)(?:\.exe)?\s+/|glslangValidator|%GLSL%",
                              line, re.I)]
    check("and neither does build_win.bat", not compiles, "; ".join(compiles[:3]))
    if FAILURES:
        print(f"\n{len(FAILURES)} FAILED: " + ", ".join(FAILURES), flush=True)
        return 1
    print("\nCMakeLists.txt is the one build, and it builds what the runtime needs", flush=True)
    return 0


if __name__ == "__main__":
    sys.exit(main())
