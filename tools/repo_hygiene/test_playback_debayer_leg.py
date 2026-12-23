"""VENUE-LEG-PLAYBACK-DEBAYER-ARG-1: a venue leg can select the playback debayer (CPU Bilinear or AMaZE) and its receipt proves which one ran.

generatorArgs.playbackDebayer ("bilinear" | "amaze") -> Invoke-VenueLeg -> generator -PlaybackDebayer -> the smoke runner's EXISTING -PlaybackDebayer -> the app's
--playback-debayer. FAIL CLOSED: the leg is INVALID (PLAYBACK_DEBAYER_NOT_HONOURED) unless the app's own run log says the debayer was forced, is the one asked for and
stayed in effect, and that no measured frame came from another route, a reduced reconstruction or a proxy. Every refusal has its own typed reason.

The log lines below have the shape of real venue logs (a CPU and a CUDA M16-1243 scale-1 leg). Keys and shapes only: no footage is read and no app is launched.
"""

from __future__ import annotations

import hashlib
import json
import subprocess
import tempfile
import unittest
from pathlib import Path

from tools.repo_hygiene.synthetic_mlv import FRAMES_30S_AT_23976, write_synthetic_mlv
from tools.repo_hygiene.test_dual_venue_evidence import (
    DEBAYER_LEGS,
    DV,
    FIXTURE_IDS,
    GENERATOR,
    MLV_EXT,
    ROOT,
    STUB_GENERATOR,
    EvidenceFactory,
    git,
    requires_windows_pwsh,
    run_pwsh_evidence_cases,
    run_pwsh_json,
    run_pwsh_many,
)

KEY = "playbackDebayer"
SHY = chr(0xAD)   # a soft hyphen: culture-aware comparisons ignore it, so "ama<SHY>ze" equals "amaze" under -ceq
BAD_VALUES = ("AMaZE", "Amaze", "AMAZE", "Bilinear", "BILINEAR", "", " ", " amaze", "amaze ", "amaze\n", f"ama{SHY}ze", "auto", "receipt", "amaze-cached",
              1, 0, True, False, None, ["amaze"], [], {"value": "amaze"})
SMOKE_ANCHOR = "-UsePersistedPlaybackSettings "


def policy(forced: str = "1", request: str = "amaze", effective: str = "amaze", prefix: str = "") -> str:
    return (f"{prefix}interaction_trace event=gui_smoke.playback_policy playback_debayer_forced={forced} playback_debayer_request={request}"
            f" playback_debayer_effective={effective} playback_processing_request=subset playback_processing_selected=subset gpu_preview_processing_request=auto"
            " gpu_bilinear_debayer_request=auto gpu_amaze_debayer_request=auto gpu_amaze_texture_present_environment=0 playback_policy_active=1"
            " drop_frame_forced=0 drop_frame=1 scopes_during_playback=hide")


def session_records(backend: str = "cpu", engine: str = "1", session: int = 3, cpu_reduced: str = "0", gpu_reduced: str = "0", reuse_reduced: str = "0",
                    prep_reduced: str = "0", cpu_frames: str | None = None, preview: str = "0", readback: str = "0", texture: str | None = None) -> dict[str, str]:
    """The measured session's own records, keyed by what each one proves."""
    cpu_frames = cpu_frames if cpu_frames is not None else ("900" if backend == "cpu" else "0")
    texture = texture if texture is not None else ("0" if backend == "cpu" else "900")
    return {
        "route": (f"playback_smoke.gpu_summary session={session} cpu_frames={cpu_frames} gpu_preview_frames={preview} gpu_recon_readback_frames={readback}"
                  f" gpu_texture_readback_frames=0 gpu_texture_no_readback_frames={texture}"),
        "cpu_recon": (f"playback_smoke.cpu_dualiso_recon_scale_summary session={session} reduced_recon_frames={cpu_reduced} full_recon_frames=900 recon_scale_last=1"
                      ' avg_fullres_fixes_ms=0.000 avg_downsample_ms=0.000 fallback_reason_last="debayered16 reduced recon: preview scale is not 2 or 4"'
                      " notch_frames=0 avg_notch_ms=0.000"),
        "gpu_recon": (f"playback_smoke.gpu_dualiso_recon_scale_summary session={session} reduced_recon_frames={gpu_reduced} full_recon_frames=0 recon_scale_last=0"
                      ' session_scale=1 session_reason="preview scale 1 (full resolution)" fallback_reason_last="" clip_dims_busy_refusals=0 retained_outstanding=1'),
        "prep": (f"playback_smoke.prep_summary session={session} frames=900 cpu_route_frames=900 avg_playback_prep_worker_build_ms=39.265 fused8_frames=900"
                 f" reduced_frames={prep_reduced} playback_prep_reduced_factor=1 playback_prep_reduced_refusal_reason=scale_1"),
        "reuse": (f"playback_smoke.debayered16_recon_reuse_summary session={session} scope=presented_frames debayered16_recon_consumed_frames=900"
                  f' debayered16_own_recon_frames=0 debayered16_fallback_reason_last="" reduced_consumed_frames={reuse_reduced} honour_scale_refusal_last=unset'),
        "engine": (f"playback_smoke.debayer_detail_summary session={session} frames=900 avg_debayered_frame_ms=1.528 debayer_engine_mode_last={engine}"
                   " debayer_basic_u16_avx2_available_frames=900 debayer_basic_u16_avx2_used_frames=900"),
    }


