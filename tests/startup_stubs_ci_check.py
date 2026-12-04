"""Regression guard for the local startup_stubs test (Refs #1149).

Check the fixture registration and the full-suite CTest presets. The PR
preset is a smoke subset, so report whether it includes this fixture.
No-arg mode also checks that mutations to the registration and full-suite
presets are detected. Use --build-dir to check an already-configured tree.
"""

import argparse
import json
import re
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
CMAKELISTS = "CMakeLists.txt"
PRESETS = "CMakePresets.json"
STUB_CHECK = "tests/startup_stub_check.py"
TARGET = "startup_stubs"
ADD_TEST = re.compile(r"add_test\s*\(\s*NAME\s+startup_stubs\b")
SET_PROPS = re.compile(r"set_tests_properties\s*\(\s*startup_stubs\b")
OPTION_OFF = re.compile(r"option\s*\(\s*([A-Za-z0-9_]+)\b[^)]*\bOFF\b", re.IGNORECASE)


def _fail(failures, reason):
    failures.append(reason)
    print("FAIL: " + reason, file=sys.stderr)


def _read(root, rel, failures):
    path = root / rel
    try:
        return path.read_text(encoding="utf-8")
    except FileNotFoundError:
        _fail(failures, "missing file: " + rel)
        return None
    except OSError as exc:
        _fail(failures, "cannot read " + rel + ": " + str(exc))
        return None


def _balanced_block(text, start):
    """Text from the '(' at start through its matching ')', or to EOF."""
    depth = 0
    for pos in range(start, len(text)):
        char = text[pos]
        if char == "(":
            depth += 1
        elif char == ")":
            depth -= 1
            if depth == 0:
                return text[start:pos + 1]
    return text[start:]


def _enclosing_conditions(lines, target_index):
    """if(...) conditions enclosing the line at target_index, innermost last.

    CMake nests with if()/endif(), so a small stack over the lines above the
    target is enough; a condition is recorded as the raw text inside if().
    """
    stack = []
    for line in lines[:target_index]:
        stripped = line.strip()
        if stripped.startswith("if("):
            stack.append(stripped[3:].rstrip(")").strip())
        elif stripped.startswith("endif("):
            if stack:
                stack.pop()
    return stack


def _check_registration(root, failures, notes):
    text = _read(root, CMAKELISTS, failures)
    candidates = [(CMAKELISTS, text)] if text is not None else []
    cmake_dir = root / "tests" / "cmake"
    if cmake_dir.is_dir():
        for path in sorted(cmake_dir.glob("*.cmake")):
            rel = "tests/cmake/" + path.name
            candidates.append((rel, _read(root, rel, failures)))
    found = None
    for rel, content in candidates:
        if content is None:
            continue
        match = ADD_TEST.search(content)
        if match is None:
            continue
        start = content.find("(", match.start())
        block = _balanced_block(content, start)
        line_no = content.count("\n", 0, match.start()) + 1
        found = (rel, line_no)
        if "startup_stub_check.py" not in block:
            _fail(failures, "add_test(NAME startup_stubs ...) in " + rel
                  + " does not run tests/startup_stub_check.py")
        props = SET_PROPS.search(content)
        if props is not None:
            props_start = content.find("(", props.start())
            if "WILL_FAIL" in _balanced_block(content, props_start):
                _fail(failures, "add_test(NAME startup_stubs ...) in " + rel
                      + " is marked WILL_FAIL")
        lines = content.splitlines()
        off_options = set(OPTION_OFF.findall(content))
        for condition in _enclosing_conditions(lines, line_no - 1):
            gated = [name for name in off_options if name in condition]
            if gated:
                _fail(failures, "add_test(NAME startup_stubs ...) in " + rel
                      + " is gated behind off-by-default option "
                      + gated[0] + " (" + condition + ")")
    if found is None:
        _fail(failures, "no add_test(NAME startup_stubs ...) found in "
              + CMAKELISTS + " or tests/cmake/*.cmake")
    else:
        notes.append("add_test(NAME startup_stubs ...) in " + found[0]
                     + ":" + str(found[1]))
    if not (root / STUB_CHECK).is_file():
        _fail(failures, "missing file: " + STUB_CHECK)


def _preset_selects_startup_stubs(test_filter: dict) -> bool:
    include = (test_filter.get("include") or {}).get("name")
    exclude = (test_filter.get("exclude") or {}).get("name")
    included = include is None or re.search(include, TARGET) is not None
    excluded = exclude is not None and re.search(exclude, TARGET) is not None
    return included and not excluded


