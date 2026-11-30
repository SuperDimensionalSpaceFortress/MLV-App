"""pytest plugin for the runtime test-count floor (CI-HYGIENE-PYTEST-RUN-PIN-1).

Each required pytest step of .github/workflows/tests.yml loads it through its own env
(``PYTEST_ADDOPTS: -p tools.repo_hygiene.ci_pytest_floor_plugin --junitxml=<report>.xml``) and it
writes ``<report>.floor.json`` beside the junit report: one row per collected test, read from
pytest's own item objects rather than from junit attributes (a conftest can rewrite a junit
``name`` / ``classname`` or add a junit property through ``record_xml_attribute`` /
``record_property``; adversary r2 pass 5 A1-A3):

- ``module``: the dotted path of the test's file relative to the invocation directory, so the
  floor binds the test to its step's modules; it is read from the item's path, its node id, its
  collecting ``pytest.Module`` node and the imported module's ``__file__``, and a ``!`` marker no
  step owns when they disagree (pass 6 A1: a conftest rewrote ``item.path``);
- ``key``: the test's identity (file, class, the function object, parametrize id), so one test
  collected many times, under its own name or another, is one test (pass 4 A2, pass 5 A2);
- ``called``: pytest called ``pytest_runtest_call`` for it, which it does only when the call phase
  runs: never under ``--setup-only`` / ``--setup-plan`` / ``--collect-only``, never for a test
  skipped at setup, never for a subtest (pass 4 A1, pass 5 A1);
- ``skipped`` / ``failed``: from the test's own setup, call and teardown reports (a subtest's skip
  does not skip its test; a subtest's failure fails it).

Unloading the plugin writes no record, so the floor fails.
"""

from __future__ import annotations

import json
import os
from pathlib import Path

RECORD_SCHEMA = "ci-pytest-floor-record.v1"


def record_path(report: Path) -> Path:
    """Where the record of a junit report lives: ``pytest-floor-x.xml`` -> ``pytest-floor-x.floor.json``."""
    return report.with_suffix(".floor.json")


def _dotted(path: object, base: Path) -> str:
    try:
        rel = Path(str(path)).resolve().relative_to(base)
    except (TypeError, ValueError, OSError):
        return ""
    return ".".join(rel.with_suffix("").parts)


def _module(item, base: Path, root: Path) -> str:  # noqa: ANN001 (pytest.Item)
    """The dotted module of the test's file, read from four places pytest keeps apart: the item's
    ``path``, the file part of its node id (which names its junit classname), the path of the
    ``pytest.Module`` node that collected it, and the ``__file__`` of the module pytest imported
    for it. A conftest can rewrite ``item.path`` after collection (adversary r2 pass 6 A1: config.args
    pointed at another step's file, every item's path set to this step's), so when the four
    disagree the row's module is a ``!`` marker that no step owns, and the floor refuses it."""
    import pytest

    parent = item.getparent(pytest.Module)
    imported = getattr(getattr(parent, "obj", None), "__file__", None) if parent is not None else None
    sources = {
        "path": _dotted(item.path, base),
        "nodeid": _dotted(root / item.nodeid.split("::", 1)[0], base),
        "collector": _dotted(parent.path, base) if parent is not None else "",
        "imported": _dotted(imported, base) if imported else "",
    }
    if sources["path"] and len({os.path.normcase(value) for value in sources.values()}) == 1:
        return sources["path"]
    return "!" + ",".join(f"{name}={value}" for name, value in sources.items())


def _key(item, module: str) -> str:  # noqa: ANN001
    obj = getattr(item, "obj", None)
    obj = getattr(obj, "__func__", obj)
    cls = getattr(item, "cls", None)
    spec = getattr(item, "callspec", None)
    ident = f"fn{id(obj)}" if obj is not None else item.nodeid
    return "|".join((module, getattr(cls, "__qualname__", ""), ident, spec.id if spec is not None else ""))


class _Recorder:
    def __init__(self, config) -> None:  # noqa: ANN001
        self.config = config
        self.rows: dict[str, dict] = {}

    def pytest_collection_finish(self, session) -> None:  # noqa: ANN001
        base = Path(str(self.config.invocation_params.dir)).resolve()
        root = Path(str(self.config.rootpath)).resolve()
        for item in session.items:
            module = _module(item, base, root)
            self.rows[item.nodeid] = {"module": module, "key": _key(item, module),
                                      "called": False, "skipped": False, "failed": False}

    def pytest_runtest_call(self, item) -> None:  # noqa: ANN001
        if item.nodeid in self.rows:
            self.rows[item.nodeid]["called"] = True

    def pytest_runtest_logreport(self, report) -> None:  # noqa: ANN001
        row = self.rows.get(report.nodeid)
        if row is None:
            return
        if report.failed:
            row["failed"] = True
        elif report.skipped and not hasattr(report, "context"):  # a subtest report carries `context`
            row["skipped"] = True

    def pytest_sessionfinish(self, session) -> None:  # noqa: ANN001
        xml = getattr(self.config.option, "xmlpath", None)
        if not xml:
            return
        out = record_path(Path(str(self.config.invocation_params.dir), xml).resolve())
        out.parent.mkdir(parents=True, exist_ok=True)
        out.write_text(json.dumps({"schema": RECORD_SCHEMA, "tests": list(self.rows.values())}), encoding="utf-8")


def pytest_configure(config) -> None:  # noqa: ANN001
    config.pluginmanager.register(_Recorder(config), "ci-pytest-floor-recorder")