def spec_for(value: object, backend: str = "cpu", scale: int = 1, **args: object) -> dict:
    return {"backends": [backend], "scaleFactor": scale, "generatorArgs": {KEY: value, **args}}


def run_log(policy_lines: list[str], records: dict[str, str], scale_active: str = "1", extra: list[str] | None = None) -> str:
    return "\n".join([*policy_lines, "playback_smoke.measured_session id=3", *records.values(), *(extra or []),
                      f"playback_smoke.summary session=3 reason=play-stop presented_frames=900 scale_request_last=1 scale_active_last={scale_active}"]) + "\n"


class PlaybackDebayerLegSpecTests(unittest.TestCase):
    """The schema, the six comparison legs and the runner's argument mapping."""

    def setUp(self) -> None:
        try:
            import jsonschema
        except ImportError:
            self.skipTest("jsonschema is required")
        self.jsonschema = jsonschema
        self.schema = json.loads((DV / "leg-spec.schema.json").read_text(encoding="utf-8"))
        self.leg = json.loads((DV / "legs" / "m16-1243-pace-cinematic-fullscreen-s1.json").read_text(encoding="utf-8"))

    def spec(self, value: object, backends: list[str], **over: object) -> dict:
        criteria = {role: {b: self.leg["criteria"][role][b] for b in backends} for role in self.leg["criteria"]}
        return dict(self.leg, backends=backends, criteria=criteria, generatorArgs=dict(self.leg["generatorArgs"], **{KEY: value}), **over)

    def test_the_schema_takes_exactly_the_two_values(self) -> None:
        for value, backends in (("bilinear", ["cpu"]), ("amaze", ["cpu"]), ("amaze", ["cuda"]), ("amaze", ["cuda", "cpu"])):
            with self.subTest(value=value, backends=backends):
                self.jsonschema.validate(self.spec(value, backends), self.schema)
        for value in BAD_VALUES:
            with self.subTest(refused=repr(value)):
                with self.assertRaises(self.jsonschema.ValidationError):
                    self.jsonschema.validate(self.spec(value, ["cpu"]), self.schema)

    def test_the_schema_refuses_cuda_bilinear_and_a_reduced_scale(self) -> None:
        for name, bad in (("cuda", self.spec("bilinear", ["cuda"])), ("cuda and cpu", self.spec("bilinear", ["cuda", "cpu"])),
                          ("scale 2", self.spec("amaze", ["cpu"], scaleFactor=2)), ("scale 4", self.spec("bilinear", ["cpu"], scaleFactor=4))):
            with self.subTest(refused=name):
                with self.assertRaises(self.jsonschema.ValidationError):
                    self.jsonschema.validate(bad, self.schema)

    def test_the_six_comparison_legs_differ_only_in_what_is_compared(self) -> None:
        """Three arms, each paced and unpaced: M16-1243, fullscreen, scale 1, Look Assist ON, the same 25 s window. Each leg is its committed template except legId,
        card, playSeconds, backends (with that backend's criteria) and the key, so an arm differs from the next one only in the backend and the debayer."""
        self.assertEqual(len(DEBAYER_LEGS), 6)
        arms = set()
        for rel, source_rel in DEBAYER_LEGS.items():
            with self.subTest(leg=rel):
                leg = json.loads((DV / rel).read_text(encoding="utf-8"))
                source = json.loads((DV / source_rel).read_text(encoding="utf-8"))
                self.jsonschema.validate(leg, self.schema)
                self.assertEqual(leg["legId"], Path(rel).stem)
                backend = leg["backends"][0]
                value = leg["generatorArgs"][KEY]
                pace = "unpaced" if leg["generatorArgs"].get("unpaced") else "paced"
                self.assertEqual(leg["legId"], f"m16-1243-debayer-{backend}-{value}-{pace}-fullscreen-s1")
                arms.add((backend, value, pace))
                self.assertEqual((leg["clipId"], leg["displayMode"], leg["scaleFactor"], leg["playSeconds"], leg["legType"]), ("M16-1243", "fullscreen", 1, 25, "speed"))
                self.assertIs(leg["generatorArgs"]["forceLookAssist"], True)
                self.assertNotIn(KEY, source["generatorArgs"])
                source.update(legId=leg["legId"], card="VENUE-LEG-PLAYBACK-DEBAYER-ARG-1", playSeconds=25, backends=[backend],
                              generatorArgs=dict(source["generatorArgs"], **{KEY: value}),
                              criteria={role: {backend: source["criteria"][role][backend]} for role in source["criteria"]})
                self.assertEqual(leg, source)
        self.assertEqual(arms, {(b, v, p) for b, v in (("cpu", "bilinear"), ("cpu", "amaze"), ("cuda", "amaze")) for p in ("paced", "unpaced")})

    def test_no_other_leg_names_the_key_and_no_leg_set_gained_one(self) -> None:
        for path in sorted((DV / "legs").glob("*.json")):
            if "legs/" + path.name not in DEBAYER_LEGS:
                with self.subTest(leg=path.name):
                    self.assertNotIn(KEY, json.loads(path.read_text(encoding="utf-8")).get("generatorArgs") or {})
        for path in sorted((DV / "legsets").glob("*.json")):
            self.assertNotIn("m16-1243-debayer-", path.read_text(encoding="utf-8"), path.name)

    def test_the_smoke_runner_already_takes_both_values(self) -> None:
        smoke = (ROOT / "tools" / "profiling" / "run-release-gui-smoke.ps1").read_text(encoding="utf-8")
        self.assertRegex(smoke, r'\[ValidateSet\("[^)]*"\)\]\s+\[string\]\$PlaybackDebayer')
        self.assertIn('"--playback-debayer=$PlaybackDebayer"', smoke)


