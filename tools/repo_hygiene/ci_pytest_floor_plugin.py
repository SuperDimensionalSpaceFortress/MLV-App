"""pytest plugin for the runtime test-count floor (CI-HYGIENE-PYTEST-RUN-PIN-1).

Each required pytest step of .github/workflows/tests.yml loads it through its own env
(``PYTEST_ADDOPTS: -p tools.repo_hygiene.ci_pytest_floor_plugin --junitxml=<report>.xml``) and it
writes ``<report>.floor.json`` beside the junit report: one row per collected test ITEM (the item
object itself, never its node id, which a conftest can set to one value for every item; r8 B2), read
from pytest's own item objects rather than from junit attributes (a conftest can rewrite a junit
``name`` / ``classname`` or add a junit property through ``record_xml_attribute`` /
``record_property``; adversary r2 pass 5 A1-A3):

- ``module``: the dotted path of the test's file relative to the invocation directory, so the
  floor binds the test to its step's modules; it is read from the item's path, its node id, its
  collecting ``pytest.Module`` node and the imported module's ``__file__``, and a ``!`` marker no
  step owns when they disagree (pass 6 A1: a conftest rewrote ``item.path``);
- ``code``: the dotted module of the file the test's own code object was compiled from
  (``co_filename`` of the collected callable's real function, through a ``functools.partial`` /
  ``partialmethod``, a bound method and its decorators' ``__wrapped__``; r8 B1), so another
  file's functions re-parented under this step's module (``Function.from_parent(callobj=...)``) or
  exported through its globals (``runpy.run_path`` + ``globals().update``) name the file they came
  from, which the floor binds to the step's modules too (r4: adversary pass 8 A3, pass 9 A2);
- ``key``: the test's identity (file, class, test BODY, parametrize id), never an object identity:
  the body is the function of the file's own text that the collected code matches (its dotted
  module, qualified name, first line and the digest of its plain compile, read by ``_Bodies``; no
  ordinal), so one test body collected many times, under its own name or another, through a
  wrapper, as an equivalent ``code.replace()`` / marshal copy, or as the plain rather than the
  assert-rewritten compile, is one test (pass 4 A2, pass 5 A2, pass 11 A2; r5: sol r4 A1). Tests a
  conftest ADDS as new classes or parametrize ids are new keys (pytest's own test identity);
  loop-generated tests sharing one body read as one test (fail closed);
- ``reached``: pytest ran the item's runtest protocol, so a test deselected after the record was
  read (a ``pytest_collection_finish`` hookwrapper) is not reported (r4: pass 8 A2);
- ``called``: the test's collected code object started executing while pytest had that very item
  set up (on pytest's own ``SetupState`` stack, from its setup to its teardown), observed by
  ``sys.monitoring`` (``PY_START`` on the collected code objects, watched for the session), so a
  callable swapped in by a ``pytest_runtest_call`` / ``pytest_pyfunc_call`` hook, or a hook that
  returns without calling, never reads as called (r4: pass 8 A1, pass 9 A1, opus key3 r3), and no
  hook ordered outside the recorder's can run the body unseen (r8: adversary pass 22 A1); never
  under ``--setup-only`` / ``--setup-plan`` / ``--collect-only`` unless committed code calls the
  body itself (the forging limit below), never for a test skipped at setup;
- ``skipped`` / ``failed``: from the test's own setup, call and teardown reports (a subtest's skip
  does not skip its test; a subtest's failure fails it).

Unloading the plugin writes no record, so the floor fails. What this in-process record does NOT
stop: committed code in the same process that rewrites the record or the junit report after they
are written (a conftest ``pytest_unconfigure``), or that runs the original code object and then
forges the outcome. Attesting the run from outside the pytest process is a separate card.
"""

from __future__ import annotations

import functools
import json
import os
import struct
import sys
import types
from pathlib import Path

import pytest

