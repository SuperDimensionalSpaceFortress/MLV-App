"""GUI-SMOKE-COUNTER-EXACT-READ-SIBLINGS-1 -- the sibling receipt readers read every deciding counter EXACTLY.

PR #920 gave the length gate one exact counter reader (Get-GuiSmokeExactCounter). Four more readers of the same receipts and logs cast
their counters: a plain ``[int64]`` rounds 1.5 to 2, reads an empty string or a missing field as 0, and throws an untyped error past its
range. Each deciding site below is driven through the script's OWN text, once per literal, and judged by ``fractions.Fraction``:

  an exact integer in range is decided on its exact value; anything else is a typed refusal that names the field.

Scripts under test (all under tools/profiling):
  compare-release-gui-smoke-ab.ps1, run-release-cuda-playback-ab.ps1, run-ultramagnus-p3-validation.ps1,
  bachelor/AttrCudaArtifacts.psm1 (Get-AttrCudaSourceFramesVerdict; also as embedded in the emitted job).
"""

from __future__ import annotations

import functools
import hashlib
import json
import re
import shutil
import subprocess
import tempfile
import unittest
from fractions import Fraction
from pathlib import Path

from tools.repo_hygiene.test_playback_clip_length_gate import PROFILING, _pwsh, _q, _summary_line, requires_pwsh

INT64_MIN, INT64_MAX = -(2 ** 63), 2 ** 63 - 1
INT32_MIN, INT32_MAX = -(2 ** 31), 2 ** 31 - 1
RUN_NONCE = "n0123456789abcdef0123456789abcdef"
MISSING = None
EMPTY = ""
# the card's six inputs, then the four it adds
VALUES = ("1.5", "9007199254740993", "9223372036854775808", "NaN", EMPTY, MISSING, "-1", "1e3", "1.0", str(INT64_MAX), str(INT64_MIN),
          # adversary 69828b64: a list whose text is a number (A1), and fractions a double rounds to a whole number (A2)
          "[0]", "[4]", "1e-400", "0.99999999999999999999999")
NUMBER = re.compile(r"[+-]?(?:[0-9]+(?:\.[0-9]*)?|\.[0-9]+)(?:[eE][+-]?[0-9]{1,4})?")


def judge(literal: str, low: int = INT64_MIN, high: int = INT64_MAX, *, via_double: bool = True) -> int | None:
    """The independent oracle: the integer ``literal`` spells, or None when it spells none in range. ``via_double``: the parser in front
    of the reader has already made a double of any literal with a point or an exponent, whose digits are unknown from 2**53 up."""
    if not NUMBER.fullmatch(literal):
        return None
    value = Fraction(literal)
    if value.denominator != 1 or not low <= value <= high:
        return None
    if via_double and re.search(r"[.eE]", literal) and abs(value) >= 2 ** 53:
        return None
    return int(value)


def nearest(literal: str | None) -> int:
    """What a rounding [int64] cast reads: the value a sibling field must hold for a cast to call the two equal (0 when there is none)."""
    literal = (literal or "").strip("[]")    # the cast reads the text of a one-element list, which is its element
    if not NUMBER.fullmatch(literal):
        return 0
    return max(INT64_MIN, min(INT64_MAX, round(Fraction(literal))))


class Raw(str):
    """A JSON literal written as it is (json.dumps would respell 1e3 or refuse NaN)."""


def js(value: object) -> str:
    """JSON text of a structure that may hold Raw literals; a MISSING member is left out."""
    if isinstance(value, Raw):
        return str(value)
    if isinstance(value, dict):
        return "{" + ",".join(f"{json.dumps(k)}:{js(v)}" for k, v in value.items() if v is not MISSING) + "}"
    if isinstance(value, (list, tuple)):
        return "[" + ",".join(js(v) for v in value) + "]"
    return json.dumps(value)


def json_literal(literal: str | None) -> object:
    return MISSING if literal is None else Raw('""') if literal == EMPTY else Raw(literal)


def log_line(event: str, fields: dict[str, object]) -> str:
    tokens = " ".join(f"{k}=" + ('""' if v == EMPTY else str(v)) for k, v in fields.items() if v is not MISSING)
    return f"[2026-12-22T11:00:00.000Z] [DEBUG] [0x1] {event} {tokens}"


def set_path(target: dict, path: str, value: object) -> None:
    *parents, leaf = path.split(".")
    for part in parents:
        target = target[part]
    target[leaf] = value


# ---- the driver: a script's own functions and its own loads, then a body, over many rows in ONE process ----------------------------

HARNESS = r"""
param([string]$ScriptPath, [string]$RowsPath, [string]$OutPath)
$ErrorActionPreference = 'Stop'
$HarnessRoot = Split-Path -Parent $ScriptPath
$tokens = $null; $parseErrors = $null
$ast = [System.Management.Automation.Language.Parser]::ParseFile($ScriptPath, [ref]$tokens, [ref]$parseErrors)
if ($parseErrors.Count) { throw "the script under test does not parse" }
foreach ($statement in $ast.EndBlock.Statements) {
    # the script's top-level functions, and the files and modules it loads itself: a reader it forgot to load is missing here too
    $keep = $statement -is [System.Management.Automation.Language.FunctionDefinitionAst]
    if (-not $keep -and $statement -is [System.Management.Automation.Language.PipelineAst]) {
        $command = $statement.PipelineElements[0]
        if ($command -is [System.Management.Automation.Language.CommandAst]) {
            $keep = ([string]$command.InvocationOperator -eq 'Dot') -or ($command.GetCommandName() -eq 'Import-Module')
        }
    }
    if ($keep) { . ([scriptblock]::Create($statement.Extent.Text.Replace('$PSScriptRoot', '$HarnessRoot'))) }
}
__BODY__
$out = [System.Collections.Generic.List[object]]::new()
foreach ($row in @(Get-Content -LiteralPath $RowsPath -Raw | ConvertFrom-Json -Depth 20)) {
    try { $got = Invoke-Row $row; [void]$out.Add([ordered]@{ threw = $false; got = $got }) }
    catch { [void]$out.Add([ordered]@{ threw = $true; got = [string]$_.Exception.Message }) }
}
[IO.File]::WriteAllText($OutPath, (ConvertTo-Json -InputObject $out.ToArray() -Depth 12 -Compress))
"""


def drive(script: Path, body: str, rows: list[dict]) -> list[dict]:
    with tempfile.TemporaryDirectory(prefix="counter-siblings-") as tmp:
        base = Path(tmp)
        (base / "harness.ps1").write_text(HARNESS.replace("__BODY__", body), encoding="utf-8")
        (base / "rows.json").write_text(json.dumps(rows), encoding="utf-8")
        proc = _pwsh(f"& {_q(base / 'harness.ps1')} -ScriptPath {_q(script)} -RowsPath {_q(base / 'rows.json')} -OutPath {_q(base / 'out.json')}",
                     timeout=600)
        out = base / "out.json"
        assert proc.returncode == 0 and out.exists(), proc.stdout + proc.stderr
        got = json.loads(out.read_text(encoding="utf-8"))
    assert len(got) == len(rows), (len(got), len(rows))
    return got


def script_text(profiling: Path, name: str) -> str:
    return (profiling / name).read_text(encoding="utf-8").replace("\r\n", "\n")