@requires_windows_pwsh
class PlaybackDebayerSpecRefusalTests(unittest.TestCase):
    """Get-DvLegSpecShapeRefusal: a bad value, an unsupported pair or a reduced scale is refused before a job is generated, for the leg and every batch preflight."""

    def refusals(self, specs: list[dict]) -> list[str | None]:
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "specs.json"
            path.write_text(json.dumps(specs), encoding="utf-8")
            proc, out = run_pwsh_json("$specs = Get-Content -Raw -LiteralPath $env:DVE_SPECS -Encoding utf8 | ConvertFrom-Json -NoEnumerate\n"
                                      "ConvertTo-Json -InputObject @($specs | ForEach-Object { [ordered]@{ r = (Get-DvLegSpecShapeRefusal -Spec $_) } }) -Compress",
                                      DVE_SPECS=str(path))
        self.assertIsNotNone(out, proc.stdout + proc.stderr)
        return [row["r"] for row in out]

    @staticmethod
    def full(value: object, backends: object = ("cpu",), scale: object = 1) -> dict:
        return {"schema": "mlv-app/dual-venue-leg/v1", "legId": "unit", "legType": "speed", "backends": list(backends) if isinstance(backends, tuple) else backends,
                "scaleFactor": scale, "generatorArgs": {KEY: value}}

    def test_every_bad_value_is_refused_by_name_and_both_good_ones_pass(self) -> None:
        got = self.refusals([self.full(v) for v in BAD_VALUES])
        for value, refusal in zip(BAD_VALUES, got):
            with self.subTest(value=repr(value)):
                self.assertIsNotNone(refusal)
                self.assertIn('generatorArgs.playbackDebayer must be "bilinear" or "amaze"', refusal)
        self.assertEqual(self.refusals([self.full("bilinear"), self.full("amaze"), self.full("amaze", ("cuda",)), self.full("amaze", ("cuda", "cpu"))]), [None] * 4)
        absent = self.full("amaze")
        del absent["generatorArgs"][KEY]
        self.assertEqual(self.refusals([absent]), [None], "absent stays 'not asked for'")

    def test_bilinear_is_refused_by_name_on_anything_but_cpu(self) -> None:
        cases = [("cuda",), ("cuda", "cpu"), ("cpu", "cuda"), ("CUDA",), ("gl",), (), "cuda", None]
        for backends, refusal in zip(cases, self.refusals([self.full("bilinear", b) for b in cases])):
            with self.subTest(backends=backends):
                self.assertIsNotNone(refusal)
                self.assertIn("PLAYBACK_DEBAYER_BACKEND_UNSUPPORTED", refusal)

    def test_a_scale_that_renders_reduced_is_refused(self) -> None:
        cases = [2, 4, 8, "1", 1.5, None]
        for scale, refusal in zip(cases, self.refusals([self.full("amaze", scale=s) for s in cases])):
            with self.subTest(scale=scale):
                self.assertIsNotNone(refusal)
                self.assertIn("generatorArgs.playbackDebayer needs scaleFactor 1", refusal)

    def test_the_batch_preflight_refuses_the_same_spec_before_a_lease(self) -> None:
        for value, code in (("AMaZE", "LEG_SPEC_INVALID"), ("amaze", "")):
            with self.subTest(value=value), tempfile.TemporaryDirectory() as tmp:
                path = Path(tmp) / "spec.json"
                spec = dict(self.full(value), card="unit", playSeconds=25, clipId="M16-1243")
                path.write_text(json.dumps(spec), encoding="utf-8")
                proc, out = run_pwsh_json(f"Import-Module '{DV / 'VenueLegSpecPreflight.psm1'}' -DisableNameChecking\n"
                                          "Get-VenueLegSpecRefusal -Bytes ([IO.File]::ReadAllBytes($env:DVE_SPEC)) -Path 'unit.json' -Backend cpu -PlannedLegType playback"
                                          " | Select-Object code, reason | ConvertTo-Json -Compress", DVE_SPEC=str(path))
                self.assertIsNotNone(out, proc.stdout + proc.stderr)
                self.assertEqual(out["code"], code, out)