RECORD_SCHEMA = "ci-pytest-floor-record.v2"
# The ``code`` field of a row whose body the recorder could not read: ``<this><exception type>@<node id>``.
UNREADABLE_BODY = "!unreadable-body="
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
    """The code object the test's body runs: the collected callable followed to its real function
    through every layer pytest and unittest call through -- a ``functools.partial``'s ``func`` (pytest's
    ``get_real_func`` unwraps it and runs the test; r8 B1: adversary r7 pass 21 A2), a
    ``functools.partialmethod`` (the descriptor itself, or the method it makes, which names it in
    ``__partialmethod__``), a bound method's ``__func__``, and every ``__wrapped__`` a decorator left
    (``mock.patch``, ``functools.wraps``) -- or None when the item has no Python function (a doctest,
    a custom item) or the layers loop. The code names the file its function was compiled from, so a
    partial over another file's function is still that file's (foreign) body."""
    func = getattr(item, "obj", None)
    seen: list[object] = []  # every layer visited, held so an identity check is never against a freed id
    while func is not None:
        if any(func is layer for layer in seen) or len(seen) > sys.getrecursionlimit():
            return None  # a cycle (``__wrapped__`` pointing back), as inspect.unwrap refuses
        seen.append(func)
        partialmethod = getattr(func, "__partialmethod__", None)
        if isinstance(func, (functools.partial, functools.partialmethod)):
            func = func.func
        elif isinstance(partialmethod, functools.partialmethod):
            func = partialmethod.func
        elif getattr(func, "__func__", None) is not None:
            func = func.__func__
        elif getattr(func, "__wrapped__", None) is not None:
            func = func.__wrapped__
        else:
            break
    code = getattr(func, "__code__", None)
    return code if type(code) is types.CodeType else None


# Every data field of a code object besides co_consts (which ``_walk`` walks with sharing): each is
# observable by the test's own code (``sys._getframe().f_code.co_stacksize``, ``f_lineno`` from
# co_linetable, ``__qualname__``), so a copy differing in any of them is another body (adversary r6
# pass 16 A1). co_lines / co_positions / co_lnotab are views of co_linetable; a test pins that this
# tuple covers every data field of the running Python's code objects.
_CODE_FIELDS = ("co_code", "co_names", "co_varnames", "co_freevars", "co_cellvars", "co_name", "co_firstlineno",
                "co_flags", "co_argcount", "co_posonlyargcount", "co_kwonlyargcount", "co_exceptiontable",
                "co_nlocals", "co_stacksize", "co_filename", "co_qualname", "co_linetable")


def _float_bits(value) -> bytes:  # noqa: ANN001
    return struct.pack("<d", value)


def _int_spelling(value: int) -> str:
    """An exact int by its sign and hex digits. Never decimal: int -> str in base 10 raises ValueError
    past Python's int_max_str_digits limit (4300 digits by default), and a valid test can hold such a
    literal (r6 B2: ``0x`` + 4000 ``f``); a power-of-two base is outside that limit on every Python."""
    return ("-" if value < 0 else "") + format(-value if value < 0 else value, "x")


@functools.lru_cache(maxsize=4096)
def _file_spelling(filename: str) -> str:
    """The file a ``co_filename`` names: its resolved, case-normalised path, so every spelling of one
    file (``dir/./././test_x.py``, another case on Windows, a symlink) is one file (adversary r8 pass
    23 A1: 43 compiles of one body under 43 spellings read as 43 bodies), and its raw text when it
    does not resolve."""
    try:
        return "file:" + os.path.normcase(str(Path(filename).resolve()))
    except (OSError, ValueError, RuntimeError):
        return "raw:" + repr(filename)