def between(text: str, start: str, end: str) -> str:
    assert text.count(start) == 1, (text.count(start), start)
    at = text.index(start)
    return text[at:text.index(end, at + len(start))]


class Row:
    """One site, one literal: what the script must do with it."""

    def __init__(self, site: str, names: tuple[str, ...], literal: str | None, accept: bool, bad: bool, payload: dict) -> None:
        self.site, self.names, self.literal, self.accept, self.bad, self.payload = site, names, literal, accept, bad, payload

    def problem(self, result: dict) -> str | None:
        """None when the script did what the oracle says; otherwise a one-line statement of the wrong accept, wrong refusal or throw."""
        shown = "<missing>" if self.literal is None else repr(self.literal)
        if result["threw"]:
            return f"{self.site}={shown}: UNTYPED THROW {result['got'][:160]}"
        refusals = [str(f) for f in result["got"]["refusals"]]
        if self.accept:
            return f"{self.site}={shown}: WRONG REFUSAL {refusals}" if refusals else None
        if not refusals:
            return f"{self.site}={shown}: WRONG ACCEPT"
        if self.bad and not any(name in f for f in refusals for name in self.names):
            return f"{self.site}={shown}: REFUSAL NAMES NO FIELD {refusals}"
        return None


# ---- 1. compare-release-gui-smoke-ab.ps1 -------------------------------------------------------------------------------------------

COMPARE = "compare-release-gui-smoke-ab.ps1"
TYPED_THROW = "build manifest is dirty|is not an exact integer|is missing; a missing counter is never read as 0|binding is invalid|differs from the per-run log|not atomically bound|do not match its capture-time"


def compare_body(profiling: Path) -> str:
    text = script_text(profiling, COMPARE)
    process = between(text, "    if ($nonce -notmatch '^[0-9a-f]{32}$' -or", "\n    $commandLine = @(")
    after_state = between(text, "        throw \"$Name visual state differs from the per-run log snapshot.\"\n    }\n", "\n    $screenshotPath = Resolve-SmokeScreenshotPath")
    summary = after_state.split("\n    }\n", 1)[1]
    metadata = between(text, "    $rawMetadata = [string]", "\n    if ((Convert-ToStableValueText $loggedMetadata) -ne")
    manifest = between(text, "    $manifestData = Get-Content" if "    $manifestData = Get-Content" in text else "    $manifestText = Get-Content", "\n    $git = Get-GitTreeBinding")
    manifest += "\n" + between(text, "    if ((Get-NestedValue $manifestData \"dirty\") -ne $false -or", "\n    $stamp = Get-EmbeddedBuildStamp")
    shot = between(text, "    if (-not [string]::Equals(\n            $screenshot.path, $eventScreenshot.path,", "\n    [pscustomobject]@{\n        json = $json")
    frames = between(text, "$presentedFrameEvidence = [ordered]@{}\n", "\n# adversary-de8e3799.json A1: the host load is judged")
    lock = between(text, "$beforeLastPresented = $presentedFrameEvidence.before.lastPresentedFrame\n", "\nif ($FailOnScreenshotDelta) {")
    return (
        "$scratch = Split-Path -Parent $RowsPath    # the driver's own temp directory, removed when the run ends\n"
        "function Read-Text($name, $text) { $path = Join-Path $scratch $name; [IO.File]::WriteAllText($path, $text); (Read-SmokeSourceOnce -Path $path).smoke }\n"
        "function Invoke-Manifest($row) {\n"
        "    $Name = 'before'; $exe = [pscustomobject]@{ path = 'C:/x/app.exe'; sha256 = 'S' }\n"
        "    $manifest = [pscustomobject]@{ path = (Join-Path $scratch 'manifest.json') }; [IO.File]::WriteAllText($manifest.path, $row.manifest)\n"
        f"{manifest}\n"
        "}\n"
        "function Invoke-Binding($row) {\n"
        "    $Name = 'before'; $nonce = '0' * 32; $buildSha = 'abc'\n"
        "    $Smoke = Read-Text 'smoke.json' $row.smoke\n"
        f"{metadata}\n"
        "    $summary = Convert-PlaybackLogLineToObject -Line $row.summary\n"
        "    $screenshotEvent = Convert-PlaybackLogLineToObject -Line $row.event\n"
        "    $screenshot = [pscustomobject]@{ path = 'shot.png'; sha256 = 'S'; length = [int64]$row.actualLength }\n"
        "    $eventScreenshot = [pscustomobject]@{ path = 'shot.png' }\n"
        "    $image = [pscustomobject]@{ width = [int]$row.width; height = [int]$row.height }\n"
        "    $capture = Get-NestedValue $Smoke 'screenshot.capture'\n"
        f"{process}\n{summary}\n{shot}\n"
        "}\n"
        "function Invoke-Frames($row) {\n"
        "    $failures = @(); $beforeSmoke = Read-Text 'before.json' $row.before; $afterSmoke = Read-Text 'after.json' $row.after\n"
        f"{frames}\n{lock}\n"
        "    @($failures)\n"
        "}\n"
        "function Invoke-Row($row) {\n"
        "    if ($row.kind -eq 'frames') { return [ordered]@{ refusals = @(Invoke-Frames $row) } }\n"
        "    try {\n"
        "        if ($row.kind -eq 'recorded') {\n"
        "            Assert-RecordedFileBinding -Actual ([pscustomobject]@{ path = 'a'; sha256 = 'S'; length = [int64]$row.actualLength }) "
        "-Recorded (Read-Text 'recorded.json' $row.recorded) -Label 'log'\n"
        "        } elseif ($row.kind -eq 'manifest') { Invoke-Manifest $row\n"
        "        } else { Invoke-Binding $row }\n"
        "    } catch {\n"
        f"        if ($_.Exception.Message -match '{TYPED_THROW}') {{ return [ordered]@{{ refusals = @($_.Exception.Message) }} }}\n"
        "        throw\n"
        "    }\n"
        "    [ordered]@{ refusals = @() }\n"
        "}\n")


def compare_binding(overrides: dict[str, object], peers: dict[str, int]) -> dict:
    """One Get-LegEvidenceBinding row: every location of a counter holds its peer value, except the overridden ones (location -> literal)."""
    peer = dict(process=77, last=104, first=103, presented=2, length=5000, width=640, height=360, serial=9, generation=4)
    peer.update(peers)
    smoke = {"evidence": {"runNonce": "0" * 32}, "process": {"id": peer["process"]},
             "validation": {"lastPresentedFrame": peer["last"], "firstPresentedFrame": peer["first"], "presentedFrames": peer["presented"]},
             "screenshot": {"capture": {"image": {"sha256": "S"}, "length": peer["length"], "frame": peer["last"], "serial": peer["serial"],
                                        "generation": peer["generation"]}}}
    metadata = {"gui_smoke_run_nonce": "0" * 32, "process_id": peer["process"], "build_sha": "abc"}
    summary = {"last_presented_frame": peer["last"], "first_presented_frame": peer["first"], "presented_frames": peer["presented"]}
    event = {"sha256": "S", "bytes": peer["length"], "width": peer["width"], "height": peer["height"], "frame": peer["last"],
             "serial": peer["serial"], "generation": peer["generation"]}
    for location, literal in overrides.items():
        where, path = location.split(":")
        if where in ("summary", "event"):
            {"summary": summary, "event": event}[where][path] = literal
        else:
            set_path({"smoke": smoke, "metadata": metadata}[where], path, json_literal(literal))
    smoke["log"] = {"raw": {"runMetadata": "run_metadata=" + js(metadata)}}
    return dict(kind="binding", smoke=js(smoke), summary=log_line("playback_smoke.summary", summary),
                event=log_line("gui_smoke.screenshot", event), actualLength=str(peer["length"]), width=peer["width"], height=peer["height"])