@requires_windows_pwsh
class PlaybackDebayerGeneratorTests(unittest.TestCase):
    """The generator adds exactly `-PlaybackDebayer <value> ` to the one smoke command; without it (or empty) the job is the same job, byte for byte."""

    CPU = ["-Backend", "cpu", "-ScaleFactor", "1"]
    CUDA = ["-Backend", "cuda", "-ScaleFactor", "1"]
    UNPACED = ["-Unpaced", "-SwapInterval", "0"]
    GOOD = {"cpu": (CPU, None), "cpu-empty": (CPU, ""), "cpu-bilinear": (CPU, "bilinear"), "cpu-amaze": (CPU, "amaze"), "cuda": (CUDA, None), "cuda-amaze": (CUDA, "amaze"),
            "cpu-unpaced": ([*CPU, *UNPACED], None), "cpu-unpaced-bilinear": ([*CPU, *UNPACED], "bilinear"), "cpu-unpaced-amaze": ([*CPU, *UNPACED], "amaze"),
            "cuda-unpaced": ([*CUDA, *UNPACED], None), "cuda-unpaced-amaze": ([*CUDA, *UNPACED], "amaze")}
    BAD = {"case": (CPU, "AMaZE"), "case-2": (CPU, "Bilinear"), "auto": (CPU, "auto"), "soft-hyphen": (CPU, f"ama{SHY}ze"), "cuda-bilinear": (CUDA, "bilinear")}

    @classmethod
    def setUpClass(cls) -> None:
        cls._tmp = tempfile.TemporaryDirectory(prefix="debayer-gen-")
        cls.tmp = Path(cls._tmp.name)
        head = git("rev-parse", "HEAD")
        repo = cls.tmp / "repo"
        subprocess.run(["git", "clone", "-q", "--shared", "--no-checkout", str(ROOT), str(repo)], check=True)
        subprocess.run(["git", "-C", str(repo), "sparse-checkout", "set", "--cone", "tools", "tests/fixtures/clips"], check=True)
        subprocess.run(["git", "-C", str(repo), "checkout", "-q", head], check=True)
        for stem in FIXTURE_IDS:
            write_synthetic_mlv(repo / "tests" / "fixtures" / "clips" / (stem + MLV_EXT), FRAMES_30S_AT_23976)
        cls.out, commands, keys = {}, [], []
        for key, (shape, value) in {**cls.GOOD, **cls.BAD}.items():
            cls.out[key] = cls.tmp / f"{key}.job.ps1"
            keys.append(key)
            commands.append(["-File", str(GENERATOR), "-SourceCommit", head, "-BuildManifestSha256", "ab" * 32, "-ClipId", FIXTURE_IDS[0], "-FixtureSha256", "cd" * 32,
                             "-RepoRoot", str(repo), "-OutFile", str(cls.out[key]), *shape, *([] if value is None else ["-PlaybackDebayer", value])])
        cls.proc = dict(zip(keys, run_pwsh_many(commands)))

    @classmethod
    def tearDownClass(cls) -> None:
        cls._tmp.cleanup()

    def job(self, key: str) -> str:
        proc = self.proc[key]
        self.assertEqual(proc.returncode, 0, f"{key}: {proc.stdout[-2000:]}{proc.stderr[-2000:]}")
        return self.out[key].read_bytes().decode("utf-8")

    def test_each_value_reaches_the_one_smoke_command_and_changes_nothing_else(self) -> None:
        for key, (_shape, value) in self.GOOD.items():
            if not value:
                continue
            with self.subTest(job=key):
                text, plain = self.job(key), self.job(key.rsplit("-", 1)[0])
                self.assertEqual(text.count("-PlaybackDebayer"), 1)
                line = next(l for l in text.splitlines() if "-PlaybackDebayer" in l)
                self.assertRegex(line, r'^\s*\$cmd = "& ')
                self.assertIn(f"{SMOKE_ANCHOR}-PlaybackDebayer {value} ", line)
                self.assertEqual("-DropFrameMode off" in line, "unpaced" in key, "an unpaced job turns drop-frame off, a paced one does not")
                self.assertEqual(text.replace(f"-PlaybackDebayer {value} ", ""), plain, "the switch is the only difference")

    def test_an_absent_or_empty_value_is_the_same_job_byte_for_byte(self) -> None:
        self.assertEqual(self.job("cpu-empty"), self.job("cpu"))
        for key in ("cpu", "cuda", "cpu-unpaced", "cuda-unpaced"):
            self.assertNotIn("PlaybackDebayer", self.job(key), key)

    def test_a_bad_value_or_pair_writes_no_job(self) -> None:
        for key in self.BAD:
            with self.subTest(refused=key):
                self.assertNotEqual(self.proc[key].returncode, 0)
                self.assertFalse(self.out[key].exists())
                self.assertIn("PlaybackDebayer", self.proc[key].stdout + self.proc[key].stderr)
        self.assertIn("DUAL_VENUE_PLAYBACK_DEBAYER_BACKEND_UNSUPPORTED", self.proc["cuda-bilinear"].stdout + self.proc["cuda-bilinear"].stderr)


