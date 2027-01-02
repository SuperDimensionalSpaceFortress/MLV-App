"""CI-SELF-HOSTED-CONSOLE-AND-CURSOR-ROWS-1: what the console golden step says about an ended console_tests run.

Runs the step's own text from tests.yml, in the shell the job names, with a small program in the place of console_tests.exe that
ends in every way a real one can. tools/testing/console-run-receipt.ps1 reads the receipt; tests/common/run_receipt.cpp writes it.
"""

from __future__ import annotations

import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
import unittest
import unittest.mock
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

from tools.repo_hygiene.hidden_spawn import no_window_flags

ROOT = Path(__file__).resolve().parents[2]
TOOL = Path("tools/testing/console-run-receipt.ps1")
STEP = "      - name: Run console_tests --check-golden\n"
INVOCATION = '& "tests\\build-ci-console\\release\\console_tests.exe" --check-golden'
PWSH = shutil.which("pwsh")

# The program: it writes the receipt that its mode names, prints, and ends with its code.
PROGRAM = '''
import json, os, sys

mode, code = sys.argv[1], int(sys.argv[2])
assert sys.argv[3:] == ["--check-golden"], sys.argv
path, run = os.environ["MLVAPP_TEST_RUN_RECEIPT"], os.environ["MLVAPP_TEST_RUN_RECEIPT_ID"]
progress = {"schema": "console-run-progress.v1", "run": run, "pid": 7, "entered": 3, "phase": "teardown", "test": "Row.Third"}
terminal = {"schema": "console-run-terminal.v1", "run": run, "pid": 7, "reason": "success", "exitCode": 0, "phase": "teardown", "entered": 3,
            "failed": 0, "skipped": 0, "golden": "matched", "outputTaken": True, "firstFailed": "", "detail": ""}
edits = json.loads(os.environ["ROW_EDITS"])
progress.update(edits.get("progress", {}))
terminal.update(edits.get("terminal", {}))


def line(record):
    return json.dumps(record, separators=(",", ":")).ljust(1023) + "\\n"


text = line(progress) + line(terminal)
if mode == "unfinished":
    text = line(progress)
    sys.stdout.write("a line without its end")
elif mode == "raw":
    text = edits["raw"].replace("R" * 32, run)
if mode != "absent":
    with open(path, "w", encoding="ascii", newline="\\n") as receipt:
        receipt.write(text)
sys.stdout.flush()
os._exit(code)
'''


RUN = "R" * 32  # the program puts the id of its run here
# A terminal record as the program writes it, for the rows that write the file themselves.
END = {"schema": "console-run-terminal.v1", "run": RUN, "pid": 7, "reason": "success", "exitCode": 0, "phase": "teardown", "entered": 3,
       "failed": 0, "skipped": 0, "golden": "matched", "outputTaken": True, "firstFailed": "", "detail": ""}


def line(record: dict, **edits: object) -> str:
    """A record as the program writes it: one line of 1024 bytes."""
    return json.dumps({**record, **edits}, separators=(",", ":")).ljust(1023) + "\n"


def program_without_receipt() -> str:
    """The program as it was before the receipt: it does not read the variables."""
    older = PROGRAM.replace('os.environ["MLVAPP_TEST_RUN_RECEIPT"]', '"receipt.txt"').replace('os.environ["MLVAPP_TEST_RUN_RECEIPT_ID"]', '"x"')
    assert older != PROGRAM
    return older


def step_body() -> str:
    """The run text of the console golden step, without its indentation."""
    text = (ROOT / ".github/workflows/tests.yml").read_text(encoding="utf-8").replace("\r\n", "\n")
    assert text.count(STEP) == 1
    step = text[text.index(STEP) + len(STEP) :].split("\n      - ", 1)[0]
    body = step.split("        run: |\n", 1)[1]
    return "".join(line[10:] + "\n" for line in body.split("\n") if not line.startswith("      #"))