# counter -> every place the binding reads it from
BINDING_SITES = {
    "process": ("metadata:process_id", "smoke:process.id"),
    "last": ("summary:last_presented_frame", "smoke:validation.lastPresentedFrame", "event:frame", "smoke:screenshot.capture.frame"),
    "first": ("summary:first_presented_frame", "smoke:validation.firstPresentedFrame"),
    "presented": ("summary:presented_frames", "smoke:validation.presentedFrames"),
    "length": ("smoke:screenshot.capture.length", "event:bytes"),
    "width": ("event:width",),
    "height": ("event:height",),
    "serial": ("smoke:screenshot.capture.serial", "event:serial"),
    "generation": ("smoke:screenshot.capture.generation", "event:generation"),
}


def build_manifest(**fields: object) -> dict:
    manifest: dict[str, object] = {"head": "abc", "dirty": False, "provenanceStampDirty": 0, "provenanceStampShaMatchesHead": True, "provenanceStampSha": "abc",
                                   "sha256": "S", "exe": "app.exe", "selfContained": True, "launchProbe": {"exitCode": 0}}
    for path, value in fields.items():
        set_path(manifest, path.replace("__", "."), value)
    return dict(kind="manifest", manifest=js(manifest))


def compare_rows() -> list[Row]:
    rows = []
    for name in ("provenanceStampDirty", "launchProbe.exitCode"):
        for literal in (*VALUES, "0", "0.4"):
            exact = None if literal is None else judge(literal)
            rows.append(Row(f"manifest {name}", (name,), literal, exact == 0, exact is None, build_manifest(**{name.replace(".", "__"): json_literal(literal)})))
    for counter, locations in BINDING_SITES.items():
        for literal in VALUES:
            exact = None if literal is None else judge(literal)
            peer = nearest(literal)
            if counter in ("width", "height"):
                peer = max(INT32_MIN, min(INT32_MAX, peer))
            accept = exact is not None and exact == peer and (counter != "serial" or exact > 0)
            for location in locations:
                name = location.split(":")[1].replace("screenshot.capture.", "")
                rows.append(Row(f"binding {location}", (name,), literal, accept, exact is None, compare_binding({location: literal}, {counter: peer})))
            if len(locations) > 1:    # the same bad text on both sides: two missing or two empty counters compared equal
                names = tuple(loc.split(":")[1].replace("screenshot.capture.", "") for loc in locations)
                rows.append(Row(f"binding {counter} (every place)", names, literal, accept, exact is None,
                                compare_binding(dict.fromkeys(locations, literal), {counter: peer})))
    for literal in VALUES:
        exact = None if literal is None else judge(literal)
        rows.append(Row("recorded file length", ("length",), literal, exact is not None, exact is None,
                        dict(kind="recorded", actualLength=str(nearest(literal)), recorded=js({"path": "a", "sha256": "S", "length": json_literal(literal)}))))

        def frames(name: str, value: object, *, both: bool = False) -> dict:
            good = {"presentedFrames": 5, "firstPresentedFrame": 7, "lastPresentedFrame": 104}
            before, after = dict(good), dict(good)
            before[name] = value
            if name == "lastPresentedFrame":
                after[name] = value if both else nearest(literal)
            leg = lambda v: js({"validation": {"ok": True, "launchOnlyProbe": False, **v}})  # noqa: E731
            return dict(kind="frames", before=leg(before), after=leg(after))

        value = json_literal(literal)
        rows.append(Row("top-level presentedFrames", ("presentedFrames", "present at least two frames"), literal, exact is not None and exact >= 2, exact is None,
                        frames("presentedFrames", value)))
        rows.append(Row("top-level firstPresentedFrame", ("firstPresentedFrame", "displayed-frame advancement"), literal, exact is not None and exact != 104,
                        exact is None, frames("firstPresentedFrame", value)))
        for both in (False, True):
            rows.append(Row(f"top-level lastPresentedFrame{' (both legs)' if both else ''}", ("lastPresentedFrame",), literal,
                            exact is not None and exact != 7, exact is None, frames("lastPresentedFrame", value, both=both)))
    return rows


# ---- 2. run-release-cuda-playback-ab.ps1 -------------------------------------------------------------------------------------------

CUDA = "run-release-cuda-playback-ab.ps1"
QUIET = {"state": "quiet", "provisional": False, "reason": "fixture", "before": {"collected": True}, "after": {"collected": True}}


def cuda_body(profiling: Path) -> str:
    proof = between(script_text(profiling, CUDA), "$proofFailures = @()\nif ($baselineResult.exitCode", "\nfunction New-PlaybackCompare {")
    return (
        "$scratch = Split-Path -Parent $RowsPath    # the driver's own temp directory, removed when the run ends\n"
        "function Read-Leg($json, $log) {\n"
        "    $logPath = Join-Path $scratch 'run.log'; [IO.File]::WriteAllText($logPath, $log)\n"
        "    $jsonPath = Join-Path $scratch 'run.json'; [IO.File]::WriteAllText($jsonPath, $json.Replace('__LOG__', $logPath.Replace('\\', '\\\\')))\n"
        "    Read-SmokeSummary -Path $jsonPath -ExitCode 0\n"
        "}\n"
        "function Invoke-Row($row) {\n"
        "    $summary = @{}; $baselineResult = [pscustomobject]@{ exitCode = 0 }; $candidateResult = $baselineResult\n"
        "    $SeparateCandidateSpeedRun = $false; $candidateSpeedSummary = $null; $AllowLegacyR16TextureCandidate = $false\n"
        "    $RequireCandidateGlParity = $true; $RequireCandidateImprovesPresentedFps = $false\n"
        "    $baselineSummary = Read-Leg $row.baseline ''\n"
        "    $candidateSummary = Read-Leg $row.json $row.log\n"
        f"{proof}\n"
        "    $c = $candidateSummary\n"
        "    [ordered]@{ refusals = @($proofFailures); recorded = [ordered]@{\n"
        "        presented_frames = [string]$c.presentedFrames; gpu_texture_no_readback_frames = [string]$c.gpuTextureNoReadbackFrames\n"
        "        gpu_texture_readback_frames = [string]$c.gpuTextureReadbackFrames; scale_request_last = [string]$c.scaleRequestLast; quality_mode = [string]$c.qualityMode\n"
        "        activeProbeCount = [string]$c.glProof.activeProbeCount; parityCheckedCount = [string]$c.glProof.parityCheckedCount\n"
        "        parityMatchCount = [string]$c.glProof.parityMatchCount; mismatchCountTotal = [string]$c.glProof.mismatchCountTotal\n"
        "        distinctTextureHashes = [string]$c.glProof.distinctTextureHashes } }\n"
        "}\n")