def cases() -> dict[str, tuple[dict, str, str | None]]:
    """name -> (spec, run log, the typed reason; None = honoured). Shared by the pure reader, the runner and the validator tests."""
    ok, cpu, cuda = [policy()], session_records(), session_records("cuda")
    bil = [policy(request="bilinear", effective="bilinear")]
    amaze = spec_for("amaze")
    out: dict[str, tuple[dict, str, str | None]] = {
        "cpu amaze": (amaze, run_log(ok, cpu), None),
        "cpu bilinear": (spec_for("bilinear"), run_log(bil, session_records(engine="0")), None),
        "cuda amaze": (spec_for("amaze", "cuda"), run_log(ok, cuda), None),
        "log prefix and location": (amaze, run_log([policy(prefix="[2026-12-10T13:43:46.772Z] [INFO] [0x27ed8] ") + " (C:/build (x)/MainWindow.cpp:11694)"], cpu), None),
        "another session is not read": (amaze, run_log(ok, cpu, extra=list(session_records(session=4, engine="0", cpu_reduced="9", cpu_frames="0").values())), None),
        "policy line missing": (amaze, run_log([], cpu), "PLAYBACK_DEBAYER_POLICY_LINE_MISSING"),
        "no log": (amaze, "", "PLAYBACK_DEBAYER_POLICY_LINE_MISSING"),
        "policy line twice": (amaze, run_log([policy(), policy()], cpu), "PLAYBACK_DEBAYER_POLICY_LINE_UNREADABLE"),
        "conflicting policy lines": (amaze, run_log([policy(effective="bilinear"), policy()], cpu), "PLAYBACK_DEBAYER_POLICY_LINE_UNREADABLE"),
        "policy field missing": (amaze, run_log([policy().replace(" playback_debayer_effective=amaze", "")], cpu), "PLAYBACK_DEBAYER_POLICY_LINE_UNREADABLE"),
        "policy field twice": (amaze, run_log([policy() + " playback_debayer_effective=bilinear"], cpu), "PLAYBACK_DEBAYER_POLICY_LINE_UNREADABLE"),
        "policy field twice, other case": (amaze, run_log([policy() + " Playback_Debayer_Forced=0"], cpu), "PLAYBACK_DEBAYER_POLICY_LINE_UNREADABLE"),
        "policy line cut short": (amaze, run_log([policy().split(" playback_processing_request", 1)[0]], cpu), "PLAYBACK_DEBAYER_POLICY_LINE_UNREADABLE"),
        "policy text inside another record": (amaze, run_log(["run_metadata note " + policy()], cpu), "PLAYBACK_DEBAYER_POLICY_LINE_UNREADABLE"),
        "not forced": (amaze, run_log([policy(forced="0")], cpu), "PLAYBACK_DEBAYER_NOT_FORCED"),
        "forced is not a bit": (amaze, run_log([policy(forced="2")], cpu), "PLAYBACK_DEBAYER_POLICY_LINE_UNREADABLE"),
        "another request": (amaze, run_log([policy(request="auto")], cpu), "PLAYBACK_DEBAYER_REQUEST_MISMATCH"),
        "another effective": (amaze, run_log([policy(effective="bilinear")], cpu), "PLAYBACK_DEBAYER_EFFECTIVE_MISMATCH"),
        "effective is the cached variant": (amaze, run_log([policy(effective="amaze-cached")], cpu), "PLAYBACK_DEBAYER_EFFECTIVE_MISMATCH"),
        "effective is the receipt's": (spec_for("bilinear"), run_log([policy(request="bilinear", effective="receipt")], session_records(engine="0")),
                                       "PLAYBACK_DEBAYER_EFFECTIVE_MISMATCH"),
        "no measured session": (amaze, "\n".join([*ok, *cpu.values()]) + "\n", "PLAYBACK_DEBAYER_EVIDENCE_UNREADABLE"),
        "the engine switched": (amaze, run_log(ok, session_records(engine="0")), "PLAYBACK_DEBAYER_ENGINE_MISMATCH"),
        "the engine switched, bilinear": (spec_for("bilinear"), run_log(bil, session_records(engine="1")), "PLAYBACK_DEBAYER_ENGINE_MISMATCH"),
        "the engine was never reported": (amaze, run_log(ok, session_records(engine="-1")), "PLAYBACK_DEBAYER_ENGINE_MISMATCH"),
        "cpu reduced recon": (amaze, run_log(ok, session_records(cpu_reduced="1")), "PLAYBACK_DEBAYER_REDUCED_RECON"),
        "gpu reduced recon": (spec_for("amaze", "cuda"), run_log(ok, session_records("cuda", gpu_reduced="900")), "PLAYBACK_DEBAYER_REDUCED_RECON"),
        "reduced recon consumed": (amaze, run_log(ok, session_records(reuse_reduced="899")), "PLAYBACK_DEBAYER_REDUCED_RECON"),
        "prep proxy": (amaze, run_log(ok, session_records(prep_reduced="1")), "PLAYBACK_DEBAYER_PROXY"),
        "rendered at half scale": (amaze, run_log(ok, cpu, scale_active="2"), "PLAYBACK_DEBAYER_PROXY"),
        "cuda leg fell back to the cpu": (spec_for("amaze", "cuda"), run_log(ok, session_records("cuda", cpu_frames="1")), "PLAYBACK_DEBAYER_ROUTE_MISMATCH"),
        "cuda leg on the preview route": (spec_for("amaze", "cuda"), run_log(ok, session_records("cuda", preview="1")), "PLAYBACK_DEBAYER_ROUTE_MISMATCH"),
        "cuda leg read back for a cpu debayer": (spec_for("amaze", "cuda"), run_log(ok, session_records("cuda", readback="1")), "PLAYBACK_DEBAYER_ROUTE_MISMATCH"),
        "cuda leg with no gpu frame": (spec_for("amaze", "cuda"), run_log(ok, session_records("cuda", texture="0")), "PLAYBACK_DEBAYER_ROUTE_MISMATCH"),
        "cpu leg with a gpu frame": (amaze, run_log(ok, session_records(texture="1")), "PLAYBACK_DEBAYER_ROUTE_MISMATCH"),
        "cpu leg with no cpu frame": (amaze, run_log(ok, session_records(cpu_frames="0")), "PLAYBACK_DEBAYER_ROUTE_MISMATCH"),
        "cuda bilinear": (spec_for("bilinear", "cuda"), run_log(bil, session_records("cuda", engine="0")), "PLAYBACK_DEBAYER_BACKEND_UNSUPPORTED"),
        "a value the spec may not name": (spec_for("AMaZE"), run_log(ok, cpu), "PLAYBACK_DEBAYER_SPEC_INVALID"),
        "a null value": (spec_for(None), run_log(ok, cpu), "PLAYBACK_DEBAYER_SPEC_INVALID"),
        "a list holding a good value": (spec_for(["amaze"]), run_log(ok, cpu), "PLAYBACK_DEBAYER_SPEC_INVALID"),
    }
    for name in cpu:   # each record absent, doubled, or with its number unreadable
        without = {k: v for k, v in cpu.items() if k != name}
        out[f"{name} record missing"] = (amaze, run_log(ok, without), "PLAYBACK_DEBAYER_EVIDENCE_UNREADABLE")
        out[f"{name} record of another session only"] = (amaze, run_log(ok, {**without, name: session_records(session=4)[name]}), "PLAYBACK_DEBAYER_EVIDENCE_UNREADABLE")
        out[f"{name} record twice"] = (amaze, run_log(ok, cpu, extra=[cpu[name].replace("=0", "=7", 1)]), "PLAYBACK_DEBAYER_EVIDENCE_UNREADABLE")
    out["engine field missing"] = (amaze, run_log(ok, {**cpu, "engine": cpu["engine"].replace(" debayer_engine_mode_last=1", "")}), "PLAYBACK_DEBAYER_EVIDENCE_UNREADABLE")
    out["engine field twice"] = (amaze, run_log(ok, {**cpu, "engine": cpu["engine"] + " debayer_engine_mode_last=0"}), "PLAYBACK_DEBAYER_EVIDENCE_UNREADABLE")
    out["route count is no number"] = (amaze, run_log(ok, session_records(cpu_frames="na")), "PLAYBACK_DEBAYER_EVIDENCE_UNREADABLE")
    out["a negative count hides a positive one"] = (amaze, run_log(ok, session_records(preview="1", readback="-1")), "PLAYBACK_DEBAYER_EVIDENCE_UNREADABLE")
    out["prep count is no number"] = (amaze, run_log(ok, session_records(prep_reduced="na")), "PLAYBACK_DEBAYER_EVIDENCE_UNREADABLE")
    out["scale is not reported"] = (amaze, run_log(ok, cpu).replace(" scale_active_last=1", ""), "PLAYBACK_DEBAYER_EVIDENCE_UNREADABLE")
    return out