def _walk(root, shared: bool = True) -> tuple[list[str], bool]:  # noqa: ANN001
    """The ONE canonical walk of a code object or a constant, behind every comparison and digest of
    this module (``_same_const``, ``_same_code``, ``_digest``, ``_Bodies.identify`` and the foreign
    body digest; r6 hub ruling). It returns ``(tokens, exact)``:

    - every value is spelled by its EXACT type, matched with ``is`` (never ``==`` / ``in``, so no
      subclass and no metaclass is ever asked anything), and only the types a compile of source text
      puts in a code object: None, Ellipsis, bool, int (sign and hex, ``_int_spelling``), str
      (``repr``), bytes (hex), float and complex by their bits (NaN payloads, -0.0; adversary r4
      pass 11 A1), tuple element by element, frozenset member by member in its iteration order (r5
      pass 13 A1, r6 pass 16 A2), slice (3.14 folds ``x[1:-1]``), and code objects by every data
      field (``_CODE_FIELDS``, r6 pass 16 A1; ``co_filename`` by the file it resolves to,
      ``_file_spelling``, r8 pass 23 A1) and constant by constant, recursively;
    - any other value is spelled ``alien`` and makes ``exact`` False, so it is never the file's own;
    - with ``shared``, the walk compares the code object's whole identity graph: EVERY object it
      reaches -- constants of every type (str included), code objects, every code field and the
      co_consts tuple itself, at every depth -- also spells the index of its first occurrence. A
      compile merges equal constants into one object (``pair = (10**6, 10**6)`` or two equal
      strings; ``pair[0] is pair[1]``), shares one co_consts / co_names tuple between equal lambdas,
      and keeps two equal code constants apart (``(lambda: 1), (lambda: 1)``), so equal objects split
      apart (r5 pass 14 A1, r6 pass 17 A1, r6 pass 18 A1) and separate objects merged into one (r6
      B1) make another body. ``code.replace()`` copies walk the same. A marshal round trip keeps
      shared references but re-sorts a frozenset's members, so it walks the same unless a set
      constant's order changes (r6 pass 17 A2); a pyc-loaded test is matched by the marshal round
      trip of the file's own compile (``_source_codes``), never by loosening this walk;
    - strings have two identity spaces, each compared in full: NAME strings (every str reached
      through a code field: co_name, co_qualname, co_filename, the strings of co_names / co_varnames
      / co_cellvars / co_freevars) and CONSTANT strings (every str reached through co_consts). Only
      whether a name string is the same object as an equal constant string is not compared: CPython
      decides that by interning history, never by the text. The first compile of a nested class in a
      process interns its co_qualname in place, so it stays one object with the class body's
      ``__qualname__`` constant (and a pyc written then keeps that), while a later compile of the
      same text finds the name interned already and keeps two (r6 real-tree false red,
      collect-r6-iter3.txt).

    No spelling here can raise on a value a compile produces (r6 B2: no decimal int -> str)."""
    first: dict[int, int] = {}  # every object but a name string -> the index of its first occurrence
    names: dict[int, int] = {}  # name strings (str reached through a code field) -> the same
    tokens: list[str] = []
    alien: list[bool] = []
    # Every object the walk has visited, held until it ends: a field read through getattr can be a
    # new object each time (an int, a tuple a Python builds on access), and an id is unique only
    # while its object lives, so no position may be given to a freed object's reused id.
    alive: list[object] = []

    def walk(value, share: bool, field: bool) -> None:  # noqa: ANN001
        kind = type(value)
        if share:
            alive.append(value)
            if field and kind is str:
                tokens.append("@n%d" % names.setdefault(id(value), len(names)))
            else:
                tokens.append("@%d" % first.setdefault(id(value), len(first)))
        if kind is types.CodeType:
            # Every field and the co_consts tuple itself are walked with sharing as well: a compile
            # shares one co_consts / co_names tuple between two equal lambdas, and a test can see
            # it (`a.__code__.co_consts is b.__code__.co_consts`; adversary r6 pass 17 A1).
            tokens.append("code{")
            for name in _CODE_FIELDS:
                tokens.append(name)
                field_value = getattr(value, name, None)
                if name == "co_filename" and type(field_value) is str:
                    # Its identity token as for any name string, its value by the file it resolves to.
                    if share:
                        alive.append(field_value)
                        tokens.append("@n%d" % names.setdefault(id(field_value), len(names)))
                    tokens.append(_file_spelling(field_value))
                    continue
                walk(field_value, share, True)
            tokens.append("co_consts")
            walk(value.co_consts, share, False)
            tokens.append("}")
        elif kind is tuple:
            tokens.append("tuple%d(" % len(value))
            for part in value:
                walk(part, share, field)
            tokens.append(")")
        elif kind is frozenset:
            # In ITERATION order: a loop over a set constant sees that order, so the same members in
            # another order are another body (adversary r6 pass 16 A2: frozenset([8, 0, 16]) for the
            # file's {0, 8, 16}). A pyc-loaded copy, whose order marshal re-sorts, is matched by the
            # marshal round trip of the file's own compile (``_source_codes``).
            tokens.append("frozenset%d(" % len(value))
            for part in value:
                walk(part, share, field)
            tokens.append(")")
        elif kind is slice:
            tokens.append("slice(")
            for part in (value.start, value.stop, value.step):
                walk(part, share, field)
            tokens.append(")")
        elif kind is float:
            tokens.append("float:" + _float_bits(value).hex())
        elif kind is complex:
            tokens.append("complex:" + (_float_bits(value.real) + _float_bits(value.imag)).hex())
        elif kind is int:
            tokens.append("int:" + _int_spelling(value))
        elif kind is bool:
            tokens.append("bool:" + ("1" if value is True else "0"))
        elif kind is str:
            tokens.append("str:" + repr(value))
        elif kind is bytes:
            tokens.append("bytes:" + value.hex())
        elif value is None:
            tokens.append("None")
        elif value is Ellipsis:
            tokens.append("Ellipsis")
        else:
            alien.append(True)
            tokens.append("alien")

    walk(root, shared, False)
    return tokens, not alien