def smoke_result(**gl: object) -> dict:
    return {"hostLoad": QUIET, "process": {"exitCode": 0}, "validation": {"ok": True, "failures": []},
            "log": {"path": "__LOG__", "summary": {"presented_frames": 3, "presented_fps": 24.0, "scale_request_last": 4, "quality_mode": 2}},
            "visualQuality": {"glOutputProof": {
                "requested": True, "activeProbeCount": 3, "textureReadbackOkCount": 3, "parityCheckedCount": 3, "parityMatchCount": 3, "mismatchCountTotal": 0,
                "distinctTextureHashes": 3, "rendererDescriptions": ["NVIDIA GeForce RTX"], "backendResolvedPaths": ["__BACKEND__"],
                "screenshotMethod": "app_internal_gl_viewport_grab", **gl}}}


def frame_log(frame: dict[str, object], totals: dict[str, object], *, source: str = "cuda_gl_rgba16_amaze_texture") -> str:
    """Three gpu_frame records, all carrying the same overridden flags, and the gpu_summary."""
    flags: dict[str, object] = {"texture_no_readback_candidate": 1, "texture_readback_candidate": 0, "texture_no_readback_active": 1, "cpu_amaze_skip": 1,
                                "r16_amaze_skip_input_borrowed": 1, "gpu_tex_nr_owned_input": 0, "gpu_tex_nr_release_before_present": 0}
    flags.update(frame)
    lines = [log_line("playback_smoke.gpu_frame", {"index": i, "texture_source": source, **flags, "texture_total_ms": "1.250"}) for i in range(3)]
    lines.append(log_line("playback_smoke.gpu_summary", {"gpu_texture_no_readback_frames": 3, "gpu_texture_readback_frames": 0, **totals}))
    return "\n".join(lines) + "\n"


def cuda_payload(where: str = "", name: str = "", literal: str | None = "0") -> dict:
    result = smoke_result()
    frame: dict[str, object] = {}
    totals: dict[str, object] = {}
    if where == "frame":
        frame[name] = literal
    elif where == "totals":
        totals[name] = literal
    elif where == "gl":
        result["visualQuality"]["glOutputProof"][name] = json_literal(literal)
    elif where == "summary":
        result["log"]["summary"][name] = json_literal(literal)
    return dict(json=js(result), log=frame_log(frame, totals), baseline=js(smoke_result()))


def cuda_rows() -> list[Row]:
    any_value = lambda v: True  # noqa: E731
    flag = ("0", "1", "1.4", "0.6", "2", "2147483648")    # A3: base threw past Int32; the app prints 0 or 1 only
    # (where, field, names a refusal may use, exact value -> accept, a missing field is accepted, extra literals)
    sites = (
        ("frame", "texture_no_readback_candidate", (), any_value, True, flag),
        ("frame", "texture_no_readback_active", ("active-no-readback-frames",), lambda v: v == 1, False, flag),
        ("frame", "cpu_amaze_skip", ("cpu-amaze-skipped-frames",), lambda v: v == 1, False, flag),
        ("totals", "gpu_texture_no_readback_frames", ("gpu-texture-no-readback-frames",), lambda v: v > 0, False, ("0.99999999999999999999999", "9007199254740993.0")),
        ("gl", "activeProbeCount", ("gl-active-probe-count",), lambda v: v >= 1, False, ("9007199254740993.0",)),
        ("gl", "parityCheckedCount", ("gl-parity-checked-count",), lambda v: v >= 1, False, ("9007199254740993.0",)),
        ("gl", "mismatchCountTotal", ("gl-parity-mismatches",), lambda v: v == 0, False, ("0.4", "0")),
    )
    rows = []
    for where, name, aliases, rule, missing_ok, extra in sites:
        for literal in (*VALUES, *extra):
            exact = None if literal is None else judge(literal, 0, 1) if where == "frame" else judge(literal)
            accept = missing_ok if literal is None else exact is not None and rule(exact)
            rows.append(Row(f"{where} {name}", (name, *aliases), literal, accept, exact is None, cuda_payload(where, name, literal)))
    return rows


CUDA_RECORDED = (("summary", "presented_frames"), ("summary", "scale_request_last"), ("summary", "quality_mode"), ("totals", "gpu_texture_no_readback_frames"),
                 ("totals", "gpu_texture_readback_frames"), ("gl", "activeProbeCount"), ("gl", "parityCheckedCount"), ("gl", "parityMatchCount"),
                 ("gl", "mismatchCountTotal"), ("gl", "distinctTextureHashes"))


# ---- 3. run-ultramagnus-p3-validation.ps1 ------------------------------------------------------------------------------------------

P3 = "run-ultramagnus-p3-validation.ps1"


def p3_body(profiling: Path) -> str:
    text = script_text(profiling, P3)
    live = between(text, "        $result = $null\n        $gpuSummary = $null\n", "\n        if ($clipFailures.Count -gt 0) {\n            foreach ($failure in $clipFailures)")
    validated = between(text, "$correctnessValidated =\n", "\n$summary = [pscustomobject]@{\n    schema = \"mlvapp-ultramagnus-p3-validation.v1\"")
    importer = between(text, "function Import-EvidencePacket {", "\n$repo = (Resolve-Path -LiteralPath $RepoRoot).Path")
    assert importer.count("exit 0") == 1 and importer.count("exit 2") == 1
    importer = importer.replace("exit 0", "return").replace("exit 2", "return")
    return (
        "$scratch = Split-Path -Parent $RowsPath    # the driver's own temp directory, removed when the run ends\n"
        "$backendFile = Join-Path $scratch 'backend.dll'; [IO.File]::WriteAllText($backendFile, 'x')\n"
        "function ConvertTo-JsonPath([string]$p) { $p.Replace('\\', '\\\\') }\n"
        "function Get-GitScalar { '' }\n"
        # the packet's archive step only: the row's own files stand in for the zip
        "function Expand-Archive { param([string]$LiteralPath, [string]$DestinationPath, [switch]$Force)\n"
        "    [IO.File]::WriteAllText((Join-Path $DestinationPath 'evidence-packet-manifest.json'), $script:rowNow.manifest)\n"
        "    [IO.File]::WriteAllText((Join-Path $DestinationPath 'summary.json'), $script:rowNow.summary)\n"
        "    [IO.File]::WriteAllText((Join-Path $DestinationPath 'artifact.bin'), 'x' * [int]$script:rowNow.artifactLength) }\n"
        f"{importer}\n"
        "function Invoke-Live($row) {\n"
        "    $clipOutput = Join-Path $scratch 'clip.json'; $log = Join-Path $scratch 'clip.log'\n"
        "    [IO.File]::WriteAllText($log, $row.log)\n"
        "    [IO.File]::WriteAllText($clipOutput, $row.json.Replace('__LOG__', (ConvertTo-JsonPath $log)).Replace('__BACKEND__', (ConvertTo-JsonPath $backendFile)))\n"
        "    $clipFailures = [System.Collections.Generic.List[string]]::new(); $warnings = [System.Collections.Generic.List[string]]::new()\n"
        "    $clipResults = @(); $failures = $clipFailures; $DryRun = $false; $screenshots = @(); $clipItem = [pscustomobject]@{ FullName = 'clip'; Name = 'clip' }\n"
        "    $receiptRawFixesEnabled = [bool]$row.rawFixes; $SpeedLeg = [bool]$row.speed; $MinPresentedFps = 20.0; $RequiredGpuNamePattern = 'NVIDIA'\n"
        f"{live}\n"
        "    $status = if ($clipFailures.Count -eq 0) { 'success' } else { 'failed' }\n"
        f"{validated}\n"
        "    $row0 = $clipResults[0]\n"
        "    $proven = if (-not $receiptRawFixesEnabled) { $true } elseif ($SpeedLeg) { $speedValidated } else { $correctnessValidated }\n"
        "    $refusals = @($clipFailures); if ($refusals.Count -eq 0 -and -not $proven) { $refusals = @('the clip passed but the leg is not validated') }\n"
        "    [ordered]@{ refusals = $refusals; recorded = [ordered]@{ gpu_texture_no_readback_frames = [string]$row0.gpuTextureNoReadbackFrames\n"
        "        gpu_texture_readback_frames = [string]$row0.gpuTextureReadbackFrames; activeProbeCount = [string]$row0.glProbeActiveCount\n"
        "        mismatchCountTotal = [string]$row0.glMismatchTotal; distinctTextureHashes = [string]$row0.glDistinctTextureHashes } }\n"
        "}\n"
        "function Invoke-Import($row) {\n"
        "    $script:rowNow = $row; $packet = Join-Path $scratch 'packet.zip'; [IO.File]::WriteAllText($packet, 'x')\n"
        "    $text = Import-EvidencePacket -PacketPath $packet -DestinationRoot (Join-Path $scratch 'import') -Repo $scratch -ExpectedHostName 'H' -RequiredGpuNamePattern 'NVIDIA' -AllowRepoHeadMismatch $true\n"
        "    [ordered]@{ refusals = @(($text | Out-String | ConvertFrom-Json).failures) }\n"
        "}\n"
        "function Invoke-Row($row) { if ($row.kind -eq 'import') { Invoke-Import $row } else { Invoke-Live $row } }\n")