@requires_windows_pwsh
class PlaybackDebayerEvidenceTests(unittest.TestCase):
    """Get-DvPlaybackDebayerEvidence, pure."""

    def test_every_case_gives_its_own_typed_answer(self) -> None:
        table = cases()
        proc, out = run_pwsh_evidence_cases("Get-DvPlaybackDebayerEvidence -Backend ([string]$_.spec.backends[0])", [(spec, log) for spec, log, _ in table.values()])
        self.assertIsNotNone(out, proc.stdout + proc.stderr)
        self.assertEqual(len(out), len(table))
        for (name, (spec, _log, reason)), v in zip(table.items(), out):
            with self.subTest(case=name):
                self.assertIs(v["named"], True)
                self.assertEqual((v["verdict"], v["blocks"], v["reasonCode"]), ("HONOURED", False, None) if reason is None else ("NOT_HONOURED", True, reason), v)
                if reason is None:
                    self.assertEqual((v["requested"], v["forced"], v["effective"]), (spec["generatorArgs"][KEY], 1, spec["generatorArgs"][KEY]))
                else:
                    self.assertTrue(v["reason"].startswith(reason + ": "), v)

    def test_the_block_reports_what_the_log_said(self) -> None:
        table = cases()
        names = ["not forced", "another effective", "the engine switched", "cpu reduced recon"]
        proc, out = run_pwsh_evidence_cases("Get-DvPlaybackDebayerEvidence -Backend cpu", [table[n][:2] for n in names])
        self.assertIsNotNone(out, proc.stdout + proc.stderr)
        self.assertEqual([(v["forced"], v["effective"], v["engineMode"], v["reducedFrames"]) for v in out],
                         [(0, "amaze", None, None), (1, "bilinear", None, None), (1, "amaze", 0, 0), (1, "amaze", None, 1)])

    def test_a_leg_without_the_key_never_blocks(self) -> None:
        for spec in ({}, {"generatorArgs": {"unpaced": True}}):
            proc, out = run_pwsh_evidence_cases("Get-DvPlaybackDebayerEvidence -Backend cpu", [(spec, ""), (spec, run_log([policy(forced="0", effective="bilinear")], {}))])
            self.assertIsNotNone(out, proc.stdout + proc.stderr)
            for v in out:
                self.assertEqual((v["named"], v["verdict"], v["blocks"]), (False, "NOT_REQUESTED", False), v)


