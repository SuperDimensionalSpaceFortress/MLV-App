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
- ``code``: the dotted module of the file the test's own code object was compiled from
  (``co_filename`` of the collected function, through its decorators' ``__wrapped__``), so another
  file's functions re-parented under this step's module (``Function.from_parent(callobj=...)``) or
  exported through its globals (``runpy.run_path`` + ``globals().update``) name the file they came
  from, which the floor binds to the step's modules too (r4: adversary pass 8 A3, pass 9 A2);
- ``key``: the test's identity (file, class, test BODY, parametrize id), never an object identity:
  the body is the function of the file's own text that the collected code matches (its dotted
  module, qualified name, first line, ordinal at that line and plain-compile digest, read by
  ``_Bodies``), so one test body collected many times, under its own name or another, through a
  wrapper, as an equivalent ``code.replace()`` / marshal copy, or as the plain rather than the
  assert-rewritten compile, is one test (pass 4 A2, pass 5 A2, pass 11 A2; r5: sol r4 A1). Tests a
  conftest ADDS as new classes or parametrize ids are new keys (pytest's own test identity);
  loop-generated tests sharing one body read as one test (fail closed);
- ``reached``: pytest ran the item's runtest protocol, so a test deselected after the record was
  read (a ``pytest_collection_finish`` hookwrapper) is not reported (r4: pass 8 A2);
- ``called``: the test's collected code object started executing inside its own call phase,
  observed by ``sys.monitoring`` (``PY_START`` on that one code object), so a callable swapped in
  by a ``pytest_runtest_call`` / ``pytest_pyfunc_call`` hook, or a hook that returns without
  calling, never reads as called (r4: pass 8 A1, pass 9 A1, opus key3 r3); never under
  ``--setup-only`` / ``--setup-plan`` / ``--collect-only``, never for a test skipped at setup;
- ``skipped`` / ``failed``: from the test's own setup, call and teardown reports (a subtest's skip
  does not skip its test; a subtest's failure fails it).

Unloading the plugin writes no record, so the floor fails. What this in-process record does NOT
stop: committed code in the same process that rewrites the record or the junit report after they
are written (a conftest ``pytest_unconfigure``), or that runs the original code object and then
forges the outcome. Attesting the run from outside the pytest process is a separate card.
"""

from __future__ import annotations

import inspect
import json
import os
import struct
import sys
import types
from pathlib import Path

import pytest

RECORD_SCHEMA = "ci-pytest-floor-record.v2"
# sys.monitoring tool ids this recorder may claim (0-2 are the debugger, coverage and profiler ids).
_TOOL_IDS = (3, 4)


def record_path(report: Path) -> Path:
    """Where the record of a junit report lives: ``pytest-floor-x.xml`` -> ``pytest-floor-x.floor.json``."""
    return report.with_suffix(".floor.json")


def _dotted(path: object, base: Path) -> str:
    """The dotted module of a ``.py`` file under ``base``, or "" when the path has no one-to-one
    dotted spelling: every directory and the file stem must be a Python identifier, so a root file
    named ``tools.coordination.test_x.py`` (importable under ``--import-mode=importlib``) never
    spells ``tools/coordination/test_x.py``'s module (adversary r3 pass 7 A2)."""
    try:
        rel = Path(str(path)).resolve().relative_to(base)
    except (TypeError, ValueError, OSError):
        return ""
    # A path that is the base itself (a node id with an empty file part: a nested pytest on a file
    # outside its rootdir) has no name and no dotted spelling; it must not raise inside pytest.
    if not rel.name or rel.suffix != ".py":
        return ""
    parts = rel.with_suffix("").parts
    if not parts or not all(part.isidentifier() for part in parts):
        return ""
    return ".".join(parts)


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


def _code(item):  # noqa: ANN001, ANN202 (pytest.Item -> CodeType | None)
    """The code object the test's body runs: the collected function (a bound method's function),
    through every ``__wrapped__`` its decorators left (``mock.patch``, ``functools.wraps``), or None
    when the item has no Python function (a doctest, a custom item)."""
    func = getattr(item, "obj", None)
    func = getattr(func, "__func__", func)
    try:
        func = inspect.unwrap(func) if func is not None else None
    except ValueError:  # a __wrapped__ cycle
        return None
    code = getattr(func, "__code__", None)
    return code if type(code) is types.CodeType else None


_CODE_FIELDS = ("co_code", "co_names", "co_varnames", "co_freevars", "co_cellvars", "co_name", "co_firstlineno",
                "co_flags", "co_argcount", "co_posonlyargcount", "co_kwonlyargcount", "co_exceptiontable")


# The only types a compile of source text puts in a code object's fields and constants and that are
# compared with ==; each is matched by exact type, so no subclass's __eq__ / __ne__ is ever asked.
_EXACT_TYPES = (type(None), type(Ellipsis), bool, int, str, bytes)


def _float_bits(value) -> bytes:  # noqa: ANN001
    return struct.pack("<d", value)


def _same_const(x, y) -> bool:  # noqa: ANN001
    """Two code constants (or code fields) are the same value, exactly: the same exact type, of the
    types a compile produces only; floats and complexes by their bits, so NaN is not 1.0, -0.0 is not
    0.0 and one NaN payload is not another (adversary r4 pass 11 A1); tuples element by element;
    frozensets member by member in their canonical order, each member exactly, so members that only
    spell like the file's are not its members (r5 pass 13 A1); code objects by ``_same_code``. A
    value of any other type (or a subclass: a bytes exception table that says it equals anything) is
    never the file's own."""
    kind = type(x)
    if kind is not type(y):
        return False
    if kind is types.CodeType:
        return _same_code(x, y)
    if kind is tuple:
        return len(x) == len(y) and all(_same_const(p, q) for p, q in zip(x, y))
    if kind is frozenset:
        if len(x) != len(y):
            return False
        return all(_same_const(p, q) for p, q in zip(sorted(x, key=_const_token), sorted(y, key=_const_token)))
    if kind is slice:  # Python 3.14 folds a constant slice (x[1:-1]) into co_consts
        return _same_const((x.start, x.stop, x.step), (y.start, y.stop, y.step))
    if kind is float:
        return _float_bits(x) == _float_bits(y)
    if kind is complex:
        return _float_bits(x.real) + _float_bits(x.imag) == _float_bits(y.real) + _float_bits(y.imag)
    return kind in _EXACT_TYPES and x == y


def _same_code(a, b) -> bool:  # noqa: ANN001
    """Two code objects compiled from the same source text: same bytecode, names, signature shape,
    exception table and constants, every field exactly (``_same_const``), recursively."""
    if type(a) is not types.CodeType or type(b) is not types.CodeType:
        return False
    if not all(_same_const(getattr(a, field, None), getattr(b, field, None)) for field in _CODE_FIELDS):
        return False
    return _same_const(tuple(a.co_consts), tuple(b.co_consts)) and _sharing(a) == _sharing(b)


def _sharing(code) -> list[int]:  # noqa: ANN001
    """Which of a code object's constants (through tuples, frozensets, slices and nested code) are one
    object: for each constant in a canonical walk, the index of its first occurrence. A compile merges
    equal constants into one object, so ``pair = (10**6, 10**6); pair[0] is pair[1]`` is true in the
    file's code; equal but separate objects make another body (r5 pass 14 A1). The walk is compared
    between two code objects only, never kept or used as a key."""
    first: dict[int, int] = {}
    pattern: list[int] = []

    def walk(value) -> None:  # noqa: ANN001
        kind = type(value)
        if kind is types.CodeType:
            for const in value.co_consts:
                walk(const)
            return
        pattern.append(first.setdefault(id(value), len(first)))
        if kind is tuple:
            for part in value:
                walk(part)
        elif kind is frozenset:
            for part in sorted(value, key=_const_token):
                walk(part)
        elif kind is slice:
            walk(value.start)
            walk(value.stop)
            walk(value.step)

    walk(code)
    return pattern


def _codes_in(code):  # noqa: ANN001, ANN202
    yield code
    for const in code.co_consts:
        if type(const) is types.CodeType:
            yield from _codes_in(const)


def _source_codes(filename: str, config) -> list:  # noqa: ANN001
    """The module code objects of ``filename``'s own text: compiled plainly, and with pytest's
    assertion rewriting as pytest imports a test module; [] when the file cannot be read or parsed."""
    import ast

    try:
        source = Path(filename).read_bytes()
        trees = [ast.parse(source, filename), ast.parse(source, filename)]
    except (OSError, SyntaxError, ValueError):
        return []
    codes = [compile(trees[0], filename, "exec", dont_inherit=True)]
    try:
        from _pytest.assertion.rewrite import rewrite_asserts

        rewrite_asserts(trees[1], source, filename, config)
        codes.append(compile(trees[1], filename, "exec", dont_inherit=True))
    except Exception:  # noqa: BLE001 (a rewrite this pytest cannot do: the plain compile still counts)
        pass
    return codes


def _const_token(const) -> str:  # noqa: ANN001
    """A stable spelling of a code constant, exact in the sense of ``_same_const``: its exact type,
    floats and complexes by their bits (NaN payloads, -0.0), tuples and frozensets element by element,
    code by digest. It orders frozenset members for ``_same_const`` and spells the body digest."""
    kind = type(const)
    if kind is types.CodeType:
        return "code:" + _digest(const)
    if kind is tuple:
        return "tuple(" + ",".join(_const_token(part) for part in const) + ")"
    if kind is frozenset:
        return "frozenset(" + ",".join(sorted(_const_token(part) for part in const)) + ")"
    if kind is slice:
        return "slice" + _const_token((const.start, const.stop, const.step))
    if kind is float:
        return "float:" + _float_bits(const).hex()
    if kind is complex:
        return "complex:" + (_float_bits(const.real) + _float_bits(const.imag)).hex()
    return f"{kind.__module__}.{kind.__qualname__}:{const!r}"


def _digest(code) -> str:  # noqa: ANN001
    """The digest of a code object's body: its bytecode and its constants (recursively, exactly);
    every equivalent copy (``code.replace()``, a marshal round trip) has the same digest."""
    import hashlib

    digest = hashlib.sha256(bytes(code.co_code))
    digest.update(_const_token(tuple(code.co_consts)).encode("utf-8", "surrogatepass"))
    return digest.hexdigest()[:32]


class _Bodies:
    """Which test body of a file's own text a code object is (r5: sol r4 A1, opus key3 r4 B1,
    adversary r4b A1: keyed by ``id(code)``, 43 equivalent ``code.replace()`` copies of one test were
    43 tests). A body is a function of the file's text, so its identity is read from the source code
    object it matches, never from the object itself: the file's dotted module (resolved against the
    invocation directory), the matched function's qualified name and first line, its ordinal among
    the file's functions of that name at that line, and the digest of its plain compile. The plain
    compile and pytest's assert-rewritten compile of one function are one body, and so is every
    equivalent copy of either."""

    def __init__(self, base: Path, config) -> None:  # noqa: ANN001
        self.base = base
        self.config = config
        self._sources: dict[str, list] = {}  # file name -> code objects its own text compiles to

    def identify(self, code) -> tuple[str, str]:  # noqa: ANN001
        """(``code`` field, body identity) of a test's code object. The field is the dotted module of
        the file ``code`` was compiled from once its bytecode matches a function that file's own text
        compiles to at the same line, and a ``!`` marker no step owns otherwise (adversary r4 pass 10
        A2: another file's text compiled under this file's name); a marker's identity is the code's
        own digest, so equivalent copies of a foreign body are still one body."""
        if code is None:
            return "", "nocode"
        dotted = _dotted(code.co_filename, self.base)
        if code.co_filename not in self._sources:
            self._sources[code.co_filename] = _source_codes(code.co_filename, self.config)
        compiles = self._sources[code.co_filename]
        for module_code in compiles:
            here = [own for own in _codes_in(module_code)
                    if own.co_name == code.co_name and own.co_firstlineno == code.co_firstlineno]
            for ordinal, own in enumerate(here):
                if _same_code(code, own):
                    plain = [own for own in _codes_in(compiles[0])
                             if own.co_name == code.co_name and own.co_firstlineno == code.co_firstlineno]
                    body = plain[ordinal] if ordinal < len(plain) else own
                    qualname = getattr(body, "co_qualname", body.co_name)
                    return dotted, (f"body:{os.path.normcase(dotted)}:{qualname}:{body.co_firstlineno}:"
                                    f"{ordinal}:{_digest(body)}")
        return f"!source-mismatch={dotted}", f"foreign:{_digest(code)}"


def _key(item, module: str, body: str) -> str:  # noqa: ANN001
    # The identity is the test body ``_Bodies.identify`` read from the file's own text (through every
    # wrapper), never an object: distinct functools.wraps wrappers of one test (adversary r4 pass 11
    # A2) and equivalent copies of its code object (r5: sol r4 A1) are one test.
    cls = getattr(item, "cls", None)
    spec = getattr(item, "callspec", None)
    return "|".join((module, getattr(cls, "__qualname__", ""), body, spec.id if spec is not None else ""))


class _Recorder:
    def __init__(self, config) -> None:  # noqa: ANN001
        self.config = config
        self.rows: dict[str, dict] = {}
        self.items: dict[str, object] = {}  # node id -> the very item object the row was read from
        self.codes: dict[str, object] = {}  # node id -> the code object its body runs (watched, not keyed)
        self.base = Path(str(config.invocation_params.dir)).resolve()
        self.root = Path(str(config.rootpath)).resolve()
        self.bodies = _Bodies(self.base, config)
        self.tool = self._claim_tool()
        self._expect: object = None  # the code object whose start marks the running test called
        self._started = False

    @staticmethod
    def _claim_tool() -> int | None:
        """A free sys.monitoring tool id, or None (then no test reads as called: fail closed)."""
        monitoring = getattr(sys, "monitoring", None)
        for tool in _TOOL_IDS if monitoring is not None else ():
            try:
                monitoring.use_tool_id(tool, "ci-pytest-floor-recorder")
            except ValueError:  # in use (an in-process nested pytest's recorder, a profiler)
                continue
            return tool
        return None

    def _on_start(self, code, offset):  # noqa: ANN001, ANN202 (sys.monitoring PY_START callback)
        if code is self._expect:
            self._started = True

    def pytest_collection_finish(self, session) -> None:  # noqa: ANN001
        for item in session.items:
            module = _module(item, self.base, self.root)
            code = _code(item)
            code_module, body = self.bodies.identify(code)
            self.items[item.nodeid] = item
            self.codes[item.nodeid] = code
            self.rows[item.nodeid] = {"module": module,
                                      "code": code_module,
                                      "key": _key(item, module, body),
                                      "reached": False, "called": False, "skipped": False, "failed": False}

    def _row(self, item):  # noqa: ANN001, ANN202
        """The row of this very item object, or None: an item swapped in after the record keeps its
        node id but is another object (adversary r3 pass 7 A1)."""
        return self.rows.get(item.nodeid) if self.items.get(item.nodeid) is item else None

    @pytest.hookimpl(hookwrapper=True, tryfirst=True)
    def pytest_runtest_protocol(self, item, nextitem):  # noqa: ANN001, ANN201
        # Only an item that reaches the run loop is reported: one deselected after the record was
        # read never gets here (r4: adversary pass 8 A2, sol r3 A2, opus key3 r3 blocker 1).
        row = self._row(item)
        if row is not None:
            row["reached"] = True
        yield

    @pytest.hookimpl(hookwrapper=True, tryfirst=True)
    def pytest_runtest_call(self, item):  # noqa: ANN001, ANN201
        # The outermost wrapper of the call phase: the row is called only when the test's own
        # collected code object starts executing between here and the end of the phase, whatever the
        # hooks inside do (r4: a swapped item.obj, a pytest_pyfunc_call that returns True).
        row, code = self._row(item), self.codes.get(item.nodeid)
        watch = row is not None and code is not None and self.tool is not None
        if watch:
            monitoring = sys.monitoring
            self._expect, self._started = code, False
            monitoring.register_callback(self.tool, monitoring.events.PY_START, self._on_start)
            monitoring.set_local_events(self.tool, code, monitoring.events.PY_START)
        try:
            yield
        finally:
            if watch:
                sys.monitoring.set_local_events(self.tool, code, 0)
                sys.monitoring.register_callback(self.tool, sys.monitoring.events.PY_START, None)
                if self._started:
                    row["called"] = True
                self._expect, self._started = None, False

    def pytest_unconfigure(self, config) -> None:  # noqa: ANN001
        if self.tool is not None:
            sys.monitoring.free_tool_id(self.tool)
            self.tool = None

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