LIVE_MODES = {"correctness": (True, False), "raw-off": (False, False), "speed": (True, True)}


def live_payload(mode: str, where: str = "", name: str = "", literal: str | None = "0", frame: dict | None = None) -> dict:
    raw_fixes, speed = LIVE_MODES[mode]
    result = smoke_result() if mode == "correctness" else smoke_result(activeProbeCount=0, textureReadbackOkCount=0, parityCheckedCount=0, parityMatchCount=0,
                                                                         distinctTextureHashes=0)
    flags: dict[str, object] = dict(frame or {})
    totals: dict[str, object] = {}
    if mode == "raw-off":
        flags = {"texture_no_readback_candidate": 0, "texture_no_readback_active": 0, "r16_amaze_skip_input_borrowed": 0, **flags}
        totals["gpu_texture_no_readback_frames"] = 0
    if where == "frame":
        flags[name] = literal
    elif where == "totals":
        totals[name] = literal
    elif where == "gl":
        result["visualQuality"]["glOutputProof"][name] = json_literal(literal)
    return dict(kind="live", rawFixes=raw_fixes, speed=speed, json=js(result),
                log=frame_log(flags, totals, source="cpu" if mode == "raw-off" else "cuda_gl_rgba16_amaze_texture"))


def live_rows() -> list[Row]:
    any_value = lambda v: True  # noqa: E731
    flag = ("0", "1", "1.4", "0.6", "2", "2147483648")    # A3: base threw past Int32; the app prints 0 or 1 only
    # (mode, where, field, exact value -> accept, a missing field is accepted, extra literals)
    sites = [("correctness", "gl", name, lambda v: v == 3, False, ("3", "3.4", "2.6", "[3]", "2.99999999999999999999999"))
             for name in ("activeProbeCount", "textureReadbackOkCount", "parityCheckedCount", "parityMatchCount")]
    sites += [
        ("correctness", "gl", "mismatchCountTotal", lambda v: v == 0, False, ("0", "0.4")),
        ("correctness", "gl", "distinctTextureHashes", lambda v: v > 1, False, ()),
        ("correctness", "totals", "gpu_texture_no_readback_frames", lambda v: v > 0, False, ("0.6",)),
        ("correctness", "totals", "gpu_texture_readback_frames", any_value, True, ("0",)),
        ("correctness", "frame", "texture_no_readback_candidate", lambda v: v == 1, False, flag),
        ("correctness", "frame", "texture_no_readback_active", lambda v: v == 1, False, flag),
        ("correctness", "frame", "texture_readback_candidate", any_value, True, flag),
        ("correctness", "frame", "gpu_tex_nr_release_before_present", any_value, True, flag),
        ("speed", "frame", "r16_amaze_skip_input_borrowed", lambda v: v == 1, False, flag),
        ("raw-off", "gl", "activeProbeCount", lambda v: v <= 0, False, ("0", "0.4")),
        ("raw-off", "totals", "gpu_texture_no_readback_frames", lambda v: v <= 0, False, ("0", "0.4")),
        ("raw-off", "frame", "texture_no_readback_candidate", lambda v: v != 1, False, flag),
        ("raw-off", "frame", "texture_no_readback_active", lambda v: v != 1, False, flag),
    ]
    rows = []
    for mode, where, name, rule, missing_ok, extra in sites:
        for literal in (*VALUES, *extra):
            exact = None if literal is None else judge(literal, 0, 1) if where == "frame" else judge(literal)
            accept = missing_ok if literal is None else exact is not None and rule(exact)
            names = (name,) if literal is not None else (name, "active GL output probe", "GL texture", "owned no-readback")
            rows.append(Row(f"live {mode} {where} {name}", names, literal, accept, exact is None, live_payload(mode, where, name, literal)))
    for literal in (*VALUES, *flag):    # the owned-input flag counts only when no input was borrowed
        exact = None if literal is None else judge(literal, 0, 1)
        rows.append(Row("live speed frame gpu_tex_nr_owned_input", ("gpu_tex_nr_owned_input", "owned no-readback"), literal, exact == 1, exact is None,
                        live_payload("speed", "frame", "gpu_tex_nr_owned_input", literal, frame={"r16_amaze_skip_input_borrowed": 0})))
    for shown, proof in (("missing", MISSING), ("null", Raw("null")), ("{} in a list", []), ("0", 0)):
        payload = live_payload("raw-off")
        result = smoke_result()
        result["visualQuality"]["glOutputProof"] = proof
        rows.append(Row(f"live raw-off glOutputProof ({shown})", ("glOutputProof",), None, False, True, {**payload, "json": js(result)}))
    return rows


GOOD_CLIP = {"clip": "clip", "status": "success", "validationOk": True, "gpuTextureNoReadbackFrames": 3, "activeNoReadbackFrameCount": 3,
             "cudaAmazeAcceptedTextureSourceFrameCount": 3, "cudaAmazeTextureSourceFrameCount": 3, "fallbackFrameCount": 0, "glProbeActiveCount": 3,
             "glTextureReadbackOkCount": 3, "glParityCheckedCount": 3, "glParityMatchCount": 3, "glMismatchTotal": 0, "glDistinctTextureHashes": 3,
             "glScreenshotMethod": "app_internal_gl_viewport_grab", "glRendererDescriptions": ["NVIDIA"], "glBackendArtifacts": [{"path": "x"}]}


@functools.lru_cache(maxsize=None)
def _sha256_of_xs(length: int) -> str:
    return hashlib.sha256(b"x" * length).hexdigest().upper()