def _same_const(x, y) -> bool:  # noqa: ANN001
    """Two constants (or code fields) are the same value, exactly, by ``_walk``'s value spelling:
    the same exact types and values, of the types a compile produces only."""
    (left, left_exact), (right, right_exact) = _walk(x, False), _walk(y, False)
    return left_exact and right_exact and left == right


def _same_code(a, b) -> bool:  # noqa: ANN001
    """Two code objects compiled from the same source text: every field and constant exactly, and
    which constants (code objects included, at every depth) are one object (``_walk``)."""
    if type(a) is not types.CodeType or type(b) is not types.CodeType:
        return False
    (left, left_exact), (right, right_exact) = _walk(a), _walk(b)
    return left_exact and right_exact and left == right


def _codes_in(code):  # noqa: ANN001, ANN202
    yield code
    for const in code.co_consts:
        if type(const) is types.CodeType:
            yield from _codes_in(const)


def _source_codes(filename: str, config) -> list:  # noqa: ANN001
    """The module code objects of ``filename``'s own text: compiled plainly, and with pytest's
    assertion rewriting as pytest imports a test module, each also through a marshal round trip (a
    pyc: marshal re-sorts a frozenset constant's members, so a cached compile can iterate a set
    constant in another order than a fresh one; r6 pass 16 A2); [] when the file cannot be read or
    parsed. The plain compile stays first: it names the body (``_Bodies.identify``)."""
    import ast
    import marshal

    codes = _fresh_codes(filename, config)
    return codes + [marshal.loads(marshal.dumps(code)) for code in codes]


def _fresh_codes(filename: str, config) -> list:  # noqa: ANN001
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


def _digest_of(tokens: list[str]) -> str:
    """The digest of a ``_walk`` spelling (json with ASCII escapes, so any str constant encodes)."""
    import hashlib

    return hashlib.sha256(json.dumps(tokens).encode("ascii")).hexdigest()[:32]


def _digest(code) -> str:  # noqa: ANN001
    """The digest of a code object's body: its ``_walk`` with sharing (every field, every constant
    exactly, and which objects are one object, code objects and fields included, at every depth).
    A ``code.replace()`` copy has the same digest, and so has a marshal round trip unless marshal
    re-sorts a frozenset constant (r6 pass 17 A2); a merge or a split of its objects, strings
    included (r5 pass 14 A1, r6 B1, r6 pass 17 A1, r6 pass 18 A1), has another."""
    return _digest_of(_walk(code)[0])