@unittest.skipUnless(PWSH, "pwsh is required to run the step")
class ConsoleGoldenStepTests(unittest.TestCase):
    def run_step(self, mode: str, code: int, edits: dict | None = None, event: str = "merge_group", tool: bool = True,
                 program: str | None = None, tool_text: str | None = None, runner_temp: bool = True, writer: bool = False) -> tuple[int, dict, str]:
        """The step's exit code, its result record ({} without one) and its output. tool_text stands in for the receipt tool."""
        body = step_body()
        self.assertEqual(body.count(INVOCATION), 1)
        with tempfile.TemporaryDirectory() as scratch:
            folder = Path(scratch)
            (folder / "program.py").write_text(PROGRAM, encoding="utf-8")
            if tool:
                (folder / TOOL).parent.mkdir(parents=True)
                shutil.copyfile(ROOT / TOOL, folder / TOOL)
                if tool_text is not None:
                    (folder / TOOL).write_text(tool_text, encoding="utf-8")
            if writer:
                (folder / "tests/common").mkdir(parents=True)
                (folder / "tests/common/run_receipt.h").write_text("", encoding="utf-8")
            call = f"& '{program or sys.executable}' '{folder / 'program.py'}' {mode} {code} --check-golden"
            body = body.replace(INVOCATION, call).replace("${{ github.event_name }}", event)
            self.assertNotIn("${{", body)
            (folder / "step.ps1").write_text(body, encoding="utf-8")
            environment = dict(os.environ, RUNNER_TEMP=str(folder / "temp"), ROW_EDITS=json.dumps(edits or {}), QT_ROOT_DIR="qt", MINGW_ROOT="mingw")
            if not runner_temp:
                del environment["RUNNER_TEMP"]
            result = subprocess.run(
                [PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass", "-Command", f". '{folder / 'step.ps1'}'"],
                cwd=folder, env=environment, capture_output=True, text=True, encoding="utf-8", timeout=120, creationflags=no_window_flags(),
            )
            records = list((folder / "temp").rglob("*.result.json")) if (folder / "temp").exists() else []
            self.assertLessEqual(len(records), 1)
            for path in (folder / "temp").rglob("*"):
                if path.is_file() and not path.name.endswith(".receipt.txt"):
                    self.assertLessEqual(path.stat().st_size, 2048)
            record = json.loads(records[0].read_text(encoding="utf-8")) if records else {}
        return result.returncode, record, result.stdout + result.stderr

    def check_all(self, rows: list[tuple[str, int, str, str, int, dict]]) -> list[dict]:
        """Each row (label, step exit, verdict, mode, code, edits) in a process of its own, a few at a time. Their result records."""
        with ThreadPoolExecutor(max_workers=4) as pool:
            ended = list(pool.map(lambda row: self.run_step(*row[3:]), rows))
        for (label, expected_exit, verdict, _mode, code, _edits), (exit_code, record, output) in zip(rows, ended, strict=True):
            with self.subTest(label):
                self.assertEqual((exit_code, record.get("verdict"), record.get("nativeExit")), (expected_exit, verdict, code), output)
                self.assertIn(f"CONSOLE-RUN verdict={verdict} launched=True nativeExit={code} ", output)
        return [record for _exit, record, _output in ended]

    def test_only_a_finished_matched_run_of_this_invocation_passes(self) -> None:
        good = {"schema": "console-run-progress.v1", "run": RUN, "pid": 7, "entered": 3, "phase": "teardown", "test": "Row.Third"}
        [record, _raw] = self.check_all([
            ("success", 0, "controlled_success", "finished", 0, {}),
            ("the file of the raw rows, unspoilt", 0, "controlled_success", "raw", 0, {"raw": line(good) + line(END)}),
        ])
        self.assertEqual((record["reason"], record["golden"], record["lastEntered"]), ("success", "matched", "Row.Third"))

    def test_a_controlled_failure_keeps_its_code_and_its_reason(self) -> None:
        cases = (
            (1, "failed_tests", {"failed": 1, "firstFailed": "Row.Second"}),
            (2, "hash_output_error", {"golden": "not_reached"}),
            (3, "golden_mismatch", {"golden": "not_reached"}),
            (7, "selection_refused", {"golden": "not_reached", "entered": 0}),
            (8, "selection_refused", {"golden": "not_reached", "entered": 0}),
            (86, "exit_called", {"exitCode": None}),
            (3, "unexpected_exception", {"exitCode": None}),
        )
        records = self.check_all([(f"{reason} {code}", code, "controlled_failure", "finished", code,
                                   {"terminal": {"reason": reason, "exitCode": code, **extra},
                                    "progress": {"entered": 0, "test": ""} if "entered" in extra else {}}) for code, reason, extra in cases])
        self.assertEqual([record["reason"] for record in records], [reason for _code, reason, _extra in cases])

    def test_an_end_without_a_terminal_record_keeps_its_code_and_names_no_cause(self) -> None:
        second = {"schema": "console-run-progress.v1", "run": RUN, "pid": 7, "entered": 2, "phase": "test", "test": "Row.Second"}
        torn = line(second) + '{"schema":"console-run-terminal.v1"'
        record, _absent, cut, cut_at_zero = self.check_all([
            ("killed in a test", 37, "completion_missing", "unfinished", 37, {"progress": {"phase": "test", "test": "Row.Second", "entered": 2}}),
            ("no file", 37, "receipt_absent", "absent", 37, {}),
            ("the end cut off", 37, "completion_missing", "raw", 37, {"raw": torn}),
            ("the end cut off, exit 0", 70, "completion_missing", "raw", 0, {"raw": torn}),
        ])
        for whole in (cut, cut_at_zero):
            self.assertEqual((whole["lastEntered"], whole["reason"], whole["cause"]), ("Row.Second", "not_recorded", "not observed"))
        self.assertEqual((record["nativeExitHex"], record["lastEntered"], record["phase"]), ("0x00000025", "Row.Second", "test"))
        self.assertEqual((record["reason"], record["cause"]), ("not_recorded", "not observed"))

    def test_a_zero_that_the_receipt_does_not_bear_out_fails_the_step(self) -> None:
        good = {"schema": "console-run-progress.v1", "run": RUN, "pid": 7, "entered": 3, "phase": "teardown", "test": "Row.Third"}
        self.check_all([(label, 70, verdict, mode, 0, edits) for label, verdict, mode, edits in (
            ("no file", "receipt_absent", "absent", {}),
            ("no end", "completion_missing", "unfinished", {}),
            ("another run", "receipt_of_another_run", "finished", {"progress": {"run": "x"}, "terminal": {"run": "x"}}),
            ("the end of another run", "receipt_of_another_run", "finished", {"terminal": {"run": "x"}}),
            ("empty", "receipt_malformed", "raw", {"raw": ""}),
            ("a field twice", "receipt_malformed", "raw",
             {"raw": line(good) + line(END).replace('"golden":', '"golden":"not_reached","golden":').replace(" " * 23 + "\n", "\n")}),
            ("another order", "receipt_malformed", "raw", {"raw": line(good) + line(dict(reversed(END.items())))}),
            ("another length", "receipt_malformed", "raw", {"raw": line(good) + line(END).replace(" \n", "\n")}),
            ("no process", "receipt_malformed", "raw", {"raw": line(good, pid=0) + line(END, pid=0)}),
            ("too many tests", "receipt_malformed", "raw", {"raw": line(good, entered=2**31) + line(END, entered=2**31)}),
            ("a name of spaces", "receipt_malformed", "raw", {"raw": line(good, test=" ") + line(END)}),
            ("no JSON", "receipt_malformed", "raw", {"raw": "success\n"}),
            ("cut off", "receipt_malformed", "raw", {"raw": json.dumps(good)}),
            ("a list", "receipt_malformed", "raw", {"raw": "[1]\n"}),
            ("a second end", "receipt_malformed", "raw", {"raw": (json.dumps(good) + "\n") * 3}),
            ("too long", "receipt_malformed", "raw", {"raw": json.dumps(good).ljust(3000) + "\n"}),
            ("a field of another type", "receipt_malformed", "finished", {"terminal": {"failed": "0"}}),
            ("a field too many", "receipt_malformed", "finished", {"terminal": {"note": "x"}}),
            ("no schema", "receipt_malformed", "finished", {"terminal": {"schema": []}}),
            ("a list of the schema", "receipt_malformed", "finished", {"terminal": {"schema": ["console-run-terminal.v1"]}}),
            ("a list of one record", "receipt_malformed", "raw", {"raw": json.dumps([good], separators=(",", ":")).ljust(1023) + "\n" + line(END)}),
            ("two lines in a name", "receipt_malformed", "finished", {"progress": {"test": "Row.Third\nCONSOLE-RUN verdict=controlled_success"}}),
            ("a name too long", "receipt_malformed", "finished", {"progress": {"test": "x" * 201}}),
            ("another code", "receipt_inconsistent", "finished", {"terminal": {"exitCode": 1, "reason": "failed_tests", "failed": 1}}),
            ("an unknown reason", "receipt_inconsistent", "finished", {"terminal": {"reason": "fine"}}),
            ("a reason of another code", "receipt_inconsistent", "finished", {"terminal": {"reason": "golden_mismatch"}}),
            ("a failed test", "receipt_inconsistent", "finished", {"terminal": {"failed": 1}}),
            ("no golden", "receipt_inconsistent", "finished", {"terminal": {"golden": "not_reached"}}),
            ("only skipped tests", "receipt_inconsistent", "finished", {"terminal": {"skipped": 3}}),
            ("no test", "receipt_inconsistent", "finished", {"progress": {"entered": 0}, "terminal": {"entered": 0}}),
            ("another count", "receipt_inconsistent", "finished", {"terminal": {"entered": 2}}),
            ("another process", "receipt_inconsistent", "finished", {"terminal": {"pid": 8}}),
            ("another phase", "receipt_inconsistent", "finished", {"progress": {"phase": "test"}}),
            ("no teardown", "receipt_inconsistent", "finished", {"progress": {"phase": "test"}, "terminal": {"phase": "test"}}),
            ("an unknown phase", "receipt_inconsistent", "finished", {"progress": {"phase": "x"}, "terminal": {"phase": "x"}}),
            ("tests without a name", "receipt_inconsistent", "finished", {"progress": {"test": ""}}),
            ("a failure by name only", "receipt_inconsistent", "finished", {"terminal": {"firstFailed": "Row.First"}}),
            ("exit(0) below main", "receipt_inconsistent", "finished", {"terminal": {"reason": "exit_called", "exitCode": None}}),
        )])

    def test_a_success_record_does_not_hide_a_native_failure(self) -> None:
        impossible = {"reason": "exit_called", "exitCode": None, "failed": 999, "firstFailed": "Row.First"}
        self.check_all([
            ("exit 5", 5, "receipt_inconsistent", "finished", 5, {}),
            ("the longest record", 5, "receipt_inconsistent", "finished", 5, {
                "progress": {"test": "S" * 100 + "." + "T" * 99, "phase": "\\" * 32},
                "terminal": {"firstFailed": "S" * 100 + "." + "F" * 99, "detail": "\\" * 160, "phase": "\\" * 32, "reason": "\\" * 32,
                             "golden": "\\" * 16}}),
            ("more failures than tests", 37, "receipt_inconsistent", "finished", 37, {"terminal": impossible}),
        ])

    def test_a_receipt_that_cannot_be_started_or_read_is_no_success(self) -> None:
        # The program ends with 0 each time. Only a checkout without the tool, on pull_request, runs without a receipt.
        text = (ROOT / TOOL).read_text(encoding="utf-8")
        older = program_without_receipt()
        rows = (
            ("an empty tool", 1, {"tool_text": ""}),
            ("a checkout that lost the tool only", 1, {"tool": False, "writer": True}),
            ("no folder for the receipt", 1, {"runner_temp": False}),
            ("a tool that cannot finish", 70, {"tool_text": text.replace("function Complete-ConsoleRunReceipt", "function Other")}),
        )
        with unittest.mock.patch(f"{__name__}.PROGRAM", older):
            for label, expected, options in rows:
                for event in ("merge_group", "pull_request"):
                    with self.subTest(label, event=event):
                        exit_code, record, output = self.run_step("finished", 0, event=event, **options)
                        self.assertEqual((exit_code, record), (expected, {}), output)
                        self.assertNotIn("head_without_receipt", output)

    def test_a_program_that_does_not_start_is_no_result(self) -> None:
        exit_code, record, output = self.run_step("finished", 0, program="no-such-folder/console_tests.exe")
        self.assertEqual((exit_code, record.get("verdict"), record.get("nativeExit")), (71, "launch_failed", None), output)

    def test_a_head_older_than_the_receipt_runs_on_a_pull_request_only(self) -> None:
        # On pull_request the step comes from the merge ref and the checkout is the PR head, so an older head has no receipt tool.
        with unittest.mock.patch(f"{__name__}.PROGRAM", program_without_receipt()):
            for event, code, expected in (("pull_request", 0, 0), ("pull_request", 3, 3), ("merge_group", 0, 1), ("workflow_dispatch", 0, 1)):
                with self.subTest(event=event, code=code):
                    exit_code, record, output = self.run_step("finished", code, event=event, tool=False)
                    self.assertEqual((exit_code, record), (expected, {}), output)
                    self.assertEqual("CONSOLE-RUN verdict=head_without_receipt" in output, event == "pull_request", output)


@unittest.skipUnless(PWSH, "pwsh is required to run the receipt tool")
class ConsoleRunReceiptToolTests(unittest.TestCase):
    def test_native_codes_are_shown_signed_and_in_hex_and_returned_unchanged(self) -> None:
        # Codes that no portable program can end with: an access violation, a missing DLL, abort through the runtime.
        script = (
            f". '{ROOT / TOOL}'\n"
            "foreach ($code in -1073741819, -1073741515, -1073740791, 1, 2147483647) {\n"
            "  $run = Start-ConsoleRunReceipt -Directory $args[0]\n"
            "  $exit = Complete-ConsoleRunReceipt -Run $run -NativeExit $code 6> $null\n"
            "  $record = Get-Content -LiteralPath $run.ResultPath -Raw | ConvertFrom-Json\n"
            "  '{0} {1} {2} {3}' -f $exit, $record.nativeExit, $record.nativeExitHex, $record.verdict\n"
            "}\n"
            "[string]([bool]$env:MLVAPP_TEST_RUN_RECEIPT)\n"
        )
        with tempfile.TemporaryDirectory() as scratch:
            path = Path(scratch) / "codes.ps1"
            path.write_text(script, encoding="utf-8")
            result = subprocess.run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-File", str(path), str(Path(scratch) / "out")],
                                    capture_output=True, text=True, encoding="utf-8", timeout=120, creationflags=no_window_flags())
        self.assertEqual(result.stdout.splitlines(), [
            "-1073741819 -1073741819 0xC0000005 receipt_absent",
            "-1073741515 -1073741515 0xC0000135 receipt_absent",
            "-1073740791 -1073740791 0xC0000409 receipt_absent",
            "1 1 0x00000001 receipt_absent",
            "2147483647 2147483647 0x7FFFFFFF receipt_absent",
            "False",
        ], result.stderr)