def import_payload(clip: dict | None = None, *, length: object = 4, artifact_length: int = 4) -> dict:
    manifest = {"schema": "mlvapp-ultramagnus-p3-evidence-packet.v1", "source": {"host": "H", "gitStatus": []},
                "files": [{"relativePath": "artifact.bin", "length": length, "sha256": _sha256_of_xs(artifact_length)}]}
    summary = {"status": "success", "dryRun": False, "failures": [], "gpu": {"devices": [{"name": "NVIDIA"}]}, "proofMode": "correctness", "inputs": {},
               "proof": {"correctnessValidated": True}, "clipResults": [{**GOOD_CLIP, **(clip or {})}]}
    return dict(kind="import", manifest=js(manifest), summary=js(summary), artifactLength=artifact_length)


def import_rows() -> list[Row]:
    positive = lambda v: v > 0  # noqa: E731
    three = lambda v: v == 3  # noqa: E731
    sites = (("gpuTextureNoReadbackFrames", positive, ("0.6",)), ("activeNoReadbackFrameCount", positive, ("0.6",)),
             ("cudaAmazeAcceptedTextureSourceFrameCount", positive, ("0.6",)), ("cudaAmazeTextureSourceFrameCount", positive, ("0.6",)),
             ("fallbackFrameCount", lambda v: v == 0, ("0", "0.4")), ("glProbeActiveCount", three, ("3", "3.4", "2.6", "[3]", "2.99999999999999999999999")),
             ("glTextureReadbackOkCount", three, ("3", "3.4", "2.6", "[3]", "2.99999999999999999999999")), ("glParityCheckedCount", three, ("3", "3.4", "2.6", "[3]", "2.99999999999999999999999")),
             ("glParityMatchCount", three, ("3", "3.4", "2.6", "[3]", "2.99999999999999999999999")), ("glMismatchTotal", lambda v: v == 0, ("0", "0.4")),
             ("glDistinctTextureHashes", lambda v: v > 1, ()))
    rows = []
    for name, rule, extra in sites:
        for literal in (*VALUES, *extra):
            exact = None if literal is None else judge(literal)
            clip = {name: json_literal(literal)}
            names = (name,)
            if name == "cudaAmazeTextureSourceFrameCount":    # read only when the accepted count is absent
                clip["cudaAmazeAcceptedTextureSourceFrameCount"] = MISSING
                names = (name, "accepted AMaZE")
            elif name == "cudaAmazeAcceptedTextureSourceFrameCount" and literal is None:
                clip["cudaAmazeTextureSourceFrameCount"] = MISSING
                names = (name, "accepted AMaZE")
            rows.append(Row(f"import {name}", names, literal, exact is not None and rule(exact), exact is None, import_payload(clip)))
    for literal in (*VALUES, "4", "4.4", "3.6", "3.99999999999999999999999"):
        exact = None if literal is None else judge(literal)
        size = nearest(literal) if literal is not None and 0 < nearest(literal) <= 4096 else 4
        rows.append(Row("import artifact length", ("length",), literal, exact == size, exact is None,
                        import_payload(length=json_literal(literal), artifact_length=size)))
    return rows


def p3_rows() -> list[Row]:
    return live_rows() + import_rows()


# ---- 4. bachelor/AttrCudaArtifacts.psm1 --------------------------------------------------------------------------------------------

MODULE = "bachelor/AttrCudaArtifacts.psm1"
MODULE_GOOD = dict(run_nonce=RUN_NONCE, source_advanced=480, required_source_frames=480, native_fps="24.000", pace_fps="24.000", fps_override=0, wrapped=0,
                   wrap_count=0, clip_seconds="50.0", total_frames=1200, presented_frames=480)


def oracle_line(**fields: object) -> str:
    """The app's real summary line with fields set to a literal, blanked or taken out."""
    line = _summary_line(**{**MODULE_GOOD, **{k: v for k, v in fields.items() if v is not MISSING}})
    for name, value in fields.items():
        if value is MISSING:
            line, count = re.subn(rf" {name}=\S*", "", line, count=1)
            assert count == 1, name
    return line


def oracle_rows() -> list[Row]:
    sites = (("source_advanced", INT64_MIN, INT64_MAX, lambda v: v >= 480, ("479.5", "480", "479", "9007199254740993.0"), {}),
             ("required_source_frames", INT64_MIN, INT64_MAX, lambda v: v >= 480, ("479.5", "480", "479"), {"source_advanced": INT64_MAX}),
             ("fps_override", INT32_MIN, INT32_MAX, lambda v: v == 0, ("0", "0.4"), {}),
             ("wrapped", INT32_MIN, INT32_MAX, lambda v: v == 0, ("0", "0.4"), {}),
             ("wrap_count", INT64_MIN, INT64_MAX, lambda v: v <= 0, ("0", "0.4"), {}))
    rows = []
    for name, low, high, rule, extra, beside in sites:
        for literal in (*VALUES, *extra):
            # the oracle reads the token's own text, so no double stands between the digits and the reader
            exact = None if literal is None else judge(literal, low, high, via_double=False)
            rows.append(Row(f"oracle {name}", (name,), literal, exact is not None and rule(exact), exact is None,
                            dict(line=oracle_line(**{**beside, name: literal}))))
    return rows


ORACLE_BODY = (
    "$out = @(foreach ($row in $rows) {\n"
    "    try {\n"
    f"        $v = Get-AttrCudaSourceFramesVerdict -SummaryLine $row.line -ExpectedRunNonce {_q(RUN_NONCE)}\n"
    "        $refusals = @($v.failures | ForEach-Object { [string]$_ })\n"
    "        if ($v.wrapped) { $refusals += 'wrapped / wrap_count: the timeline wrapped' }\n"
    "        if ([bool]$v.invalid -ne ($refusals.Count -gt 0)) { throw 'invalid does not match the failures' }\n"
    "        [pscustomobject]@{ threw = $false; got = [pscustomobject]@{ refusals = $refusals; advanced = [string]$v.sourceAdvanced; required = [string]$v.requiredSourceFrames } }\n"
    "    } catch { [pscustomobject]@{ threw = $true; got = [string]$_.Exception.Message } }\n"
    "})\n"
    "[IO.File]::WriteAllText($outPath, (ConvertTo-Json -InputObject $out -Depth 8 -Compress))\n")


def drive_oracle(profiling: Path, rows: list[dict], *, embedded: bool = False, shell: str | None = None) -> list[dict]:
    """The oracle as a module function, or (embedded) as the emitted job carries it: the extractor's text of the oracle and of the two reader
    functions, in a directory with no sibling file."""
    module = profiling / MODULE
    with tempfile.TemporaryDirectory(prefix="counter-oracle-") as tmp:
        base = Path(tmp)
        (base / "rows.json").write_text(json.dumps(rows), encoding="utf-8")
        load = f"Import-Module {_q(module)} -Force -DisableNameChecking\n"
        if embedded:
            proc = _pwsh(load + "$t = (Get-AttrCudaEmbeddedFunctionSource -Name @('Get-AttrCudaSourceFramesVerdict')) + \"`r`n\" + "
                         f"(Get-AttrCudaEmbeddedFunctionSource -ModulePath {_q(profiling / 'gui-smoke-length-gate.ps1')} "
                         "-Name @('Test-GuiSmokeIntegerLiteral', 'Get-GuiSmokeExactCounter')); "
                         f"[IO.File]::WriteAllText({_q(base / 'embedded.ps1')}, $t)")
            assert proc.returncode == 0, proc.stdout + proc.stderr
            load = f". {_q(base / 'embedded.ps1')}\n"
        probe = base / "probe.ps1"
        # Windows PowerShell 5.1 hands a parsed array on as one object, so the rows are taken by assignment
        probe.write_text(f"$ErrorActionPreference = 'Stop'\n{load}$outPath = {_q(base / 'out.json')}\n"
                         f"$rows = ConvertFrom-Json ([IO.File]::ReadAllText({_q(base / 'rows.json')}))\n{ORACLE_BODY}", encoding="utf-8")
        if shell is None:
            proc = _pwsh(f"& {_q(probe)}", timeout=300)
        else:
            proc = subprocess.run([shell, "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass", "-File", str(probe)], capture_output=True, text=True, timeout=300)
        assert proc.returncode == 0 and (base / "out.json").exists(), proc.stdout + proc.stderr
        return json.loads((base / "out.json").read_text(encoding="utf-8"))