# what each refusal needs to be seen end to end in a receipt: one case per typed reason (a spec the leg refuses up front has no receipt)
RECEIPT_CASES = ("policy line missing", "policy line twice", "not forced", "another request", "another effective", "engine record missing", "cpu leg with a gpu frame",
                 "cpu reduced recon", "prep proxy", "the engine switched")
FULL_SCALE = {"scale_request_last": 1, "scale_active_last": 1}
CPU_SUMMARY = {"gpuFramesTotal": 0, "cpuFrames": 900, "backend": "cpu"}
UNPACED_LINE = "playback_smoke.pace_unpaced session=3 active=1 drop_frame=0 run_nonce=n1"


def log_lines(log: str) -> list[str]:
    """A case's records without the session marker and summary the harness writes itself."""
    return [l for l in log.splitlines() if l and not l.startswith(("playback_smoke.measured_session", "playback_smoke.summary "))]


@requires_windows_pwsh
class PlaybackDebayerRunnerTests(EvidenceFactory, unittest.TestCase):
    """Invoke-VenueLeg end to end against a stub generator and a stub um-run (offline test mode: no venue is reached)."""

    def setUp(self) -> None:
        self.make_harness()
        self.gen.write_text(STUB_GENERATOR.replace("param(", "param($PlaybackDebayer,[switch]$Unpaced,$SwapInterval,", 1), encoding="utf-8")

    def leg(self, value: object, lines: list[str], backend: str = "cpu", **args: object) -> tuple[subprocess.CompletedProcess, dict | None, list[str]]:
        self.write_artifacts(extra_log_lines=lines, line=FULL_SCALE, summary=dict(CPU_SUMMARY) if backend == "cpu" else None)
        path = self.write_spec(scale=1, generator_args={**({} if value is None else {KEY: value}), **args})
        spec = json.loads(path.read_text(encoding="utf-8"))
        spec["backends"] = [backend]
        path.write_text(json.dumps(spec), encoding="utf-8")
        return self.run_leg("ultra-magnus", path)

    def test_each_supported_pair_reaches_the_generator_and_passes_paced_and_unpaced(self) -> None:
        for backend, value in (("cpu", "bilinear"), ("cpu", "amaze"), ("cuda", "amaze")):
            log = cases()[f"{backend} {value}"][1]
            for args, extra in (({}, []), ({"unpaced": True, "swapInterval": 0}, [UNPACED_LINE])):
                with self.subTest(backend=backend, value=value, unpaced=bool(args)):
                    _, receipt, _ = self.leg(value, [*log_lines(log), *extra], backend, **args)
                    self.assertIn(f"PlaybackDebayer={value}", self.generator_calls()[-1].split(";"))
                    self.assertEqual(receipt["outcome"], "PASS", receipt["outcomeDetail"])
                    self.assertEqual(receipt["playbackDebayer"], {"requested": value, "forced": 1, "effective": value, "engineMode": int(value == "amaze"),
                                                                  "reducedFrames": 0, "verdict": "HONOURED", "reasonCode": None})

    def test_each_mismatch_is_invalid_with_its_typed_reason(self) -> None:
        table = cases()
        for name in RECEIPT_CASES:
            _spec, log, reason = table[name]
            with self.subTest(case=name):
                _, receipt, _ = self.leg("amaze", log_lines(log))
                self.assertEqual(receipt["outcome"], "INVALID", receipt["outcomeDetail"])
                self.assertIn(f"PLAYBACK_DEBAYER_NOT_HONOURED: {reason}: ", receipt["outcomeDetail"])
                self.assertEqual((receipt["playbackDebayer"]["verdict"], receipt["playbackDebayer"]["reasonCode"]), ("NOT_HONOURED", reason))

    def test_a_bad_value_or_pair_generates_and_submits_nothing(self) -> None:
        for value, backend, needle in (("AMaZE", "cpu", 'must be "bilinear" or "amaze"'), ("", "cpu", 'must be "bilinear" or "amaze"'), (1, "cpu", 'must be "bilinear" or "amaze"'),
                                       ("bilinear", "cuda", "PLAYBACK_DEBAYER_BACKEND_UNSUPPORTED")):
            with self.subTest(value=value, backend=backend):
                proc, receipt, submitted = self.leg(value, [], backend)
                self.assertNotEqual(proc.returncode, 0)
                self.assertIn("DVE_LEG_SPEC_INVALID", proc.stdout + proc.stderr)
                self.assertIn(needle, " ".join((proc.stdout + proc.stderr).replace("|", " ").split()))
                self.assertIsNone(receipt)
                self.assertEqual((self.generator_calls(), submitted), ([], []))

    def test_a_leg_without_the_key_asks_for_nothing_and_carries_no_block(self) -> None:
        _, receipt, _ = self.leg(None, [])
        self.assertNotIn("PlaybackDebayer", self.generator_calls()[-1])
        self.assertEqual(receipt["outcome"], "PASS", receipt["outcomeDetail"])
        self.assertNotIn("playbackDebayer", receipt)


