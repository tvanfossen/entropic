# SPDX-License-Identifier: Apache-2.0
"""Choose a patch release's tests from clew's change-impact report (gh#250).

@brief Map `clew guard impact` output to ctest names, or say why the full suite runs.
@version 2.14.8

The report (clew 2.1.0, clew#74) lists, per requirement whose code changed,
the covering tests, and separately every changed function that reaches no
requirement (`unmapped`) and every changed file holding no function
(`unmapped_files`). The selection is a MINIMUM: tests are only ever added.

Strict rule (user decision 2026-11-25): any unmapped function in `src/` or
`include/` means the full suite, with the reason printed. An unmapped function
in `tests/` adds its own file's tests; one in `examples/` has no test and is
printed. A changed `.md` file changes no build and is printed; any other
unmapped file (CMake, YAML, JSON, VERSION) means the full suite.

The clew that runs is the one pre-commit installed for the pinned rev, so
selection and the commit gate never disagree about the report.
"""

import json
import re
import sqlite3
import subprocess
from dataclasses import dataclass, field
from pathlib import Path

CLEW_REPO = "https://github.com/tvanfossen/clew"
LIBRARY_DIRS = ("src/", "include/")
DOC_SUFFIXES = (".md",)
_TEST_DECL = re.compile(r'\b(SCENARIO|TEST_CASE)\(\s*((?:"(?:[^"\\]|\\.)*"\s*)+)')
_LITERAL = re.compile(r'"((?:[^"\\]|\\.)*)"')
_MODEL_DECL = re.compile(r"add_model_test(?:_per_case)?\(\s*(\S+)\s+(\S+\.cpp)")


## @brief What to run, and why the full suite runs when it does.
## @utility
## @version 2.14.8
@dataclass
class Selection:
    """Selected ctest names and the reasons, if any, for a full run."""

    unit: set[str] = field(default_factory=set)
    model: set[str] = field(default_factory=set)
    full_reasons: list[str] = field(default_factory=list)
    notes: list[str] = field(default_factory=list)


## @brief The clew rev pinned in .pre-commit-config.yaml.
## @return The rev string, e.g. v2.1.0.
## @req REQ-PROD-004
## @version 2.14.8
def pinned_clew_rev(repo_root: Path) -> str:
    """Read the clew hook's `rev:` from the pre-commit config."""
    text = (repo_root / ".pre-commit-config.yaml").read_text()
    match = re.search(re.escape(CLEW_REPO) + r"\s*\n\s*rev:\s*(\S+)", text)
    if not match:
        raise SystemExit("impact: no pinned clew rev in .pre-commit-config.yaml")
    return match.group(1)


## @brief The clew executable pre-commit installed for the pinned rev.
## @return Path to the clew executable.
## @req REQ-PROD-004
## @version 2.14.8
def pinned_clew(repo_root: Path) -> Path:
    """Look the pinned rev up in pre-commit's own repo database."""
    rev = pinned_clew_rev(repo_root)
    db = Path.home() / ".cache" / "pre-commit" / "db.db"
    row = None
    if db.exists():
        with sqlite3.connect(db) as con:
            row = con.execute(
                "SELECT path FROM repos WHERE repo = ? AND ref = ?", (CLEW_REPO, rev)
            ).fetchone()
    found = sorted(Path(row[0]).glob("py_env-*/bin/clew")) if row else []
    if not found:
        raise SystemExit(
            f"impact: clew {rev} is not installed; run `.venv/bin/pre-commit install-hooks`"
        )
    return found[0]


## @brief Run `clew guard impact` over a revision range and parse its JSON.
## @return The parsed report.
## @req REQ-PROD-004
## @version 2.14.8
def impact_report(repo_root: Path, diff_range: str) -> dict:
    """The full report: entries with tests and via, plus the unmapped lists."""
    cmd = [str(pinned_clew(repo_root)), "guard", "impact", "--range", diff_range]
    out = subprocess.run(cmd + ["--format", "json"], cwd=repo_root, capture_output=True, text=True)
    if out.returncode != 0:
        raise SystemExit(f"impact: {' '.join(cmd)} failed:\n{out.stderr}")
    return json.loads(out.stdout)


## @brief Map each model test source file to its ctest name.
## @return Source path to ctest name.
## @req REQ-PROD-004
## @version 2.14.8
def model_test_names(repo_root: Path) -> dict[str, str]:
    """`tests/model/X.cpp` → `model/<name>` from add_model_test registrations."""
    text = (repo_root / "tests" / "model" / "CMakeLists.txt").read_text()
    return {f"tests/model/{src}": f"model/{name}" for name, src in _MODEL_DECL.findall(text)}


## @brief The ctest names of every test case declared in a unit test file.
## @return The ctest names declared in the file.
## @req REQ-PROD-004
## @version 2.14.8
def unit_tests_in(repo_root: Path, rel: str) -> set[str]:
    """Catch2 registers a SCENARIO as `Scenario: <name>`, a TEST_CASE as `<name>`.

    A name split over adjacent string literals is joined, as the compiler joins it.
    """
    path = repo_root / rel
    text = path.read_text() if path.exists() else ""
    names = set()
    for kind, literals in _TEST_DECL.findall(text):
        # Adjacent literals concatenate, as the compiler joins them.
        name = "".join(_LITERAL.findall(literals))
        name = name.replace('\\"', '"').replace("\\\\", "\\")
        names.add(f"Scenario: {name}" if kind == "SCENARIO" else name)
    return names