# ---- the site table: every script, every row ----------------------------------------------------------------------------------------

def run_sites(which: str, profiling: Path) -> list[tuple[Row, dict]]:
    if which == "oracle":
        rows = oracle_rows()
        return list(zip(rows, drive_oracle(profiling, [r.payload for r in rows])))
    name, body, rows = {"compare": (COMPARE, compare_body, compare_rows()), "cuda": (CUDA, cuda_body, cuda_rows()), "p3": (P3, p3_body, p3_rows())}[which]
    return list(zip(rows, drive(profiling / name, body(profiling), [r.payload for r in rows])))


class _SiteCase(unittest.TestCase):
    profiling = PROFILING

    def assert_sites(self, results: list[tuple[Row, dict]]) -> None:
        problems = [p for p in (row.problem(got) for row, got in results) if p]
        self.assertEqual(problems, [], f"{len(problems)} of {len(results)} rows are wrong:\n" + "\n".join(problems[:60]))


@requires_pwsh
class CompareGuiSmokeAbCounterTests(_SiteCase):
    def test_every_deciding_counter_is_read_exactly_or_refused_by_name(self) -> None:
        self.assert_sites(run_sites("compare", self.profiling))

    def test_a_normal_pair_is_bound_without_a_failure(self) -> None:
        leg = js({"validation": {"ok": True, "launchOnlyProbe": False, "presentedFrames": 5, "firstPresentedFrame": 7, "lastPresentedFrame": 104}})
        rows = [compare_binding({}, {}), dict(kind="frames", before=leg, after=leg),
                dict(kind="recorded", actualLength="12", recorded=js({"path": "a", "sha256": "S", "length": 12}))]
        for got in drive(self.profiling / COMPARE, compare_body(self.profiling), rows):
            self.assertEqual(got, {"threw": False, "got": {"refusals": []}})


@requires_pwsh
class CudaPlaybackAbCounterTests(_SiteCase):
    def test_every_deciding_counter_is_read_exactly_or_refused_by_name(self) -> None:
        self.assert_sites(run_sites("cuda", self.profiling))

    def test_every_recorded_counter_is_the_exact_value_or_nothing(self) -> None:
        cases = [(where, name, literal) for where, name in CUDA_RECORDED for literal in (*VALUES, "9007199254740993.0")]
        results = drive(self.profiling / CUDA, cuda_body(self.profiling), [cuda_payload(*case) for case in cases])
        for (where, name, literal), got in zip(cases, results):
            with self.subTest(where=where, name=name, literal=literal):
                self.assertFalse(got["threw"], got)
                exact = None if literal is None else judge(literal)
                self.assertEqual(got["got"]["recorded"][name], "" if exact is None else str(exact))

    def test_a_normal_candidate_leaves_the_proof_unchanged(self) -> None:
        got = drive(self.profiling / CUDA, cuda_body(self.profiling), [cuda_payload()])[0]
        self.assertEqual(got, {"threw": False, "got": {"refusals": [], "recorded": {
            "presented_frames": "3", "gpu_texture_no_readback_frames": "3", "gpu_texture_readback_frames": "0", "scale_request_last": "4", "quality_mode": "2",
            "activeProbeCount": "3", "parityCheckedCount": "3", "parityMatchCount": "3", "mismatchCountTotal": "0", "distinctTextureHashes": "3"}}})


@requires_pwsh
class UltraMagnusP3CounterTests(_SiteCase):
    def test_every_deciding_counter_is_read_exactly_or_refused_by_name(self) -> None:
        self.assert_sites(run_sites("p3", self.profiling))

    def test_normal_legs_and_a_normal_packet_are_accepted_as_before(self) -> None:
        rows = [live_payload(mode) for mode in LIVE_MODES] + [import_payload()]
        correct, raw_off, speed, packet = drive(self.profiling / P3, p3_body(self.profiling), rows)
        for got in (correct, raw_off, speed, packet):
            self.assertFalse(got["threw"], got)
            self.assertEqual(got["got"]["refusals"], [])
        self.assertEqual(correct["got"]["recorded"], {"gpu_texture_no_readback_frames": "3", "gpu_texture_readback_frames": "0", "activeProbeCount": "3",
                                                      "mismatchCountTotal": "0", "distinctTextureHashes": "3"})


@requires_pwsh
class SourceFrameOracleCounterTests(_SiteCase):
    def test_every_deciding_counter_is_read_exactly_or_refused_by_name(self) -> None:
        self.assert_sites(run_sites("oracle", self.profiling))

    def test_the_embedded_oracle_carries_its_reader_and_decides_the_same(self) -> None:
        # the emitted job has no gui-smoke-length-gate.ps1 beside it: the generator splices the reader, and the oracle must never need the file
        generator = script_text(self.profiling, "bachelor/playback-attr-3-cuda-job.ps1")
        splice = between(generator, "# COUNTER-EXACT-READ-1 >>>", "# COUNTER-EXACT-READ-1 <<<")
        self.assertIn("-ModulePath (Join-Path $PSScriptRoot '..\\gui-smoke-length-gate.ps1')", splice)
        self.assertEqual(re.findall(r"^    '([A-Za-z-]+)'", splice, re.M), ["Test-GuiSmokeIntegerLiteral", "Get-GuiSmokeExactCounter"])
        rows = oracle_rows()
        payload = [r.payload for r in rows]
        module = drive_oracle(self.profiling, payload)
        embedded = drive_oracle(self.profiling, payload, embedded=True)
        self.assertEqual(embedded, module)
        self.assert_sites(list(zip(rows, embedded)))
        windows_powershell = shutil.which("powershell")
        if windows_powershell:    # the job's text also has to read the same under Windows PowerShell 5.1
            self.assert_sites(list(zip(rows, drive_oracle(self.profiling, payload, embedded=True, shell=windows_powershell))))

    def test_an_unreadable_field_leaves_every_other_verdict_in_place(self) -> None:
        cases = (  # fields, wrapped, advanced, required, the failures' first words
            (dict(fps_override="0.4", wrapped=1, wrap_count=1), True, "480", "480", ["fps_override=0.4 "]),
            (dict(source_advanced="479.5", wrapped=1), True, "", "480", ["source_advanced=479.5 "]),
            (dict(required_source_frames="479.5", wrap_count=2), True, "480", "", ["required_source_frames=479.5 "]),
            (dict(wrapped="0.4", wrap_count=1), True, "480", "480", ["wrapped=0.4 "]),
            (dict(wrap_count="0.4", wrapped=0), False, "480", "480", ["wrap_count=0.4 "]),
            (dict(wrap_count="0.4", source_advanced=479), False, "479", "480", ["wrap_count=0.4 ", "the engine advanced source_advanced=479 "]),
            (dict(source_advanced="479.5", required_source_frames=479), False, "", "479", ["source_advanced=479.5 ", "required_source_frames=479 is under"]),
            (dict(source_advanced="1.5", required_source_frames="1.5"), False, "", "", ["required_source_frames=1.5 (not_an_integer) / source_advanced=1.5 "]))
        rows = [dict(line=oracle_line(**fields)) for fields, *_ in cases]
        for (fields, wrapped, advanced, required, failures), got in zip(cases, drive_oracle(self.profiling, rows)):
            with self.subTest(**fields):
                self.assertFalse(got["threw"], got)
                refusals = got["got"]["refusals"]
                self.assertEqual("wrapped / wrap_count: the timeline wrapped" in refusals, wrapped)
                self.assertEqual((got["got"]["advanced"], got["got"]["required"]), (advanced, required))
                named = [r for r in refusals if not r.startswith("wrapped / ")]
                self.assertEqual(len(named), len(failures), named)
                for text, start in zip(named, failures):
                    self.assertTrue(text.startswith("INVALID_SOURCE_FRAMES: " + start), text)

    def test_a_normal_summary_is_valid_and_keeps_its_counts(self) -> None:
        got = drive_oracle(self.profiling, [dict(line=oracle_line())])[0]
        self.assertEqual(got, {"threw": False, "got": {"refusals": [], "advanced": "480", "required": "480"}})