def _check_presets(root: Path, failures: list[str], notes: list[str]) -> None:
    text = _read(root, PRESETS, failures)
    if text is None:
        return
    try:
        config = json.loads(text)
    except json.JSONDecodeError as exc:
        _fail(failures, PRESETS + " is not valid JSON: " + str(exc))
        return

    presets = {preset["name"]: preset for preset in config.get("testPresets", [])}
    for name in ("dev", "release", "pr"):
        if name not in presets:
            _fail(failures, f"{PRESETS} has no test preset named '{name}'")
            continue
        try:
            selected = _preset_selects_startup_stubs(presets[name].get("filter", {}))
        except re.error as exc:
            _fail(failures, f"{PRESETS} {name} filter regex is invalid: {exc}")
            continue
        if name == "pr":
            action = "includes" if selected else "excludes"
            notes.append(f"test preset 'pr' {action} {TARGET}")
        elif not selected:
            _fail(failures, f"test preset '{name}' excludes {TARGET}")


def audit(root):
    """Audit the repo at root; return (failures, notes)."""
    failures = []
    notes = []
    _check_registration(root, failures, notes)
    _check_presets(root, failures, notes)
    return failures, notes


MUTATIONS = [
    ("remove startup_stubs registration", CMAKELISTS,
     "add_test(NAME startup_stubs", "",
     "no add_test(NAME startup_stubs"),
    ("filter startup_stubs out of dev", PRESETS,
     '"configurePreset": "dev",\n      "output":',
     '"configurePreset": "dev",\n      "filter": {"include": {"name": "^native_"}},\n      "output":',
     "test preset 'dev' excludes startup_stubs"),
    ("exclude startup_stubs from release", PRESETS,
     '"configurePreset": "release",\n      "output":',
     '"configurePreset": "release",\n      "filter": {"exclude": {"name": "startup_stubs"}},\n      "output":',
     "test preset 'release' excludes startup_stubs"),
]

COPY_FILES = [CMAKELISTS, PRESETS, STUB_CHECK]


def run_mutations():
    """Run the self-mutation suite on scratch copies; return failures."""
    failures = []
    killed = 0
    for name, rel, old, new, expected in MUTATIONS:
        with tempfile.TemporaryDirectory(prefix="startup-stubs-ci-") as tmp:
            tmp_root = Path(tmp)
            for copy_rel in COPY_FILES:
                source = ROOT / copy_rel
                target = tmp_root / copy_rel
                target.parent.mkdir(parents=True, exist_ok=True)
                shutil.copyfile(source, target)
            cmake_dir = tmp_root / "tests" / "cmake"
            cmake_dir.mkdir(parents=True, exist_ok=True)
            for path in (ROOT / "tests" / "cmake").glob("*.cmake"):
                shutil.copyfile(path, cmake_dir / path.name)
            target = tmp_root / rel
            text = target.read_text(encoding="utf-8")
            if old not in text:
                _fail(failures, "mutation '" + name
                      + "': anchor not found in " + rel)
                continue
            target.write_text(text.replace(old, new, 1), encoding="utf-8")
            found_failures, _notes = audit(tmp_root)
            joined = "\n".join(found_failures)
            if expected in joined:
                killed += 1
                print("mutation " + name + ": killed (" + expected + ")")
            else:
                _fail(failures, "mutation '" + name + "': survived "
                      "(expected '" + expected + "')")
    print("mutations: " + str(killed) + "/" + str(len(MUTATIONS)) + " killed")
    if killed != len(MUTATIONS):
        _fail(failures, "mutation audit killed " + str(killed) + " of "
              + str(len(MUTATIONS)))
    return failures


def _check_build_dir(build_dir, ctest, failures):
    try:
        result = subprocess.run(
            [ctest, "--test-dir", str(build_dir), "-N",
             "-R", "^(" + TARGET + "|" + TARGET + "_ci_check)$"],
            capture_output=True, text=True, timeout=120)
    except OSError as exc:
        _fail(failures, "cannot run ctest in " + str(build_dir) + ": " + str(exc))
        return
    except subprocess.TimeoutExpired:
        _fail(failures, "ctest -N timed out in " + str(build_dir))
        return
    output = result.stdout + result.stderr
    for name in (TARGET, TARGET + "_ci_check"):
        if re.search(rf"^\s*Test\s+#\d+:\s+{re.escape(name)}\s*$", output, re.MULTILINE) is None:
            _fail(failures, "ctest -N in " + str(build_dir)
                  + " does not list " + name)


def main(argv=None):
    parser = argparse.ArgumentParser(
        description="CI regression guard for the startup_stubs test.")
    parser.add_argument("--build-dir", default=None,
                        help="configured build directory to list with ctest -N")
    parser.add_argument("--ctest", default="ctest",
                        help="ctest binary for --build-dir mode")
    args = parser.parse_args(argv)

    failures, notes = audit(ROOT)
    for note in notes:
        print(note)
    mutation_failures = run_mutations()
    failures.extend(mutation_failures)
    if args.build_dir is not None:
        _check_build_dir(args.build_dir, args.ctest, failures)

    if failures:
        print("FAIL: startup_stubs CI guard: " + str(len(failures))
              + " failure(s)", file=sys.stderr)
        return 1
    print("PASS: startup_stubs CI guard: registration and dev/release "
          "CTest presets cover startup_stubs; "
          + str(len(MUTATIONS)) + "/" + str(len(MUTATIONS))
          + " mutations killed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