class _Bodies:
    """Which test body of a file's own text a code object is (r5: sol r4 A1, opus key3 r4 B1,
    adversary r4b A1: keyed by ``id(code)``, 43 equivalent ``code.replace()`` copies of one test were
    43 tests). A body is a function of the file's text, so its identity is read from the source code
    object it matches, never from the object itself: the file's dotted module (resolved against the
    invocation directory), and the qualified name, first line and ``_walk`` digest of the function
    that names the body (``_plain_body``: its plain compile, paired with a rewritten def by the
    source span of the node that defines it, ``_spans``; its own compile when the plain compile has
    no function from that node, as for a lambda inside ``assert True or ...``). There is no ordinal:
    two functions are one body exactly when they walk the same. The plain
    compile and pytest's assert-rewritten compile of one function are one body, and so is every
    equivalent copy of either."""

    def __init__(self, base: Path, config) -> None:  # noqa: ANN001
        self.base = base
        self.config = config
        self._sources: dict[str, list] = {}  # file name -> code objects its own text compiles to
        # id(code object of a file's own compile) -> its ``_walk``; those objects live in _sources for
        # the recorder's life, so an id is never reused for another object while it is a key here.
        self._walks: dict[int, tuple[list[str], bool]] = {}
        self._span_maps: dict[int, dict[int, str]] = {}  # id(module code in _sources) -> ``_spans``

    def _own_walk(self, own) -> tuple[list[str], bool]:  # noqa: ANN001
        walked = self._walks.get(id(own))
        if walked is None:
            walked = self._walks[id(own)] = _walk(own)
        return walked

    def identify(self, code) -> tuple[str, str]:  # noqa: ANN001
        """(``code`` field, body identity) of a test's code object. The field is the dotted module of
        the file ``code`` was compiled from once it walks exactly as a function that file's own text
        compiles to at the same line (``_walk``: every field and constant, and which constants are one
        object, at every depth), and a ``!`` marker no step owns otherwise (adversary r4 pass 10 A2:
        another file's text compiled under this file's name); a marker's identity is the code's own
        digest of the same walk, so equivalent copies of a foreign body are still one body."""
        if code is None:
            return "", "nocode"
        dotted = _dotted(code.co_filename, self.base)
        if code.co_filename not in self._sources:
            self._sources[code.co_filename] = _source_codes(code.co_filename, self.config)
        compiles = self._sources[code.co_filename]
        mine, exact = _walk(code)
        for module_code in compiles if exact else ():
            spans = self._spans(module_code)
            here = [own for own in _codes_in(module_code)
                    if own.co_name == code.co_name and own.co_firstlineno == code.co_firstlineno]
            for own in here:
                if type(own) is types.CodeType and self._own_walk(own) == (mine, True):
                    body = self._plain_body(own, here, spans, compiles[0])
                    qualname = getattr(body, "co_qualname", body.co_name)
                    return dotted, (f"body:{os.path.normcase(dotted)}:{qualname}:{body.co_firstlineno}:"
                                    f"{_digest_of(self._own_walk(body)[0])}")
        return f"!source-mismatch={dotted}", f"foreign:{_digest_of(mine)}"

    def _plain_body(self, own, here: list, spans: dict[int, str], plain_module):  # noqa: ANN001, ANN202
        """The function whose plain compile names the body of ``own`` (a function of one of the file's
        compiles, ``here`` its compile's functions of the same name and first line). The body is the
        digest of a walk, so two functions are one body exactly when they walk the same; pairing only
        maps an assert-rewritten function to its plain compile:

        - ``own`` itself when the plain compile has a function of that name and line that walks the
          same (every function the rewrite leaves alone: lambdas, nested functions without asserts);
        - otherwise the plain compile's function defined by the same source node, when exactly one
          function of ``own``'s compile and exactly one of the plain compile have that name, line and
          source span (``_spans``): a def the rewrite changed;
        - otherwise ``own``: a function only the rewrite keeps (a lambda inside ``assert True or ...``,
          adversary r7 pass 19 A1), or one whose span is not unique, as without column positions
          (``-X no_debug_ranges``, r7 pass 20 A1), is its own body, never its neighbour's."""
        mine = self._own_walk(own)
        plain_spans = self._spans(plain_module)
        plain = [p for p in _codes_in(plain_module)
                 if p.co_name == own.co_name and p.co_firstlineno == own.co_firstlineno]
        if any(self._own_walk(p) == mine for p in plain):
            return own
        span = spans.get(id(own))
        mates = [c for c in here if spans.get(id(c)) == span]
        twins = [p for p in plain if plain_spans.get(id(p)) == span]
        return twins[0] if span is not None and len(mates) == 1 and len(twins) == 1 else own

    def _spans(self, module_code) -> dict[int, str]:  # noqa: ANN001
        """id(function of a file's own compile) -> the source span of the node that defines it: the
        position (line, end line, column, end column) of the instruction of its enclosing code that
        loads it. Assert rewriting keeps the positions of the nodes it moves, so the plain and the
        rewritten compile of one def or lambda share a span, and two lambdas on one line never do.
        The bytecode is read unit by unit, never through ``dis.get_instructions``, which repr()s every
        constant and raises on an int past the str digit limit (the r6 B2 class)."""
        import dis

        load_const, extended = dis.opmap["LOAD_CONST"], dis.opmap["EXTENDED_ARG"]
        spans = self._span_maps.get(id(module_code))
        if spans is None:
            spans = self._span_maps[id(module_code)] = {}
            for parent in _codes_in(module_code):
                raw, consts = parent.co_code, parent.co_consts
                positions = list(parent.co_positions())  # one per 2-byte code unit, caches included
                prefix = 0
                for unit in range(len(raw) // 2):
                    op, arg = raw[2 * unit], raw[2 * unit + 1] | prefix
                    prefix = arg << 8 if op == extended else 0
                    if (op == load_const and arg < len(consts) and type(consts[arg]) is types.CodeType
                            and unit < len(positions)):
                        spans.setdefault(id(consts[arg]), "%s-%s.%s-%s" % tuple(positions[unit]))
        return spans


def _key(item, module: str, body: str) -> str:  # noqa: ANN001
    # The identity is the test body ``_Bodies.identify`` read from the file's own text (through every
    # wrapper), never an object: distinct functools.wraps wrappers of one test (adversary r4 pass 11
    # A2) and equivalent copies of its code object (r5: sol r4 A1) are one test.
    # The parts are encoded one to one (a JSON array, an absent class or callspec as null): a "|"
    # join let a class qualname and a parametrize id trade text, and an absent id equal an empty one
    # (adversary r7 pass 20 A2/A3).
    cls = getattr(item, "cls", None)
    spec = getattr(item, "callspec", None)
    return json.dumps([module, None if cls is None else str(getattr(cls, "__qualname__", "")), body,
                       None if spec is None else str(spec.id)])


class _Recorder:
    def __init__(self, config) -> None:  # noqa: ANN001
        self.config = config
        # A row is the collected ITEM, never its node id: a node id is a mutable label a conftest can
        # set to one value for every item (r8 B2: adversary r7 pass 21 A1, 43 passing tests read as
        # (1, 1)). Every map is keyed by id(item), and ``items`` holds each item for the session, so
        # its id is never reused by another object while it is a key here.
        self.rows: dict[int, dict] = {}
        self.items: dict[int, object] = {}  # id(item) -> the very item object the row was read from
        self.codes: dict[int, object] = {}  # id(item) -> the code object its body runs (watched, not keyed)
        self.by_nodeid: dict[str, list[int]] = {}  # node id at collection -> id(item) of each item bearing it
        self._current: object = None  # the item whose runtest protocol is running
        self.base = Path(str(config.invocation_params.dir)).resolve()
        self.root = Path(str(config.rootpath)).resolve()
        self.bodies = _Bodies(self.base, config)
        self.tool = self._claim_tool()
        self.session: object = None
        self.watched: dict[int, list[int]] = {}  # id(watched code, held in ``codes``) -> id(item) of each item running it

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
        """A watched body started: its item is called when pytest has THAT item set up right now --
        the very item object is on pytest's own ``SetupState`` stack, which holds an item from its
        setup to its teardown, in every phase. It reads pytest's state at the moment the body starts,
        never a window this recorder's hooks open, so no hook ordered outside the recorder's can run
        the body unseen (adversary r8 pass 22 A1: a later tryfirst ``pytest_runtest_call``
        hookwrapper ran it before a call-phase watch was armed). A body started while its item is not
        set up (before its setup, after its teardown, under another item, at collection) is not
        pytest's run of that test and calls nothing."""
        try:
            owners = self.watched.get(id(code))
            stack = getattr(getattr(self.session, "_setupstate", None), "stack", None) if owners else None
            for node in list(stack) if stack is not None else ():
                if id(node) in owners and self.items.get(id(node)) is node and self.codes.get(id(node)) is code:
                    self.rows[id(node)]["called"] = True
        except Exception:  # noqa: BLE001 (never raise into the test; an unattributed start calls nothing)
            pass

    def pytest_collection_finish(self, session) -> None:  # noqa: ANN001
        for item in session.items:
            if id(item) in self.rows:  # the same item object listed twice is one row
                continue
            module = _module(item, self.base, self.root)
            code = _code(item)
            try:
                code_module, body = self.bodies.identify(code)
            except Exception as exc:  # noqa: BLE001 (r6 B2 class: a typed row naming the test, never INTERNALERROR)
                # The checker turns this marker into a floor problem that names the test; no step owns it.
                code_module = f"{UNREADABLE_BODY}{type(exc).__name__}@{item.nodeid}"
                # The node id names the test in the message only; the row is the item (r8 B2 class).
                body = f"unreadable:{len(self.rows)}:{item.nodeid}"
            self.items[id(item)] = item
            self.codes[id(item)] = code
            self.by_nodeid.setdefault(item.nodeid, []).append(id(item))
            self.rows[id(item)] = {"module": module,
                                   "code": code_module,
                                   "key": _key(item, module, body),
                                   "reached": False, "called": False, "skipped": False, "failed": False}
            if code is not None:
                self.watched.setdefault(id(code), []).append(id(item))
        # Watch every collected body from here to the end of the session (``_on_start``); with no free
        # tool id nothing is watched and no test reads as called (fail closed).
        self.session = session
        if self.tool is not None and self.watched:
            monitoring = sys.monitoring
            monitoring.register_callback(self.tool, monitoring.events.PY_START, self._on_start)
            for code in {id(c): c for c in self.codes.values() if c is not None}.values():
                monitoring.set_local_events(self.tool, code, monitoring.events.PY_START)

    def _row(self, item):  # noqa: ANN001, ANN202
        """The row of this very item object, or None: an item swapped in after the record is another
        object, whatever node id it bears (adversary r3 pass 7 A1)."""
        return self.rows.get(id(item)) if self.items.get(id(item)) is item else None

    @pytest.hookimpl(hookwrapper=True, tryfirst=True)
    def pytest_runtest_protocol(self, item, nextitem):  # noqa: ANN001, ANN201
        # Only an item that reaches the run loop is reported: one deselected after the record was
        # read never gets here (r4: adversary pass 8 A2, sol r3 A2, opus key3 r3 blocker 1). The
        # reports logged inside this protocol are this item's (``pytest_runtest_logreport``).
        row = self._row(item)
        if row is not None:
            row["reached"] = True
        previous, self._current = self._current, item
        try:
            yield
        finally:
            self._current = previous

    def pytest_unconfigure(self, config) -> None:  # noqa: ANN001
        if self.tool is not None:
            monitoring = sys.monitoring
            for code in {id(c): c for c in self.codes.values() if c is not None}.values():
                monitoring.set_local_events(self.tool, code, 0)
            monitoring.register_callback(self.tool, monitoring.events.PY_START, None)
            monitoring.free_tool_id(self.tool)
            self.tool = None
        self.watched = {}

    def pytest_runtest_logreport(self, report) -> None:  # noqa: ANN001
        # A report logged inside a recorded item's own protocol, under that item's node id, is that
        # item's (its setup, call, teardown and subtest reports). Any other report is matched by the
        # node id the items bore at collection and marks EVERY row bearing it (fail closed: a failure
        # or skip that cannot be told apart is never dropped).
        current = self._current
        row = self._row(current) if current is not None and report.nodeid == current.nodeid else None
        rows = [row] if row is not None else [self.rows[key] for key in self.by_nodeid.get(report.nodeid, ())]
        for row in rows:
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