@requires_windows_pwsh
class PlaybackDebayerReceiptTests(EvidenceFactory, unittest.TestCase):
    """Test-DvReceiptValid re-derives the block from the hashed run log and the committed spec, so a receipt cannot claim a debayer its log does not show."""

    BLOCK = {"requested": "amaze", "forced": 1, "effective": "amaze", "engineMode": 1, "reducedFrames": 0, "verdict": "HONOURED", "reasonCode": None}

    def setUp(self) -> None:
        self.make_harness()

    def production(self, value: str | None, log: str, block: dict | None):
        path = self.write_spec(scale=1, generator_args=None if value is None else {KEY: value})
        spec = json.loads(path.read_text(encoding="utf-8"))
        spec["backends"] = ["cpu"]
        path.write_text(json.dumps(spec), encoding="utf-8")
        repo = self.prod_repo(spec=path)
        name = "pd-" + hashlib.sha1(json.dumps([value, log, block]).encode()).hexdigest()[:8]
        ev = self.evidence(name, backend="cpu", extra_log_lines=log_lines(log), line=FULL_SCALE)
        receipt = self.receipt_for(repo, ev, backend="cpu")
        if block is not None:
            receipt["playbackDebayer"] = dict(block)
        return repo, receipt

    def test_a_receipt_that_re_derives_is_advisory(self) -> None:
        repo, receipt = self.production("amaze", cases()["cpu amaze"][1], self.BLOCK)
        self.assertAdvisory(receipt, repo)

    def test_a_pass_whose_log_shows_a_mismatch_is_invalid(self) -> None:
        for name in ("not forced", "another effective", "cpu reduced recon", "the engine switched"):
            with self.subTest(case=name):
                _spec, log, reason = cases()[name]
                repo, receipt = self.production("amaze", log, self.BLOCK)
                self.assertNotValid(receipt, repo, f"PLAYBACK_DEBAYER_NOT_HONOURED: {reason}: ", status="INVALID")

    def test_a_block_that_misstates_the_log_is_invalid(self) -> None:
        log = cases()["cpu amaze"][1]
        for field, lie in (("requested", "bilinear"), ("forced", 0), ("effective", "bilinear"), ("engineMode", 0), ("reducedFrames", 5), ("verdict", "NOT_HONOURED"),
                           ("reasonCode", "PLAYBACK_DEBAYER_PROXY")):
            with self.subTest(field=field):
                repo, receipt = self.production("amaze", log, dict(self.BLOCK, **{field: lie}))
                self.assertNotValid(receipt, repo, f"PLAYBACK_DEBAYER_NOT_FROM_EVIDENCE: playbackDebayer.{field}", status="INVALID")

    def test_a_missing_block_is_incomplete_and_an_uninvited_one_is_invalid(self) -> None:
        log = cases()["cpu amaze"][1]
        repo, receipt = self.production("amaze", log, None)
        self.assertNotValid(receipt, repo, "the receipt carries no playbackDebayer block", status="INCOMPLETE")
        repo, receipt = self.production(None, "", None)
        self.assertAdvisory(receipt, repo)
        repo, receipt = self.production(None, log, self.BLOCK)
        self.assertNotValid(receipt, repo, "PLAYBACK_DEBAYER_NOT_FROM_EVIDENCE", status="INVALID")


if __name__ == "__main__":
    unittest.main()