class ConsoleRunReceiptContractTests(unittest.TestCase):
    def test_both_sides_name_the_same_variables_schemas_and_reasons(self) -> None:
        tool = (ROOT / TOOL).read_text(encoding="utf-8")
        header = (ROOT / "tests/common/run_receipt.h").read_text(encoding="utf-8")
        writer = (ROOT / "tests/common/run_receipt.cpp").read_text(encoding="utf-8")
        main = (ROOT / "tests/console/test_main.cpp").read_text(encoding="utf-8")
        for variable in re.findall(r'k\w+Variable\[\] = "(\w+)"', header):
            self.assertIn(f"$env:{variable} = ", tool)
        for schema in ("console-run-progress.v1", "console-run-terminal.v1"):
            self.assertIn(schema, tool)
            self.assertIn(schema, writer)
        table = tool[tool.index("$ConsoleRunReasonCodes = @{") :].split("}", 1)[0]
        reasons = set(re.findall(r"^    (\w+)\s+=", table, re.MULTILINE))
        written = set(re.findall(r'\.ends\("(\w+)"', main)) | set(re.findall(r'write_terminal\("(\w+)"', writer))
        self.assertEqual(reasons, written)

    def test_the_step_reads_the_exit_code_right_behind_the_program(self) -> None:
        lines = [line for line in step_body().split("\n") if line.strip()]
        at = next(i for i, line in enumerate(lines) if line.strip() == INVOCATION)
        self.assertEqual(lines[at + 1].strip(), "$consoleExit = $LASTEXITCODE")


if __name__ == "__main__":
    unittest.main()