# ---- 5. the three line parsers -------------------------------------------------------------------------------------------------------

PARSED_TOKENS = ("0", "7", "-1", "+5", "007", "1.0", "1.5", "1e3", "-2.50", ".5", "5.", "1E+3", "0.0", "-0.0", "24.000", "23.976", "NaN", "Infinity", "-Infinity", "text",
                 "1,000", "0x10", "1kb", "n123", "9007199254740991", "9007199254740992", "9007199254740993", str(INT64_MAX), str(INT64_MIN),
                 "9223372036854775808", "-9223372036854775809", "+9223372036854775808", "99999999999999999999999999999999999999999", "9007199254740993.0",
                 "1e19", "0.99999999999999999999999", "2.00000000000000000000001", "-0.99999999999999999999999")
PARSER_BODY = (
    "function Invoke-Row($row) {\n"
    "    $value = (Convert-PlaybackLogLineToObject -Line $row.line).probe\n"
    "    [ordered]@{ type = $value.GetType().Name; text = $(if ($value -is [double]) { $value.ToString('R', [Globalization.CultureInfo]::InvariantCulture) } else { [string]$value }) }\n"
    "}\n")


def expected_token(token: str) -> tuple[str, object]:
    """What the parsers make of a token: an Int64 or a double exactly as before, except that an integer past Int64, and a fraction the double
    parser rounds to a whole number, keep their text."""
    if re.fullmatch(r"[+-]?[0-9]+", token):
        value = int(token)
        return ("Int64", value) if INT64_MIN <= value <= INT64_MAX else ("String", token)
    if token in ("NaN", "Infinity", "-Infinity"):
        return "Double", token
    if not NUMBER.fullmatch(token):
        return "String", token
    as_double = float(token)
    if as_double.is_integer() and abs(as_double) < 2 ** 53 and Fraction(token).denominator != 1:
        return "String", token
    return "Double", as_double


@requires_pwsh
class LineParserTests(unittest.TestCase):
    profiling = PROFILING

    def test_a_token_keeps_its_type_and_value_unless_a_double_would_lose_it(self) -> None:
        rows = [dict(line=log_line("playback_smoke.summary", {"probe": token})) for token in PARSED_TOKENS]
        for name in (COMPARE, CUDA, P3):
            for token, got in zip(PARSED_TOKENS, drive(self.profiling / name, PARSER_BODY, rows)):
                with self.subTest(script=name, token=token):
                    self.assertFalse(got["threw"], got)
                    kind, value = expected_token(token)
                    self.assertEqual(got["got"]["type"], kind)
                    if kind == "Double" and isinstance(value, float):
                        self.assertEqual(float(got["got"]["text"]), value)
                    else:
                        self.assertEqual(got["got"]["text"], str(value))


@requires_pwsh
class JsonNumberTextTests(unittest.TestCase):
    """Restore-GuiSmokeJsonNumberText changes a fraction the parser rounded to a whole number, and nothing else."""

    def test_only_a_rounded_fraction_takes_its_text_back(self) -> None:
        cases = (('{"a":1e-400,"b":[1.0,0.99999999999999999999999,{"c":2.5,"d":1e3}],"e":"1e-400"}', '{"a":"1e-400","b":[1.0,"0.99999999999999999999999",{"c":2.5,"d":1000.0}],"e":"1e-400"}'),
                 ('{"fps":23.976,"n":9007199254740993,"t":"0.99999999999999999999999","z":0.0}', '{"fps":23.976,"n":9007199254740993,"t":"0.99999999999999999999999","z":0.0}'),
                 ('[{"a":-1e-400}]', '{"a":"-1e-400"}'),
                 ('{"a":1e-400,"list":[],"o":{},"none":null,}', '{"a":"1e-400","list":[],"o":{},"none":null}'),
                 ('{"a":1e-400,"b":NaN}', "THROW"))
        body = ("function Invoke-Row($row) { $o = $row.text | ConvertFrom-Json; Restore-GuiSmokeJsonNumberText -Object $o -Text $row.text; "
                "ConvertTo-Json -InputObject $o -Depth 9 -Compress }\n")
        for (text, want), got in zip(cases, drive(PROFILING / COMPARE, body, [dict(text=text) for text, _ in cases])):
            with self.subTest(text=text):
                self.assertEqual("could not be verified" in got["got"] if want == "THROW" else json.loads(got["got"]) == json.loads(want), True, got)
                self.assertEqual(got["threw"], want == "THROW")


class OneReaderTests(unittest.TestCase):
    """The reader is reused, never forked."""

    def test_only_the_gate_defines_the_reader_and_each_script_loads_the_gate(self) -> None:
        definition = re.compile(r"(?im)^\s*function\s+(?:Get-GuiSmokeExactCounter|Test-GuiSmokeIntegerLiteral|Get-GuiSmokeCounter(?:Scalar|Field)|Restore-GuiSmokeJsonNumberText)\b")
        holders = [p.relative_to(PROFILING).as_posix() for p in sorted(PROFILING.rglob("*.ps*1")) if definition.search(p.read_text(encoding="utf-8", errors="replace"))]
        self.assertEqual(holders, ["gui-smoke-length-gate.ps1"])
        for name in (COMPARE, CUDA, P3):
            self.assertIn("\n. (Join-Path $PSScriptRoot 'gui-smoke-length-gate.ps1')\n", script_text(PROFILING, name), name)

    def test_the_staged_closure_carries_the_reader(self) -> None:
        manifest = between(script_text(PROFILING, MODULE), "$script:AttrCudaSmokeRunnerClosureManifest = ", "\n)")
        self.assertIn("'tools/profiling/gui-smoke-length-gate.ps1'", manifest)


if __name__ == "__main__":
    unittest.main()