## @brief Add the tests a file holds: a model test by file, a unit file by case.
## @req REQ-PROD-004
## @version 2.14.8
def add_file_tests(sel: Selection, repo_root: Path, rel: str, models: dict[str, str]) -> None:
    """Add every test registered from one test source file."""
    if rel in models:
        sel.model.add(models[rel])
    elif rel.startswith("tests/unit/"):
        sel.unit |= unit_tests_in(repo_root, rel)


## @brief Add the covering tests the report lists per requirement.
## @req REQ-PROD-004
## @version 2.14.8
def add_covering_tests(sel: Selection, report: dict, repo_root: Path, models: dict) -> None:
    """A unit test is selected by its case name; a model test by its file."""
    for entry in report.get("entries", []):
        for test in entry.get("tests") or []:
            rel = test.get("file", "")
            names = unit_tests_in(repo_root, rel) if rel.startswith("tests/unit/") else set()
            wanted = {test.get("name", ""), f"Scenario: {test.get('name', '')}"}
            if rel in models:
                sel.model.add(models[rel])
            sel.unit |= names & wanted


## @brief Apply the strict rule to the changed functions that reach no requirement.
## @req REQ-PROD-004
## @version 2.14.8
def apply_unmapped(sel: Selection, report: dict, repo_root: Path, models: dict) -> None:
    """Library code forces a full run; test code adds its own tests."""
    for fn in report.get("unmapped", []):
        rel = fn.get("file", "")
        where = f"{rel}: {fn.get('name', '?')} ({fn.get('reason', 'no reason given')})"
        if rel.startswith(LIBRARY_DIRS):
            sel.full_reasons.append(f"unmapped function {where}")
        elif rel.startswith("tests/"):
            add_file_tests(sel, repo_root, rel, models)
            sel.notes.append(f"unmapped test code, its own tests added: {where}")
        else:
            sel.notes.append(f"unmapped, no test to add: {where}")
    for rel in report.get("unmapped_files", []):
        apply_unmapped_file(sel, rel, repo_root, models)


## @brief Apply the strict rule to one changed file that holds no changed function.
## @req REQ-PROD-004
## @version 2.14.8
def apply_unmapped_file(sel: Selection, rel: str, repo_root: Path, models: dict) -> None:
    """A test file adds its own tests, a doc is noted; anything else is a full run."""
    if rel.startswith("tests/") and rel.endswith(".cpp"):
        add_file_tests(sel, repo_root, rel, models)
        sel.notes.append(f"changed test file, its own tests added: {rel}")
    elif rel.endswith(DOC_SUFFIXES):
        sel.notes.append(f"changed doc, no build effect: {rel}")
    else:
        sel.full_reasons.append(f"unmapped file {rel}")


## @brief The selection for a revision range.
## @return The selection.
## @req REQ-PROD-004
## @version 2.14.8
def select(repo_root: Path, diff_range: str) -> Selection:
    """Run the report, then add covering tests and apply the strict rule."""
    report = impact_report(repo_root, diff_range)
    models = model_test_names(repo_root)
    sel = Selection()
    add_covering_tests(sel, report, repo_root, models)
    apply_unmapped(sel, report, repo_root, models)
    return sel


## @brief A ctest -R regex matching exactly the given names.
## @return The regex.
## @req REQ-PROD-004
## @version 2.14.8
def ctest_regex(names: set[str], suffix: str = "") -> str:
    """Anchored alternation; ctest uses CMake regex, so escape its metacharacters.

    `suffix` is an optional regex after each name: model tests registered per
    case are `model/<name>-c<N>`.
    """
    escaped = (re.sub(r"([][.*+?^$(){}|\\])", r"\\\1", n) for n in sorted(names))
    return "^(" + "|".join(escaped) + ")" + suffix + "$"


## @brief Selected names ctest does not register (gh#250).
## @return Selected names ctest does not register, sorted.
## @req REQ-PROD-004
## @version 2.14.8
def unregistered(sel: Selection, build_dir: str, model: bool) -> list[str]:
    """A name ctest does not know would make its -R filter silently match nothing.

    Model tests are checked only when they will run (`model`); they are not
    registered in a CPU build. One registered per case is matched by its
    `-c<N>` entries.
    """
    out = subprocess.run(
        ["ctest", "--test-dir", build_dir, "--show-only=json-v1"],
        capture_output=True,
        text=True,
        check=True,
    ).stdout
    known = {t["name"] for t in json.loads(out).get("tests", [])}
    per_case = {re.sub(r"-c[0-9]+$", "", n) for n in known}
    missing = sel.unit - known
    if model:
        missing |= sel.model - known - per_case
    return sorted(missing)


## @brief Print the selection and, when it applies, why the full suite runs.
## @return The summary text.
## @req REQ-PROD-004
## @version 2.14.8
def describe(sel: Selection, diff_range: str) -> str:
    """Human-readable summary; every reason and note is printed in full."""
    lines = [f"impact selection for {diff_range}:"]
    lines += [f"  unit:  {n}" for n in sorted(sel.unit)]
    lines += [f"  model: {n}" for n in sorted(sel.model)]
    lines += [f"  note: {n}" for n in sel.notes]
    if sel.full_reasons:
        lines.append(f"FULL SUITE: {len(sel.full_reasons)} reason(s):")
        lines += [f"  - {r}" for r in sel.full_reasons]
    return "\n".join(lines)
