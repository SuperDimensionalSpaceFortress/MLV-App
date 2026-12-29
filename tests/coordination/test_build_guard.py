"""BUILD-GUARD-1: tools/coordination/build-guard.ps1 and the pin that local launchers route through it.

On 2026-10-12 four MinGW builds overlapped on the hub VM and three died with cc1plus out-of-memory;
every serial retry at -j2/-j3 passed. The guard is exercised through its injected probes (a memory
sample file and a process-table file), so no real build, no real memory pressure and no compiler is
needed. The last class is the hygiene pin: CLAUDE.md and the routed launchers must not default to -j8.
"""

import hashlib
import json
import math
import os
import re
import shutil
import subprocess
import sys
import threading
import time
from pathlib import Path

import pytest


REPO_ROOT = Path(__file__).resolve().parents[2]
GUARD = REPO_ROOT / "tools" / "coordination" / "build-guard.ps1"
CLAUDE_MD = REPO_ROOT / "CLAUDE.md"
BUILD_RELEASE = REPO_ROOT / "tools" / "build-release.ps1"
STAGE_PROBE = REPO_ROOT / "tools" / "profiling" / "qscreen-probe" / "stage-probe-and-job.ps1"
ATTR3_ASSEMBLE = REPO_ROOT / "tools" / "profiling" / "bachelor" / "playback-attr-3-cuda-assemble.ps1"
ROUTED_LAUNCHERS = (BUILD_RELEASE, STAGE_PROBE, ATTR3_ASSEMBLE)
STAGE_CHAIN = REPO_ROOT / "tools" / "profiling" / "dual-venue" / "Invoke-VenueStageChain.ps1"

PWSH = shutil.which("pwsh.exe") or shutil.which("pwsh")

# MLV-VM-HEAVY-SLOT-ADOPT-1: no test reaches the live machine heavy slot. By default the shim is a path that does
# not exist, so the guard fails open with one WARN; the heavy-slot tests point it at the stub beside this file.
HEAVY_STUB_DIR = Path(__file__).resolve().parent / "heavy_slot_stub"
HEAVY_STUB = HEAVY_STUB_DIR / "heavy-slot.cmd"
NO_HEAVY_SLOT = HEAVY_STUB_DIR / "absent" / "heavy-slot.cmd"
PINNED_HEAVY_SLOT_SHA_110 = "691efb4c2cc1b98cd5a7379e03a2bb5b9eebaa1174a03b11ee7a48741fc06534"
PINNED_HEAVY_SLOT_SHA_111 = "a1a5421b1e9a11835f3898f2f51fbc696cef50d5d1ef5de184beb3301abddd6f"
PINNED_HEAVY_SLOT_SHA = f"{PINNED_HEAVY_SLOT_SHA_110},{PINNED_HEAVY_SLOT_SHA_111}"

pytestmark = pytest.mark.skipif(
    os.name != "nt" or not PWSH, reason="the build guard is a Windows PowerShell 7 tool"
)

OK_MEMORY = [{"freePhysGB": 10, "freeCommitGB": 20}]
LOW_PHYS = {"freePhysGB": 5.9, "freeCommitGB": 20}
LOW_COMMIT = {"freePhysGB": 10, "freeCommitGB": 7.9}
FAST = ["-PollSeconds", "0.2"]


def _env(exempt=None, heavy_slot: Path = NO_HEAVY_SLOT, extra: dict = None) -> dict:
    env = dict(os.environ)
    env.pop("MLV_BUILD_GUARD_EXEMPT", None)
    env.pop("MLV_HEAVY_SLOT_DEADLINE_UTC", None)  # a staging driver's deadline never leaks into a test from the machine that runs it
    for name in ("HEAVY_SLOT_HELD", "HEAVY_SLOT_HELD_START", "HEAVY_SLOT_HELD_NAME", "MLV_LANE_RUN_DIR"):
        env.pop(name, None)
    # The stub's options are opt-ins: a test gets one only through `extra`, never from the machine that runs the suite.
    for name in [name for name in env if name.upper().startswith("STUB_HEAVY_SLOT_")]:
        del env[name]
    env["MLV_HEAVY_SLOT_CMD"] = str(heavy_slot)
    # The one explicit test-only switch that lets -HostLogicalProcessors / -PerJobPeakGB LOOSEN the job count (adversary 656d1dde-A1):
    # on for every guard these tests start, off only in the cases that prove the public path (extra value None removes a variable).
    env["MLV_BUILD_GUARD_TEST_SEAM"] = "1"
    # BUILD-SLOT-SCALE-TO-HOST-1: every case written for the one host-global slot runs at N = 1, so the slot count the guard
    # would compute from the injected memory and processors never changes what those cases measure. The N-slot cases below
    # remove it (extra value None) or set their own.
    env["MLV_BUILD_SLOTS"] = "1"
    # BUILD-SLOT-SCALE-TO-HOST-1 r2: the guard reads the canonical HEAVY_SLOT_COUNT from the registry (Machine, then User). No test
    # reads the real registry: this seam (honoured only under MLV_BUILD_GUARD_TEST_SEAM=1) stands for it, absent in both scopes by
    # default, so heavy-slot's count is 1 as before. The r2 cases below set their own.
    env["MLV_BUILD_GUARD_TEST_HEAVY_SLOT_REG"] = json.dumps({"Machine": None, "User": None})
    if exempt is not None:
        env["MLV_BUILD_GUARD_EXEMPT"] = exempt
    for name, value in (extra or {}).items():
        if value is None:
            env.pop(name, None)
        else:
            env[name] = value
    return env


def _ps(args: list, timeout: int = 90, exempt_env=None, env_extra=None) -> subprocess.CompletedProcess:
    return subprocess.run(
        [PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass", *args],
        capture_output=True,
        text=True,
        timeout=timeout,
        env=_env(exempt_env, extra=env_extra),
        check=False,
    )


def _write_json(path: Path, value) -> str:
    path.write_text(json.dumps(value), encoding="ascii")
    return str(path)


@pytest.fixture()
def box(tmp_path: Path) -> dict:
    return {
        "dir": tmp_path,
        "lock": tmp_path / "build-slot.lock",
        "slot1": tmp_path / "build-slot-1.lock",  # BUILD-SLOT-SCALE-TO-HOST-1: the slot a build at N = 1 holds
        "exempt_log": tmp_path / "exempt.log",
        "marker": tmp_path / "ran.txt",
        "argv_echo": _write_argv_echo(tmp_path),
    }


def _write_argv_echo(tmp_path: Path) -> Path:
    script = tmp_path / "argv_echo.py"
    script.write_text("import sys\nprint('ARGV=' + repr(sys.argv[1:]))\n", encoding="ascii")
    return script


# En dash, em dash, horizontal bar: built from code points so this file stays ASCII.
_PS_UNICODE_DASHES = (chr(0x2013), chr(0x2014), chr(0x2015))


def _default_host_procs(*caller_args) -> list:
    # PowerShell parameter names are case-insensitive: a caller's own -hostlogicalprocessors replaces the default and is never doubled
    # (adversary pass 4 A3, which named the case-sensitive check and its sibling helpers).
    # PowerShell also binds any unambiguous prefix of a parameter name, and -Name:value as one token (adversary pass 6 A3): "-ho" is the
    # shortest prefix that only this parameter has (-HeavySlot* share "-he", and nothing else starts with "-ho").
    def _is_host_procs(arg) -> bool:
        # PowerShell also accepts an en dash, an em dash or a horizontal bar as the parameter's leading dash (adversary c8a3bc0d-A2).
        name = str(arg).lower().split(":", 1)[0]
        name = "-" + name[1:] if name[:1] in _PS_UNICODE_DASHES else name
        return len(name) >= 3 and "-hostlogicalprocessors".startswith(name)

    given = any(_is_host_procs(a) for args in caller_args for a in args)
    return [] if given else ["-HostLogicalProcessors", "32"]


def _guard(box: dict, memory, table, extra: list, mode: list, exempt_env=None, env_extra=None) -> subprocess.CompletedProcess:
    memory_file = _write_json(box["dir"] / "memory.json", memory)
    table_file = _write_json(box["dir"] / "table.json", table)
    # The job count scales to the host (BUILD-GUARD-JOBS-SCALE-TO-HOST-1): a fixed processor count keeps every case here independent
    # of the machine that runs the suite. A case that tests the scaling passes its own -HostLogicalProcessors.
    procs = _default_host_procs(extra, mode)
    return _ps(
        [
            "-File", str(GUARD),
            "-MemoryProbeFile", memory_file,
            "-ProcessTableFile", table_file,
            "-LockPath", str(box["lock"]),
            "-ExemptLogPath", str(box["exempt_log"]),
            *procs,
            *extra,
            *mode,
        ],
        exempt_env=exempt_env,
        env_extra=env_extra,
    )


def _print_jobs(box: dict, memory, table, extra: list = (), env_extra=None) -> subprocess.CompletedProcess:
    return _guard(box, memory, table, list(extra), ["-PrintJobs"], env_extra=env_extra)


def _marker_command(box: dict) -> str:
    return f"Set-Content -LiteralPath '{box['marker']}' -Value ran -Encoding ascii; cmd /c exit 0"


# --- memory pre-flight -------------------------------------------------------------------------


def test_memory_pass_prints_the_default_job_count(box) -> None:
    done = _print_jobs(box, OK_MEMORY, [])
    assert done.returncode == 0, done.stdout + done.stderr
    assert done.stdout.strip() == "-j4"


def test_memory_at_exactly_the_floor_passes(box) -> None:
    done = _print_jobs(box, [{"freePhysGB": 6, "freeCommitGB": 8}], [])
    assert done.returncode == 0, done.stdout + done.stderr
    assert done.stdout.strip() == "-j2", "6 GB free is floor(6 / 2.5) = 2 jobs now that the count scales to free memory"


def test_memory_wait_then_pass(box) -> None:
    samples = [LOW_PHYS, LOW_COMMIT, OK_MEMORY[0]]
    started = time.monotonic()
    done = _print_jobs(box, samples, [], [*FAST, "-DeadlineMinutes", "1"])
    elapsed = time.monotonic() - started
    assert done.returncode == 0, done.stdout + done.stderr
    assert done.stdout.strip() == "-j4"
    assert elapsed >= 0.35, "two low samples must each cost one poll before the pass"


@pytest.mark.parametrize("low", [LOW_PHYS, LOW_COMMIT], ids=["physical", "commit"])
def test_memory_timeout_exits_3_with_the_typed_line_and_runs_nothing(box, low) -> None:
    done = _guard(
        box, [low], [], [*FAST, "-DeadlineMinutes", "0.03"], ["-Command", _marker_command(box)]
    )
    assert done.returncode == 3, done.stdout + done.stderr
    assert "BUILD_MEM_REFUSED" in done.stdout
    assert "need=6/8" in done.stdout
    assert not box["marker"].exists(), "a refused build must not start"
    assert not box["slot1"].exists() and not box["lock"].exists(), "a memory refusal must not leave a slot behind"


def test_exempt_reason_skips_the_memory_floor_and_is_logged(box) -> None:
    done = _guard(
        box,
        [LOW_PHYS],
        [],
        [*FAST, "-DeadlineMinutes", "0.03", "-ExemptReason", "hub ruling 2026-10-13 test"],
        ["-PrintJobs"],
    )
    assert done.returncode == 0, done.stdout + done.stderr
    assert done.stdout.strip() == "-j2", "5.9 GB free: floor(5.9 / 2.5) = 2 jobs"
    assert "BUILD_GUARD_EXEMPT" in done.stderr
    assert "hub ruling 2026-10-13 test" in box["exempt_log"].read_text(encoding="ascii")


def test_real_probes_are_bounded_and_still_answer(box) -> None:
    # BUILD-GUARD-CIM-TIMEOUT-1: a wedged WMI provider must not hold the guard past its deadline.
    text = GUARD.read_text(encoding="ascii")
    # Three probes: Win32_OperatingSystem (memory), Win32_Process (peers) and Win32_ComputerSystem (the OS's own processor count,
    # which DOTNET_PROCESSOR_COUNT cannot raise); every one is bounded.
    assert text.count("Get-CimInstance") == text.count("Get-CimInstance Win32_") == 3
    # Each one takes its timeout from what is left of the admission deadline (at most the fixed 30 s): adversary pass 4 A1.
    assert text.count("-OperationTimeoutSec $cimSec") == 3
    assert text.count("$cimSec = Get-BuildGuardCimTimeoutSec $Options") == 3
    # The real probes (no injected files); exempt so the host's live memory cannot refuse the run.
    done = _ps(
        [
            "-File", str(GUARD),
            "-LockPath", str(box["lock"]),
            "-ExemptLogPath", str(box["exempt_log"]),
            "-ExemptReason", "test of the real probes",
            "-PrintJobs",
        ]
    )
    assert done.returncode == 0, done.stdout + done.stderr
    # Scaled to the live host: anywhere in the [2, 16] clamp (it was -j2 or -j4 before the job count scaled).
    assert re.fullmatch(r"-j(\d+)", done.stdout.strip()) and 2 <= int(done.stdout.strip()[2:]) <= 16, done.stdout + done.stderr


@pytest.mark.parametrize("value", ["0", "false", "OFF", "no", " ", ""], ids=repr)
def test_false_y_exempt_env_does_not_skip_the_memory_floor(box, value) -> None:
    done = _guard(
        box, [LOW_PHYS], [], [*FAST, "-DeadlineMinutes", "0.03"], ["-PrintJobs"], exempt_env=value
    )
    assert done.returncode == 3, done.stdout + done.stderr
    assert "BUILD_MEM_REFUSED" in done.stdout
    assert "BUILD_GUARD_EXEMPT" not in done.stderr
    assert not box["exempt_log"].exists()


def test_exempt_env_with_a_real_reason_skips_the_memory_floor(box) -> None:
    done = _guard(
        box, [LOW_PHYS], [], [*FAST, "-DeadlineMinutes", "0.03"], ["-PrintJobs"], exempt_env="hub ruling env"
    )
    assert done.returncode == 0, done.stdout + done.stderr
    assert "reason=hub ruling env" in done.stderr


def test_exempt_build_still_takes_the_slot(box) -> None:
    fragment = f"Write-Output \"held=$(Test-Path -LiteralPath '{box['slot1']}')\""
    done = _guard(
        box,
        [LOW_PHYS],
        [],
        [*FAST, "-DeadlineMinutes", "0.03", "-ExemptReason", "hub ruling slot test"],
        ["-Command", fragment],
    )
    assert done.returncode == 0, done.stdout + done.stderr
    assert "held=True" in done.stdout, "an exemption skips only the memory floor, never the slot"
    assert not box["slot1"].exists() and not box["lock"].exists()


# --- job count ---------------------------------------------------------------------------------


def _row(pid: int, name: str, created: str = "2026-10-13T20:00:00Z") -> dict:
    return {"ProcessId": pid, "ParentProcessId": 4, "Name": name, "CreationDate": created}


def test_job_count_is_four_when_no_other_build_runs(box) -> None:
    table = [_row(10, "explorer.exe"), _row(11, "cc1.exe"), _row(12, "notcc1plus.exe"), _row(13, "gcc.exe")]
    done = _print_jobs(box, OK_MEMORY, table)
    assert done.stdout.strip() == "-j4", done.stderr


@pytest.mark.parametrize("name", ["cc1plus.exe", "mingw32-make.exe", "cc1plus", "MinGW32-Make.EXE"])
def test_job_count_drops_to_two_beside_another_build(box, name) -> None:
    table = [_row(10, "explorer.exe"), _row(4242, name, "2026-10-13T20:05:06Z")]
    done = _print_jobs(box, OK_MEMORY, table)
    assert done.returncode == 0, done.stderr
    assert done.stdout.strip() == "-j2"
    assert "4242@2026-10-13T20:05:06" in done.stderr, "a peer is identified by pid and start time"


def test_requested_jobs_can_lower_but_never_raise_the_choice(box) -> None:
    assert _print_jobs(box, OK_MEMORY, [], ["-RequestedJobs", "1"]).stdout.strip() == "-j1"
    assert _print_jobs(box, OK_MEMORY, [], ["-RequestedJobs", "8"]).stdout.strip() == "-j4"
    peer = [_row(4242, "cc1plus.exe")]
    assert _print_jobs(box, OK_MEMORY, peer, ["-RequestedJobs", "8"]).stdout.strip() == "-j2"


@pytest.mark.parametrize(
    "make_parent, expected", [(True, "jobs=4"), (False, "jobs=2")], ids=["ancestor", "unrelated"]
)
def test_a_make_that_launched_the_guard_is_not_a_peer(box, make_parent, expected) -> None:
    # The table is written from inside the guard's own process, so its real $PID is in it.
    driver = box["dir"] / "ancestor.ps1"
    driver.write_text(
        "param([string]$Guard, [string]$Lock, [string]$Mem, [string]$Table, [string]$Parent)\n"
        "$makeParent = if ($Parent -eq 'yes') { 777 } else { 4 }\n"
        "$rows = @(\n"
        "    @{ ProcessId = $PID; ParentProcessId = $makeParent; Name = 'pwsh.exe'; CreationDate = '2026-10-13T20:00:00Z' },\n"
        "    @{ ProcessId = 777; ParentProcessId = 4; Name = 'mingw32-make.exe'; CreationDate = '2026-10-13T20:00:00Z' }\n"
        ")\n"
        "ConvertTo-Json -InputObject $rows | Set-Content -LiteralPath $Table -Encoding ascii\n"
        ". $Guard -Library\n"
        "$opts = @{ LockPath = $Lock; MemoryProbeFile = $Mem; ProcessTableFile = $Table; HostLogicalProcessors = 32; PollSeconds = 0.2 }\n"
        "Invoke-BuildGuard -Label 'ancestor-test' -NoSlot -Options $opts -Action { param($Jobs) Write-Output \"jobs=$Jobs\" }\n",
        encoding="ascii",
    )
    done = _ps(
        [
            "-File", str(driver),
            "-Guard", str(GUARD),
            "-Lock", str(box["lock"]),
            "-Mem", _write_json(box["dir"] / "memory.json", OK_MEMORY),
            "-Table", str(box["dir"] / "table.json"),
            "-Parent", "yes" if make_parent else "no",
        ]
    )
    assert done.returncode == 0, done.stdout + done.stderr
    assert expected in done.stdout, done.stdout + done.stderr


# --- job count scales to the host (BUILD-GUARD-JOBS-SCALE-TO-HOST-1) ---------------------------
#
# jobs = clamp(min(logical processors, floor(free physical GB / per-job GB)), 2, JobsCap), halved (floor, never below 2) beside
# another live compiler. The per-job budget is 2.5 GB (1.5 GB measured cc1plus, see the comment above the constant in the guard)
# and the cap is 16. The decision is a pure function, so these cases never read the host: -HostLogicalProcessors is the seam
# for the processor count and the memory probe file is the seam for free memory.


def _scaled(box, free_phys_gb, procs, peers=(), extra=()):
    memory = [{"freePhysGB": free_phys_gb, "freeCommitGB": 40}]
    return _print_jobs(box, memory, list(peers), ["-HostLogicalProcessors", str(procs), *extra])


def test_a_big_host_with_free_memory_scales_well_above_four(box) -> None:
    done = _scaled(box, 60, 32)
    assert done.returncode == 0, done.stdout + done.stderr
    assert done.stdout.strip() == "-j16", "min(32 threads, 24 by memory) = 24, held to the 16 cap"
    assert int(done.stdout.strip()[2:]) > 4


def test_a_host_with_fewer_threads_than_memory_allows_is_thread_bound(box) -> None:
    done = _scaled(box, 60, 12)
    assert done.stdout.strip() == "-j12", done.stdout + done.stderr
    assert "bound=threads" in done.stderr, done.stderr


def test_low_free_memory_binds_below_the_thread_count(box) -> None:
    done = _scaled(box, 20, 32)
    assert done.stdout.strip() == "-j8", "floor(20 / 2.5) = 8 on a 32 thread host: " + done.stderr
    assert "bound=memory" in done.stderr, done.stderr
    # Just above the 6 GB floor the budget allows two jobs, not four.
    assert _scaled(box, 6, 32).stdout.strip() == "-j2"


def test_another_live_compiler_halves_the_scaled_count(box) -> None:
    peer = [_row(4242, "cc1plus.exe", "2026-10-13T20:05:06Z")]
    done = _scaled(box, 60, 32, peer)
    assert done.stdout.strip() == "-j8", "16 halved: " + done.stderr
    assert "4242@2026-10-13T20:05:06" in done.stderr
    assert _scaled(box, 20, 32, peer).stdout.strip() == "-j4", "memory-bound 8 halved"
    assert _scaled(box, 20, 32, [_row(7, "mingw32-make.exe")]).stdout.strip() == "-j4"


@pytest.mark.parametrize("procs", [1, 2, 3])
def test_a_tiny_host_never_goes_below_two_jobs(box, procs) -> None:
    peer = [_row(4242, "cc1plus.exe")]
    assert _scaled(box, 60, procs).stdout.strip() == ("-j3" if procs == 3 else "-j2")
    assert _scaled(box, 60, procs, peer).stdout.strip() == "-j2", "halving never goes below two"


def test_an_explicit_requested_job_count_still_wins_and_never_raises(box) -> None:
    assert _scaled(box, 60, 32, extra=["-RequestedJobs", "3"]).stdout.strip() == "-j3"
    assert _scaled(box, 60, 32, extra=["-RequestedJobs", "1"]).stdout.strip() == "-j1", "a caller may build smaller than the floor of two"
    assert _scaled(box, 60, 32, extra=["-RequestedJobs", "99"]).stdout.strip() == "-j16", "a request is a cap, never a raise"
    assert _scaled(box, 20, 32, extra=["-RequestedJobs", "99"]).stdout.strip() == "-j8"


def test_the_admitted_line_names_the_inputs_and_the_bound(box) -> None:
    done = _scaled(box, 20, 32)
    line = next((l for l in done.stderr.splitlines() if "[build-guard] admitted label=" in l), "")
    assert re.search(r"jobs=8 reason=default peers=\[\] freePhysGB=20", line), line
    assert "hostProcs=32" in line and "perJobGB=2.5" in line and "jobsCap=16" in line and "bound=memory" in line, line


@pytest.mark.parametrize(
    "procs, free, peers, expected_jobs, expected_bound",
    [
        (32, 94.0, "false", 16, "cap"),
        (32, 60.0, "false", 16, "cap"),
        (32, 40.0, "false", 16, "memory"),
        (32, 20.0, "false", 8, "memory"),
        (32, 10.0, "false", 4, "memory"),
        (4, 94.0, "false", 4, "threads"),
        (1, 94.0, "false", 2, "min"),
        (32, 1.0, "false", 2, "min"),
        (32, 94.0, "true", 8, "cap"),
        (32, 20.0, "true", 4, "memory"),
        (4, 94.0, "true", 2, "threads"),
        (2, 94.0, "true", 2, "min"),
    ],
)
def test_the_job_choice_is_a_pure_function_of_its_four_inputs(box, procs, free, peers, expected_jobs, expected_bound) -> None:
    done = _library_driver(
        box,
        f"$c = Get-BuildGuardJobChoice -LogicalProcessors {procs} -FreePhysGB {free} -PeersLive ${peers} -PerJobGB 2.5\n"
        "Write-Output \"choice jobs=$($c.Jobs) bound=$($c.Bound)\"\n",
        str(box["lock"]),
    )
    assert done.returncode == 0, done.stdout + done.stderr
    assert f"choice jobs={expected_jobs} bound={expected_bound}" in done.stdout, done.stdout + done.stderr


def test_the_live_path_reads_the_host_and_stays_within_the_clamp(box) -> None:
    # No -HostLogicalProcessors: the guard reads [Environment]::ProcessorCount and the live free memory. Exempt so the host's
    # own free memory cannot refuse the run; the answer must lie in [2, 16] and never exceed the processor count unless that is 1.
    done = _ps(
        ["-File", str(GUARD), "-LockPath", str(box["lock"]), "-ExemptLogPath", str(box["exempt_log"]),
         "-ExemptReason", "test of the live job-count path", "-PrintJobs"]
    )
    assert done.returncode == 0, done.stdout + done.stderr
    jobs = int(done.stdout.strip()[2:])
    assert 2 <= jobs <= max(2, os.cpu_count() or 2) and jobs <= 16, done.stdout + done.stderr
    # The count is the lower of the environment's and the OS's (an inherited DOTNET_PROCESSOR_COUNT may only lower it).
    match = re.search(r"hostProcs=(\d+) ", done.stderr)
    assert match and 1 <= int(match.group(1)) <= (os.cpu_count() or 1), done.stderr


# adversary pass 1 (sol) on 34f0c9c4: A1 the live memory probe rounds to 2 decimals, so the job count must scale to the unrounded
# figure; A2 the -HostLogicalProcessors / -PerJobPeakGB overrides must only tighten outside a test seam.


@pytest.mark.parametrize(
    "free_kib, expected",
    [(20971519, 7), (20971520, 8), (10485759, 3), (41943039, 15), (41943040, 16), (62914559, 16)],
)
def test_a1_the_live_probe_figure_is_floored_not_rounded_before_it_scales_the_jobs(box, free_kib, expected) -> None:
    # 20971519 KiB is 19.999999 GiB: rounded to 2 decimals it reads 20 and scaled to 8 jobs, one more than 2.5 GB each allows.
    done = _library_driver(
        box,
        f"$m = ConvertTo-BuildGuardMemory -FreePhysicalKiB {free_kib} -FreeVirtualKiB 41943040\n"
        "Write-Output \"shown=$($m.PhysGB)\"\n"
        "$c = Get-BuildGuardJobChoice -LogicalProcessors 32 -FreePhysGB (Get-BuildGuardJobsFreeGB $m) -PeersLive $false -PerJobGB 2.5\n"
        "Write-Output \"choice jobs=$($c.Jobs)\"\n",
        str(box["lock"]),
    )
    assert done.returncode == 0, done.stdout + done.stderr
    assert f"choice jobs={expected}" in done.stdout, done.stdout + done.stderr


def test_a1_invoke_buildguard_scales_to_the_unrounded_figure_of_the_admission_sample(box) -> None:
    # The probe reports the rounded 20 for the floor and display, and the unrounded 19.999999 beside it; the guard scales to the latter.
    done = _library_driver(
        box,
        "$opts.HostLogicalProcessors = 32\n"
        "function Get-BuildGuardMemory([hashtable]$Options) { @{ PhysGB = 20.0; CommitGB = 40.0; RawPhysGB = 19.999999 } }\n"
        "Invoke-BuildGuard -Label 'a1' -NoSlot -Options $opts -Action { param($Jobs) Write-Output \"jobs=$Jobs\" }\n",
        str(box["lock"]),
    )
    assert done.returncode == 0, done.stdout + done.stderr
    assert "jobs=7" in done.stdout, done.stdout + done.stderr


@pytest.mark.parametrize(
    "env_count, cim_count, expected",
    [(64, 32, 32), (4, 32, 4), (32, 32, 32), (64, "$null", 4), (2, "$null", 2), (1000, 16, 16)],
)
def test_b1_the_actual_processor_count_is_not_raised_by_an_environment_variable(box, env_count, cim_count, expected) -> None:
    # adversary pass 2 (ff409d9f) A1: DOTNET_PROCESSOR_COUNT=64 made [Environment]::ProcessorCount read 64 on a 4 processor host. The host
    # count is the lower of that and the OS's own (Win32_ComputerSystem); an unreadable OS count fails closed to the old default of 4.
    done = _library_driver(
        box,
        f"Write-Output \"actual=$(Resolve-BuildGuardActualProcessors -EnvironmentCount {env_count} -OsCount {cim_count})\"\n",
        str(box["lock"]),
    )
    assert done.returncode == 0, done.stdout + done.stderr
    assert f"actual={expected}" in done.stdout, done.stdout + done.stderr


def test_b1_the_live_path_ignores_a_dotnet_processor_count_override(box) -> None:
    env = _env(extra={"DOTNET_PROCESSOR_COUNT": "1000"})
    done = subprocess.run(
        [PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-File", str(GUARD), "-LockPath", str(box["lock"]),
         "-ExemptLogPath", str(box["exempt_log"]), "-ExemptReason", "test of the processor count", "-PrintJobs"],
        capture_output=True, text=True, timeout=90, env=env, check=False,
    )
    assert done.returncode == 0, done.stdout + done.stderr
    match = re.search(r"hostProcs=(\d+) ", done.stderr)
    assert match and int(match.group(1)) <= (os.cpu_count() or 1), done.stderr


# adversary pass 4 (sol) on e4fa3319: A1 the new processor probe (and the two older CIM probes) got a fixed 30 s timeout, so a positive
# -DeadlineMinutes did not bound the admission while WMI answered slowly. The timeout is now what is left of the deadline, in whole
# seconds rounded up, at least 1 (OperationTimeoutSec takes whole seconds; 0 means the default) and at most 30.
def _expected_cim_timeout(remaining_ms: int, cap: int = 30) -> int:
    from fractions import Fraction

    # 0 = the deadline has passed: the probe is not started (one clock read decides both, adversary 5f29e404-A1).
    return 0 if remaining_ms <= 0 else min(cap, max(1, math.ceil(Fraction(remaining_ms, 1000))))


@pytest.mark.parametrize("remaining_ms", [-60000, -1, 0, 1, 600, 999, 1000, 1001, 5000, 5001, 29000, 29001, 30000, 30001, 100000, 10**9])
def test_c1_the_cim_timeout_is_what_is_left_of_the_deadline(box, remaining_ms) -> None:
    done = _library_driver(
        box,
        "$now = [DateTime]::UtcNow\n"
        f"Write-Output \"t=$(Resolve-BuildGuardCimTimeoutSec -DeadlineUtc $now.AddMilliseconds({remaining_ms}) -NowUtc $now)\"\n",
        str(box["lock"]),
    )
    assert done.returncode == 0, done.stdout + done.stderr
    assert f"t={_expected_cim_timeout(remaining_ms)}\n" in done.stdout, done.stdout + done.stderr


def test_c1_a_call_with_no_deadline_keeps_the_fixed_timeout(box) -> None:
    done = _library_driver(
        box,
        "Write-Output \"t=$(Resolve-BuildGuardCimTimeoutSec -DeadlineUtc $null -NowUtc ([DateTime]::UtcNow))\"\n"
        "Write-Output \"o=$(Get-BuildGuardCimTimeoutSec @{})\"\n",
        str(box["lock"]),
    )
    assert done.returncode == 0, done.stdout + done.stderr
    assert "t=30\n" in done.stdout and "o=30\n" in done.stdout, done.stdout + done.stderr


def test_c1_invoke_buildguard_gives_every_cim_probe_the_time_left_of_a_short_deadline(box) -> None:
    # The adversary's input: a 0.6 s deadline, the file seams for memory and processes, no -HostLogicalProcessors, so the OS processor
    # probe runs. A stand-in Get-CimInstance records the timeout each probe was given (a function wins over the cmdlet).
    done = _library_driver(
        box,
        "$opts.Remove('HostLogicalProcessors')\n"
        "$opts.DeadlineMinutes = 0.01\n"
        "$global:cimSeen = @()\n"
        # [Parameter] makes it an advanced function, which already has -ErrorAction: declaring it again fails the call.
        "function Get-CimInstance { param([Parameter(Position=0)]$ClassName, $OperationTimeoutSec)\n"
        "    $global:cimSeen += \"$ClassName=$OperationTimeoutSec\"\n"
        "    [pscustomobject]@{ NumberOfLogicalProcessors = 8 } }\n"
        # Printed from inside the action: Invoke-BuildGuard ends the driver with an exit, so nothing after it would run.
        "Invoke-BuildGuard -Label 'c1' -NoSlot -Options $opts -Action { param($Jobs); Write-Output \"jobs=$Jobs\";"
        " foreach ($s in $global:cimSeen) { Write-Output \"cim-seen:$s\" } }\n",
        str(box["lock"]),
    )
    assert done.returncode == 0, done.stdout + done.stderr
    assert "cim-seen:" in done.stdout, ("the stand-in probe was never called", done.stdout, done.stderr)
    seen = dict(line[len("cim-seen:"):].split("=") for line in done.stdout.split() if line.startswith("cim-seen:"))
    assert seen.get("Win32_ComputerSystem") == "1", (seen, done.stdout, done.stderr)
    assert "cim-seen:Win32_ComputerSystem=1" in done.stdout, (done.stdout, done.stderr)


def test_c3_a_caller_s_own_host_processors_option_is_not_doubled_in_any_case(box) -> None:
    # adversary pass 4 A3: PowerShell parameter names are case-insensitive, so the helper's check for a caller's own option must be too,
    # in every helper that prepends the default (a duplicate binding is a parameter error, not a result).
    done = _print_jobs(box, [{"freePhysGB": 60, "freeCommitGB": 40}], [], ["-hostlogicalprocessors", "4"])
    assert done.returncode == 0, done.stdout + done.stderr
    assert done.stdout.strip() == "-j4", done.stdout + done.stderr
    done = _heavy(box, "run", ["-hostlogicalprocessors", "8", "-PrintJobs"])
    assert done.returncode == 0, done.stdout + done.stderr
    # The _heavy fixture's 10 GB of free memory caps the count at -j4, so the 8 the caller asked for shows in the admission log.
    assert "hostProcs=8" in done.stderr, done.stdout + done.stderr
    # adversary pass 6 A3: an unambiguous abbreviation and the -Name:value form bind to the same parameter, so neither is doubled either.
    done = _print_jobs(box, [{"freePhysGB": 60, "freeCommitGB": 40}], [], ["-HostLog", "4"])
    assert done.returncode == 0 and done.stdout.strip() == "-j4", done.stdout + done.stderr
    done = _print_jobs(box, [{"freePhysGB": 60, "freeCommitGB": 40}], [], ["-HostLogicalProcessors:4"])
    assert done.returncode == 0 and done.stdout.strip() == "-j4", done.stdout + done.stderr


def test_c1_every_cim_probe_site_takes_its_timeout_from_the_deadline() -> None:
    # Sweep guard: a probe written with the fixed constant again would read as the same defect.
    text = GUARD.read_text(encoding="ascii")
    assert text.count("Get-CimInstance Win32_") == 3
    assert text.count("-OperationTimeoutSec $cimSec") == 3
    assert text.count("$cimSec = Get-BuildGuardCimTimeoutSec $Options") == 3
    assert "-OperationTimeoutSec $script:BuildGuardCimTimeoutSec" not in text


# adversary pass 5 (sol) on 95501547: A1 an expired deadline still got a 1 s timeout, so the probe that runs after a slow earlier probe
# (the process census, then the processor count) started a fresh blocking call after the deadline had passed. No CIM probe starts once
# a positive deadline has passed: it reads as unreadable (memory 0, no peers, the old default of 4 processors) and the gate refuses.
_STAND_IN_CIM = (
    "$global:cimSeen = @()\n"
    "function Get-CimInstance { param([Parameter(Position=0)]$ClassName, $OperationTimeoutSec)\n"
    "    $global:cimSeen += \"$ClassName=$OperationTimeoutSec\"\n"
    "    if ($ClassName -eq 'Win32_OperatingSystem') { return [pscustomobject]@{ FreePhysicalMemory = 62914560; FreeVirtualMemory = 41943040 } }\n"
    "    if ($ClassName -eq 'Win32_Process') { return @() }\n"
    "    [pscustomobject]@{ NumberOfLogicalProcessors = 8 } }\n"
)


def test_c4_no_cim_probe_starts_after_the_deadline_has_passed(box) -> None:
    done = _library_driver(
        box,
        _STAND_IN_CIM
        + "$late = @{ DeadlineUtc = [DateTime]::UtcNow.AddSeconds(-1); MemoryProbeFile = ''; ProcessTableFile = ''; HostLogicalProcessors = 0 }\n"
        # (not $mem: the driver's own [string]$Mem parameter is the same variable, and would turn the result into a string)
        "$memory = Get-BuildGuardMemory $late\n"
        "$n = Get-BuildGuardActualProcessors $late\n"
        "$null = Get-BuildGuardJobs $late $PID\n"
        "Write-Output \"late seen=$($global:cimSeen.Count) mem=$($memory.PhysGB) procs=$n\"\n"
        "$global:cimSeen = @()\n"
        "$early = @{ DeadlineUtc = [DateTime]::UtcNow.AddSeconds(60); MemoryProbeFile = ''; ProcessTableFile = ''; HostLogicalProcessors = 0 }\n"
        "$memory = Get-BuildGuardMemory $early\n"
        "$n = Get-BuildGuardActualProcessors $early\n"
        "$null = Get-BuildGuardJobs $early $PID\n"
        "Write-Output \"early seen=$($global:cimSeen.Count) mem=$($memory.PhysGB)\"\n",
        str(box["lock"]),
    )
    assert done.returncode == 0, done.stdout + done.stderr
    # Past the deadline: none of the three probes is called; each reads as unreadable (fail closed).
    assert "late seen=0 mem=0 procs=" in done.stdout, done.stdout + done.stderr
    # The processor count then is the unreadable-OS fallback, min(the environment's count, 4): a lower DOTNET_PROCESSOR_COUNT is a supported input.
    late = re.search(r"late seen=0 mem=0 procs=(\d+)\n", done.stdout)
    assert late and 1 <= int(late.group(1)) <= 4, done.stdout + done.stderr
    # Control, a deadline still ahead: memory, processors, then the census and its own processor count are all asked.
    assert "early seen=4 mem=60\n" in done.stdout, done.stdout + done.stderr


def test_c4_a_slow_process_census_does_not_start_the_processor_probe_after_the_deadline(box) -> None:
    # The adversary's input: -DeadlineMinutes 0.01 (0.6 s), no seams, memory answers at once, the process census takes 0.8 s.
    log = box["dir"] / "cim-c4.log"
    done = _library_driver(
        box,
        "$opts.Remove('HostLogicalProcessors'); $opts.Remove('MemoryProbeFile'); $opts.Remove('ProcessTableFile')\n"
        "$opts.DeadlineMinutes = 0.01\n"
        "function Get-CimInstance { param([Parameter(Position=0)]$ClassName, $OperationTimeoutSec)\n"
        f"    [IO.File]::AppendAllText('{log}', $ClassName + [Environment]::NewLine)\n"
        "    if ($ClassName -eq 'Win32_OperatingSystem') { return [pscustomobject]@{ FreePhysicalMemory = 62914560; FreeVirtualMemory = 41943040 } }\n"
        "    if ($ClassName -eq 'Win32_Process') { Start-Sleep -Milliseconds 800; return @([pscustomobject]@{ ProcessId = 4242; ParentProcessId = 1; Name = 'notepad.exe'; CreationDate = [DateTime]::UtcNow }) }\n"
        "    [pscustomobject]@{ NumberOfLogicalProcessors = 32 } }\n"
        "Invoke-BuildGuard -Label 'c4' -NoSlot -Options $opts -Action { param($Jobs) Write-Output \"jobs=$Jobs\" }\n",
        str(box["lock"]),
    )
    seen = log.read_text(encoding="ascii").split() if log.exists() else []
    assert "Win32_ComputerSystem" not in seen, (seen, done.stdout, done.stderr)
    assert done.returncode == 3, (seen, done.stdout, done.stderr)
    assert "BUILD_SLOT_BUSY" in done.stdout + done.stderr or "BUILD_MEM_REFUSED" in done.stdout + done.stderr, (seen, done.stdout, done.stderr)


def test_a2_overrides_only_tighten_outside_the_explicit_test_seam(box) -> None:
    # adversary 656d1dde-A1: a non-empty -MemoryProbeFile / -ProcessTableFile used to switch the tightening off. The seam is now ONE explicit
    # test-only switch (env MLV_BUILD_GUARD_TEST_SEAM=1); a probe file is never it.
    done = _library_driver(
        box,
        "function Show($what, $o, $actual) { $r = Resolve-BuildGuardJobInputs -Options $o -ActualProcessors $actual\n"
        "    Write-Output \"$what procs=$($r.Procs) perJobGB=$($r.PerJobGB)\" }\n"
        "$env:MLV_BUILD_GUARD_TEST_SEAM = $null\n"
        "Show 'prod-loosen' @{ HostLogicalProcessors = 32; PerJobPeakGB = 0.1 } 4\n"
        "Show 'prod-tighten' @{ HostLogicalProcessors = 2; PerJobPeakGB = 5 } 4\n"
        "Show 'prod-none' @{ HostLogicalProcessors = 0; PerJobPeakGB = 0 } 4\n"
        "Show 'file-mem' @{ HostLogicalProcessors = 32; PerJobPeakGB = 0.1; MemoryProbeFile = 'x.json' } 4\n"
        "Show 'file-table' @{ HostLogicalProcessors = 32; PerJobPeakGB = 0.1; ProcessTableFile = 'x.json' } 4\n"
        "Show 'file-both' @{ HostLogicalProcessors = 32; PerJobPeakGB = 0.1; MemoryProbeFile = 'x.json'; ProcessTableFile = 'y.json' } 4\n"
        "$env:MLV_BUILD_GUARD_TEST_SEAM = '0'\n"
        "Show 'switch-0' @{ HostLogicalProcessors = 32; PerJobPeakGB = 0.1 } 4\n"
        "$env:MLV_BUILD_GUARD_TEST_SEAM = '1'\n"
        "Show 'seam-bare' @{ HostLogicalProcessors = 32; PerJobPeakGB = 0.1 } 4\n"
        "Show 'seam-mem' @{ HostLogicalProcessors = 32; PerJobPeakGB = 0.1; MemoryProbeFile = 'x.json' } 4\n",
        str(box["lock"]),
    )
    assert done.returncode == 0, done.stdout + done.stderr
    out = done.stdout
    assert "prod-loosen procs=4 perJobGB=2.5" in out, out
    assert "prod-tighten procs=2 perJobGB=5" in out, out
    assert "prod-none procs=4 perJobGB=2.5" in out, out
    for name in ("file-mem", "file-table", "file-both", "switch-0"):
        assert f"{name} procs=4 perJobGB=2.5" in out, out
    assert "seam-bare procs=32 perJobGB=0.1" in out, out
    assert "seam-mem procs=32 perJobGB=0.1" in out, out


def test_a1_the_public_print_jobs_path_cannot_loosen_the_job_count_with_a_probe_file(box) -> None:
    # adversary 656d1dde-A1, the exact input: -PrintJobs with a non-empty memory file, an empty process table, -HostLogicalProcessors 32
    # and -PerJobPeakGB 0.1 on a 4 processor host. DOTNET_PROCESSOR_COUNT=4 makes the host 4 (or fewer) on any machine that runs the suite;
    # the test switch is removed, so this is the public path.
    public = {"MLV_BUILD_GUARD_TEST_SEAM": None, "DOTNET_PROCESSOR_COUNT": "4"}
    memory = [{"freePhysGB": 60, "freeCommitGB": 40}]
    done = _print_jobs(box, memory, [], ["-HostLogicalProcessors", "32", "-PerJobPeakGB", "0.1"], env_extra=public)
    assert done.returncode == 0, done.stdout + done.stderr
    assert 2 <= int(done.stdout.strip()[2:]) <= 4, ("never above the host's own processors", done.stdout, done.stderr)
    host = re.search(r"hostProcs=(\d+) perJobGB=([0-9.]+) ", done.stderr)
    assert host and int(host.group(1)) <= 4 and host.group(2) == "2.5", done.stderr
    # The per-job floor on its own: 6 GB free is floor(6 / 2.5) = 2 jobs; a loosened 0.1 GB each would read 60 and give 4.
    low = _print_jobs(box, [{"freePhysGB": 6, "freeCommitGB": 40}], [], ["-HostLogicalProcessors", "32", "-PerJobPeakGB", "0.1"], env_extra=public)
    assert low.returncode == 0 and low.stdout.strip() == "-j2", (low.stdout, low.stderr)
    # Control: the explicit test switch still loosens, so the two answers above are the switch's absence, not a broken seam.
    seam = _print_jobs(box, memory, [], ["-HostLogicalProcessors", "32", "-PerJobPeakGB", "0.1"], env_extra={"DOTNET_PROCESSOR_COUNT": "4"})
    assert seam.returncode == 0 and seam.stdout.strip() == "-j16", (seam.stdout, seam.stderr)


# adversary pass 6 (r3b, sol) on 656d1dde: A2 a probe must not start after the deadline has passed. adversary pass 8 (r5, sol) on c8a3bc0d: A1
# a second look that only said go/no-go left the timeout from the EARLIER read (30 s given with 1 s left). Each probe site now reads the
# clock ONCE, as the last thing before Get-CimInstance, and that one read gives both the timeout and the go/no-go. The clock is injectable
# (Get-BuildGuardUtcNow), so the pause is exact: the stub clock stands wherever the test puts it when the site reads it.
_PAUSED_CLOCK = (
    "$t0 = [DateTime]::UtcNow\n"
    "$global:clockReads = 0\n"
    "$global:now = $t0\n"
    "function Get-BuildGuardUtcNow { $global:clockReads++; return $global:now }\n"
    "$o = @{ DeadlineUtc = $t0.AddSeconds(30); MemoryProbeFile = ''; ProcessTableFile = ''; HostLogicalProcessors = 0 }\n"
    "$global:cimSeen = @()\n"
    "function Get-CimInstance { param([Parameter(Position=0)]$ClassName, $OperationTimeoutSec)\n"
    "    $global:cimSeen += \"$ClassName=$OperationTimeoutSec\"\n"
    "    if ($ClassName -eq 'Win32_OperatingSystem') { return [pscustomobject]@{ FreePhysicalMemory = 62914560; FreeVirtualMemory = 41943040 } }\n"
    "    if ($ClassName -eq 'Win32_Process') { return @() }\n"
    "    [pscustomobject]@{ NumberOfLogicalProcessors = 8 } }\n"
)


def test_a2_no_cim_probe_starts_after_the_clock_moved_past_the_deadline_between_the_read_and_the_call(box) -> None:
    done = _library_driver(
        box,
        _PAUSED_CLOCK
        + "function Run($what, $block) { $global:clockReads = 0; $global:cimSeen = @(); $global:last = & $block\n"
        "    Write-Output \"$what seen=$($global:cimSeen -join ',') reads=$($global:clockReads)\" }\n"
        # The host stood still 29 s before the site read the clock: 1 s is left, so each probe gets 1 s, not the 30 s the deadline allowed at the start.
        "$global:now = $t0.AddSeconds(29)\n"
        "Run 'late-memory' { Get-BuildGuardMemory $o }\n"
        "Run 'late-procs' { Get-BuildGuardActualProcessors $o }\n"
        "Run 'late-jobs' { Get-BuildGuardJobs $o $PID }\n"
        # 31 s in: the deadline has passed, no probe starts (a memory probe that did not start fails closed to 0).
        "$global:now = $t0.AddSeconds(31)\n"
        "Run 'expired-memory' { Get-BuildGuardMemory $o }\n"
        "Write-Output \"expired-memory-phys=$($global:last.PhysGB)\"\n"
        "Run 'expired-procs' { Get-BuildGuardActualProcessors $o }\n"
        "Run 'expired-jobs' { Get-BuildGuardJobs $o $PID }\n"
        # At the start the same three calls get the full 30 s (control, so the stub is not inert).
        "$global:now = $t0\n"
        "Run 'start-memory' { Get-BuildGuardMemory $o }\n"
        "Write-Output \"start-memory-phys=$($global:last.PhysGB)\"\n",
        str(box["lock"]),
    )
    assert done.returncode == 0, done.stdout + done.stderr
    # One clock read per site, and the timeout is what that read saw left (the jobs census also asks the OS for the processor count: 2 reads).
    assert "late-memory seen=Win32_OperatingSystem=1 reads=1\n" in done.stdout, done.stdout + done.stderr
    assert "late-procs seen=Win32_ComputerSystem=1 reads=1\n" in done.stdout, done.stdout + done.stderr
    assert "late-jobs seen=Win32_Process=1,Win32_ComputerSystem=1 reads=2\n" in done.stdout, done.stdout + done.stderr
    assert "expired-memory seen= reads=1\n" in done.stdout and "expired-memory-phys=0\n" in done.stdout, done.stdout + done.stderr
    assert "expired-procs seen= reads=1\n" in done.stdout, done.stdout + done.stderr
    assert "expired-jobs seen= reads=2\n" in done.stdout, done.stdout + done.stderr
    assert "start-memory seen=Win32_OperatingSystem=30 reads=1\n" in done.stdout and "start-memory-phys=60\n" in done.stdout, done.stdout + done.stderr


def test_a2_the_timeout_and_the_go_decision_come_from_one_clock_read(box) -> None:
    # Resolve-BuildGuardCimTimeoutSec is pure: for any (deadline, now) the same read gives both 0 (do not start) and the whole-second timeout.
    done = _library_driver(
        box,
        "$now = [DateTime]::UtcNow\n"
        "$reads = 0\n"
        "function Get-BuildGuardUtcNow { $script:reads++; return $now }\n"
        "$s = Get-BuildGuardCimTimeoutSec @{ DeadlineUtc = $now.AddMilliseconds(600) }\n"
        "Write-Output \"one-read sec=$s reads=$script:reads\"\n"
        "$s = Get-BuildGuardCimTimeoutSec @{ DeadlineUtc = $now.AddMilliseconds(-1) }\n"
        "Write-Output \"expired sec=$s\"\n"
        # There is no second, separate go/no-go look (adversary c8a3bc0d-A1): a look that is not the timeout's own read can disagree with it.
        "Write-Output \"separate-look=$([bool](Get-Command Test-BuildGuardDeadlinePassed -ErrorAction SilentlyContinue))\"\n"
        "$s = Get-BuildGuardCimTimeoutSec @{}\n"
        "Write-Output \"no-deadline sec=$s\"\n",
        str(box["lock"]),
    )
    assert done.returncode == 0, done.stdout + done.stderr
    assert "one-read sec=1 reads=1\n" in done.stdout, done.stdout + done.stderr
    assert "expired sec=0\n" in done.stdout, done.stdout + done.stderr
    assert "separate-look=False\n" in done.stdout and "no-deadline sec=30\n" in done.stdout, done.stdout


def test_a2_every_cim_probe_site_reads_the_clock_once_just_before_the_call() -> None:
    # Sweep guard: a fourth probe, or one of the three with a separate look beside its timeout read, would read as the same defect.
    text = GUARD.read_text(encoding="ascii")
    assert text.count("Get-CimInstance Win32_") == 3
    assert text.count("Test-BuildGuardDeadlinePassed") == 0
    # The three calls are each guarded by the timeout read and nothing else: the one read gives the timeout and the go/no-go.
    assert len(re.findall(r"\$cimSec = Get-BuildGuardCimTimeoutSec \$Options\n\s*if \(\$cimSec -(?:lt|ge) 1\) \{", text)) == 3
    assert "[DateTime]::UtcNow" not in text.split("function Get-BuildGuardUtcNow", 1)[1].split("function Get-BuildGuardCimDeadline", 1)[0].replace("return [DateTime]::UtcNow", "")


def test_a2_the_default_processor_helper_sees_a_caller_parameter_with_any_leading_dash() -> None:
    # adversary c8a3bc0d-A2: PowerShell binds -HostLogicalProcessors with an en dash, an em dash or a horizontal bar as well as "-".
    for dash in ("-",) + _PS_UNICODE_DASHES:
        assert _default_host_procs([dash + "HostLogicalProcessors", "4"], []) == [], dash
        assert _default_host_procs([dash + "ho:4"], []) == [], dash
    assert _default_host_procs(["-PerJobPeakGB", "3"], []) == ["-HostLogicalProcessors", "32"]


def test_a2_each_cim_probe_is_preceded_by_its_timeout_read_and_takes_that_timeout() -> None:
    # Sweep guard, a second angle on the same defect class: every probe line is bounded by the timeout from the ONE clock read, and that
    # read sits within the few lines before it (so a later edit cannot move a probe away from the read that gave its timeout).
    lines = GUARD.read_text(encoding="ascii").splitlines()
    probes = [i for i, line in enumerate(lines) if "Get-CimInstance Win32_" in line and not line.lstrip().startswith("#")]
    assert len(probes) == 3, probes
    assert all("-OperationTimeoutSec $cimSec" in lines[i] for i in probes)
    assert all(any("$cimSec = Get-BuildGuardCimTimeoutSec $Options" in lines[j] for j in range(max(0, i - 7), i)) for i in probes)
    # The probe gate reads the clock through the one injectable function, and only the timeout helper calls it.
    assert sum(1 for line in lines if "(Get-BuildGuardUtcNow)" in line and not line.lstrip().startswith("#")) == 1


def test_a1_the_job_ceiling_and_real_host_bound_hold_on_the_public_path(box) -> None:
    # Tightening still works there: a caller may ask for fewer processors and a bigger per-job budget.
    public = {"MLV_BUILD_GUARD_TEST_SEAM": None, "DOTNET_PROCESSOR_COUNT": "4"}
    done = _print_jobs(box, [{"freePhysGB": 60, "freeCommitGB": 40}], [], ["-HostLogicalProcessors", "3", "-PerJobPeakGB", "20"], env_extra=public)
    assert done.returncode == 0 and done.stdout.strip() == "-j3", (done.stdout, done.stderr)


# --- quoting -----------------------------------------------------------------------------------


def test_command_mode_delivers_the_job_count_as_one_quoted_token(box) -> None:
    fragment = f"& '{sys.executable}' '{box['argv_echo']}' -j{{JOBS}}"
    done = _guard(box, OK_MEMORY, [], [], ["-Command", fragment])
    assert done.returncode == 0, done.stdout + done.stderr
    assert "ARGV=['-j4']" in done.stdout


def test_command_mode_returns_the_childs_exit_code_and_releases_the_slot(box) -> None:
    done = _guard(box, OK_MEMORY, [], [], ["-Command", "cmd /c exit 9"])
    assert done.returncode == 9, done.stdout + done.stderr
    assert not box["slot1"].exists() and not box["lock"].exists()


@pytest.mark.parametrize(
    "fragment, reason",
    [
        ("mingw32-make-BUILD_GUARD_MISSING_TEST -j{JOBS}", "CommandNotFoundException"),
        ("Write-Error 'BUILD_FAILED'", "BUILD_FAILED"),
        ("throw 'BUILD_THROWN'", "BUILD_THROWN"),
    ],
    ids=["missing-executable", "write-error", "throw"],
)
def test_command_mode_fails_when_the_fragment_fails_without_a_native_exit_code(box, fragment, reason) -> None:
    # BG-01: none of these touch LASTEXITCODE, so the guard used to report a failed build as exit 0.
    after = f"; Set-Content -LiteralPath '{box['marker']}' -Value ran -Encoding ascii"
    probe = f"Set-Content -LiteralPath '{box['dir'] / 'held.txt'}' -Value $(Test-Path -LiteralPath '{box['slot1']}'); "
    done = _guard(box, OK_MEMORY, [], [], ["-Command", probe + fragment + after])
    assert done.returncode == 1, done.stdout + done.stderr
    assert "BUILD_GUARD_COMMAND_FAILED label=build" in done.stderr
    assert reason in done.stderr
    assert (box["dir"] / "held.txt").read_text(encoding="ascii").strip() == "True"
    assert not box["marker"].exists(), "the fragment must stop at its first failure"
    assert not box["slot1"].exists() and not box["lock"].exists(), "the slot must be released after a failed fragment"


@pytest.mark.parametrize(
    "fragment, code",
    [
        ("cmd /c exit 0", 0),
        ("cmd /c exit 9", 9),
        ("cmd /c \"echo warn 1>&2 & exit 0\" 2>&1", 0),
        ("cmd /c \"echo warn 1>&2 & exit 9\" 2>&1", 9),
    ],
    ids=["native-0", "native-9", "native-0-stderr-merged", "native-9-stderr-merged"],
)
def test_command_mode_returns_native_exit_codes_unchanged(box, fragment, code) -> None:
    done = _guard(box, OK_MEMORY, [], [], ["-Command", fragment])
    assert done.returncode == code, done.stdout + done.stderr
    assert "BUILD_GUARD_COMMAND_FAILED" not in done.stderr
    assert not box["slot1"].exists() and not box["lock"].exists()


@pytest.mark.parametrize(
    "first, code",
    [
        ("cmd /c exit 9", 9),
        ("cmd /c \"echo warn 1>&2 & exit 7\" 2>&1 | ForEach-Object { $_ }", 7),
        ("cmd /c exit 0", 0),
    ],
    ids=["native-9-then-native-0", "piped-native-7-then-native-0", "native-0-then-native-0"],
)
def test_command_mode_stops_at_the_first_failing_native_command(box, first, code) -> None:
    # BG-02: a failed qmake followed by a make that exits 0 used to read as success. The second command
    # is native and writes the marker, so the exit-0 row is the control that the marker writer works.
    assert " " not in str(box["marker"])
    second = f"cmd /c \"echo ran> {box['marker']} & exit 0\""
    done = _guard(box, OK_MEMORY, [], [], ["-Command", f"{first}; {second}"])
    assert done.returncode == code, done.stdout + done.stderr
    assert "BUILD_GUARD_COMMAND_FAILED" not in done.stderr
    assert not box["slot1"].exists() and not box["lock"].exists()
    if code == 0:
        assert box["marker"].exists(), "a fragment with no failure must run to the end"
        return
    assert not box["marker"].exists(), "the command after the failing one must never run"
    assert f"first failing native command: exit={code}" in done.stderr


@pytest.mark.parametrize(
    "first",
    [
        "Write-Error 'BUILD_FAILED_CONTINUE' -ErrorAction Continue",
        "Get-Item -LiteralPath 'C:\\BUILD_FAILED_CONTINUE-missing' -ErrorAction SilentlyContinue",
    ],
    ids=["write-error-continue", "silently-continue"],
)
def test_command_mode_fails_on_an_error_record_that_did_not_stop_the_fragment(box, first) -> None:
    # BG-02: the fragment goes on (the caller asked for that), but the verdict is still a failure.
    done = _guard(box, OK_MEMORY, [], [], ["-Command", f"{first}; cmd /c exit 0; Write-Output AFTER"])
    assert done.returncode == 1, done.stdout + done.stderr
    assert "AFTER" in done.stdout
    assert "BUILD_GUARD_COMMAND_FAILED label=build lastNativeExit=0 errors=1" in done.stderr
    assert "BUILD_FAILED_CONTINUE" in done.stderr
    assert not box["slot1"].exists() and not box["lock"].exists()


@pytest.mark.parametrize(
    "fragment",
    [
        "Get-Item -LiteralPath 'C:\\BUILD_GUARD_IGNORED-missing' -ErrorAction Ignore; cmd /c exit 0; Write-Output AFTER",
        "cmd /c \"echo warn 1>&2 & exit 0\"; cmd /c exit 0; Write-Output AFTER",
    ],
    ids=["error-action-ignore", "native-stderr-unmerged"],
)
def test_command_mode_does_not_invent_a_failure(box, fragment) -> None:
    done = _guard(box, OK_MEMORY, [], [], ["-Command", fragment])
    assert done.returncode == 0, done.stdout + done.stderr
    assert "AFTER" in done.stdout
    assert "BUILD_GUARD_COMMAND_FAILED" not in done.stderr
    assert not box["slot1"].exists() and not box["lock"].exists()


@pytest.mark.parametrize(
    "fragment, code, typed",
    [
        ("Write-Error 'BUILD_FAILED_EXIT' -ErrorAction Continue; cmd /c exit 0; exit $LASTEXITCODE", 1, True),
        ("Write-Error 'BUILD_FAILED_EXIT' -ErrorAction Continue; cmd /c exit 9", 9, True),
        ("cmd /c exit 0; exit 0", 0, False),
        ("cmd /c exit 7; exit $LASTEXITCODE", 7, False),
        ("cmd /c exit 0; exit 5", 5, False),
        ("& { Write-Error 'BUILD_FAILED_EXIT' -ErrorAction Continue; exit 0 }", 1, True),
        ("cmd /c exit 0; exit", 0, False),
        ("cmd /c exit 0; break", 1, True),
    ],
    ids=[
        "error-then-exit-lastexitcode",
        "error-then-native-9",
        "clean-explicit-exit-0",
        "native-7-then-exit-lastexitcode",
        "clean-explicit-exit-5",
        "error-then-exit-0-in-nested-block",
        "clean-bare-exit",
        "break-out-of-the-fragment",
    ],
)
def test_command_mode_adjudicates_every_way_out_of_the_fragment(box, fragment, code, typed) -> None:
    # BG-03 (sol r4): an 'exit' in the fragment used to end the guard before the collected error records
    # were judged, so a failed build read as 0. fable r4: an error record before a failing native command
    # was dropped from the verdict. Every way out now reaches one verdict: a non-zero code is kept, error
    # records add the typed line (and turn a zero code into 1), and the slot is released on every path.
    probe = f"Set-Content -LiteralPath '{box['dir'] / 'held.txt'}' -Value $(Test-Path -LiteralPath '{box['slot1']}'); "
    done = _guard(box, OK_MEMORY, [], [], ["-Command", probe + fragment])
    assert done.returncode == code, done.stdout + done.stderr
    typed_lines = [line for line in done.stderr.splitlines() if line.startswith("BUILD_GUARD_COMMAND_FAILED ")]
    assert bool(typed_lines) == typed, done.stderr
    if typed:
        assert f"exit={code} " in typed_lines[0]
        if "BUILD_FAILED_EXIT" in fragment:
            assert "errors=1 " in typed_lines[0] and "BUILD_FAILED_EXIT" in typed_lines[0]
    assert (box["dir"] / "held.txt").read_text(encoding="ascii").strip() == "True"
    assert not box["slot1"].exists() and not box["lock"].exists(), "the slot must be released on every way out of the fragment"


# BG-04 (sol r5): every way a native failure or error record can be observed and then masked, and where it
# is pinned. A native failure is observed from its NativeCommandExitException record (-ErrorVariable on the
# fragment collects it from any scope, caught or not); the verdict keeps a non-zero final code and turns a
# zero final code into the FIRST failing native code (reason=native-failure-overwritten).
#
#   masking shape                                  | pinned by
#   -----------------------------------------------+---------------------------------------------------------
#   later success overwrites LASTEXITCODE          | (l) caught-native-9-then-native-0
#   try/catch around the native command            | (l), (p) caught-native-9-alone (code kept, no typed line)
#   'exit $LASTEXITCODE' after the overwrite       | (m) caught-native-9-then-native-0-then-exit-lastexitcode
#   'return' out of the fragment                   | caught-native-9-then-native-0-then-return
#   pipeline to Out-Null                           | native-9-piped-to-out-null-then-native-0 (stops at 9),
#                                                  | caught-native-9-then-native-0-piped-to-out-null
#   '2>$null' on the native command                | (n) native-9-stderr-to-null-then-native-0 (stops at 9)
#   '& { }' child scope (also '. { }', a function) | caught-native-9-in-child-scope-then-native-0
#   $ErrorActionPreference = 'SilentlyContinue'    | silently-continue-native-9-then-native-0
#   $global:LASTEXITCODE reset / $Error.Clear()    | caught-native-9-then-lastexitcode-reset,
#                                                  | caught-native-9-then-error-clear-then-native-0
#   trap { continue }                              | trap-continue-native-9-then-native-0
#   a later failure or 'exit N' with its own code  | caught-native-9-then-native-7, caught-native-9-then-exit-5
#   no failure at all (no false failure)           | (o) native-0-then-native-0
#
# Non-promises (out of scope, one line each):
#   - '$?' reset: the guard never reads $?; it judges records and codes, which $? cannot change.
#   - $PSNativeCommandUseErrorActionPreference = $false, $ErrorActionPreference = 'Ignore', -ErrorAction
#     Ignore: the fragment tells PowerShell to keep no record, so only its final code is judged (the same
#     documented exemption as -ErrorAction Ignore since r3).
#   - Start-Job / Start-Process / another runspace: a failure in another process or runspace is not the
#     fragment's own; the fragment must check it (Receive-Job, -Wait -PassThru) and fail itself.
#   - a native failure inside dynamically built code that also exits ('[scriptblock]::Create("exit 4")'):
#     fails closed via=left with exit 1 (pinned by break-out-of-the-fragment in the test above).
@pytest.mark.parametrize(
    "fragment, code, reason",
    [
        ("try { cmd /c exit 9 } catch { Write-Output CAUGHT }; cmd /c exit 0", 9, "native-failure-overwritten"),
        ("try { cmd /c exit 9 } catch { Write-Output CAUGHT }; cmd /c exit 0; exit $LASTEXITCODE", 9,
         "native-failure-overwritten"),
        ("cmd /c exit 9 2>$null; cmd /c exit 0", 9, None),
        ("cmd /c exit 0; cmd /c exit 0", 0, None),
        ("try { cmd /c exit 9 } catch { }", 9, None),
        ("try { cmd /c exit 9 } catch { }; cmd /c exit 0; return", 9, "native-failure-overwritten"),
        ("cmd /c exit 9 | Out-Null; cmd /c exit 0", 9, None),
        ("try { cmd /c exit 9 } catch { }; cmd /c exit 0 | Out-Null", 9, "native-failure-overwritten"),
        ("& { try { cmd /c exit 9 } catch { } }; cmd /c exit 0", 9, "native-failure-overwritten"),
        ("$ErrorActionPreference = 'SilentlyContinue'; cmd /c exit 9; cmd /c exit 0", 9, "native-failure-overwritten"),
        ("try { cmd /c exit 9 } catch { }; $global:LASTEXITCODE = 0", 9, "native-failure-overwritten"),
        ("try { cmd /c exit 9 } catch { }; $Error.Clear(); cmd /c exit 0", 9, "native-failure-overwritten"),
        ("trap { continue }; cmd /c exit 9; cmd /c exit 0", 9, "native-failure-overwritten"),
        ("try { cmd /c exit 9 } catch { }; cmd /c exit 7", 7, "earlier-native-failure"),
        ("try { cmd /c exit 9 } catch { }; exit 5", 5, "earlier-native-failure"),
    ],
    ids=[
        "l-caught-native-9-then-native-0",
        "m-caught-native-9-then-native-0-then-exit-lastexitcode",
        "n-native-9-stderr-to-null-then-native-0",
        "o-native-0-then-native-0",
        "p-caught-native-9-alone",
        "caught-native-9-then-native-0-then-return",
        "native-9-piped-to-out-null-then-native-0",
        "caught-native-9-then-native-0-piped-to-out-null",
        "caught-native-9-in-child-scope-then-native-0",
        "silently-continue-native-9-then-native-0",
        "caught-native-9-then-lastexitcode-reset",
        "caught-native-9-then-error-clear-then-native-0",
        "trap-continue-native-9-then-native-0",
        "caught-native-9-then-native-7",
        "caught-native-9-then-exit-5",
    ],
)
def test_command_mode_never_lets_a_native_failure_be_masked(box, fragment, code, reason) -> None:
    # BG-04 (sol r5): a caught native failure followed by a native success read as 0. The first failing
    # native code now survives every masking shape in the table above, and the slot is released on each.
    probe = f"Set-Content -LiteralPath '{box['dir'] / 'held.txt'}' -Value $(Test-Path -LiteralPath '{box['slot1']}'); "
    done = _guard(box, OK_MEMORY, [], [], ["-Command", probe + fragment])
    assert done.returncode == code, done.stdout + done.stderr
    typed_lines = [line for line in done.stderr.splitlines() if line.startswith("BUILD_GUARD_COMMAND_FAILED ")]
    assert bool(typed_lines) == (reason is not None), done.stderr
    if reason is not None:
        assert f"exit={code} " in typed_lines[0] and f"reason={reason}: " in typed_lines[0], typed_lines[0]
        assert "exit code: 9" in typed_lines[0], "the typed line must name the masked native failure"
    if "CAUGHT" in fragment:
        assert "CAUGHT" in done.stdout, "the fragment's own catch still runs"
    assert (box["dir"] / "held.txt").read_text(encoding="ascii").strip() == "True"
    assert not box["slot1"].exists() and not box["lock"].exists(), "the slot must be released on every way out of the fragment"


def test_command_mode_without_a_command_is_a_usage_error(box) -> None:
    done = _guard(box, OK_MEMORY, [], [], [])
    assert done.returncode == 2
    assert not box["slot1"].exists() and not box["lock"].exists()


def test_library_mode_keeps_the_quoted_token_and_script_scope_results(box) -> None:
    driver = box["dir"] / "driver.ps1"
    driver.write_text(
        "param([string]$Guard, [string]$Echo, [string]$Py, [string]$Lock, [string]$Mem, [string]$Table)\n"
        ". $Guard -Library\n"
        "$opts = @{ LockPath = $Lock; MemoryProbeFile = $Mem; ProcessTableFile = $Table; HostLogicalProcessors = 32; PollSeconds = 0.2 }\n"
        # BUILD-SLOT-SCALE-TO-HOST-1: the slot held is build-slot-1.lock beside the -LockPath given.
        "$script:slotFile = [IO.Path]::Combine([IO.Path]::GetDirectoryName($Lock), 'build-slot-1.lock')\n"
        "Invoke-BuildGuard -Label 'lib-test' -Options $opts -Action {\n"
        "    param($Jobs)\n"
        "    $script:seen = $Jobs\n"
        "    $script:out = @(& $Py $Echo \"-j$Jobs\" 2>&1 | ForEach-Object { [string]$_ })\n"
        "    $script:rc = $LASTEXITCODE\n"
        "    $script:lockWhileBuilding = Test-Path -LiteralPath $script:slotFile\n"
        "}\n"
        "Write-Output \"seen=$seen rc=$rc held=$lockWhileBuilding out=$($out -join '|')\"\n"
        "Write-Output \"lockAfter=$((Test-Path -LiteralPath $script:slotFile) -or (Test-Path -LiteralPath $Lock))\"\n",
        encoding="ascii",
    )
    done = _ps(
        [
            "-File", str(driver),
            "-Guard", str(GUARD),
            "-Echo", str(box["argv_echo"]),
            "-Py", sys.executable,
            "-Lock", str(box["lock"]),
            "-Mem", _write_json(box["dir"] / "memory.json", OK_MEMORY),
            "-Table", _write_json(box["dir"] / "table.json", []),
        ]
    )
    assert done.returncode == 0, done.stdout + done.stderr
    assert "seen=4 rc=0 held=True out=ARGV=['-j4']" in done.stdout
    assert "lockAfter=False" in done.stdout


# --- the host-global slot ----------------------------------------------------------------------


def _write_lock(box: dict, owner_pid: int, start_ticks: int, expires_in_minutes: float) -> None:
    # .NET ticks of 'now' without a clock dependency on the guard: 0001-01-01 to 1970-01-01 plus epoch.
    now_ticks = 621355968000000000 + int(time.time() * 10_000_000)
    record = {
        "ownerPid": owner_pid,
        "startTicks": start_ticks,
        "startUtc": "test",
        "expiresTicks": now_ticks + int(expires_in_minutes * 60 * 10_000_000),
        "label": "seeded-test-lock",
        "host": "test",
    }
    box["lock"].write_text(json.dumps(record), encoding="ascii")


def _dead_pid() -> int:
    child = subprocess.Popen([sys.executable, "-c", "pass"])
    child.wait()
    return child.pid


def _run_with_slot(box: dict, extra: list = ()) -> subprocess.CompletedProcess:
    return _guard(box, OK_MEMORY, [], list(extra), ["-Command", _marker_command(box)])


def test_slot_is_held_while_building_and_gone_afterwards(box) -> None:
    # BUILD-SLOT-SCALE-TO-HOST-1: the slot is build-slot-<k>.lock beside -LockPath (k = 1 at N = 1); the legacy path is never written.
    slot = box["dir"] / "build-slot-1.lock"
    fragment = f"Write-Output \"held=$(Test-Path -LiteralPath '{slot}') legacy=$(Test-Path -LiteralPath '{box['lock']}')\""
    done = _guard(box, OK_MEMORY, [], [], ["-Command", fragment])
    assert done.returncode == 0, done.stdout + done.stderr
    assert "held=True legacy=False" in done.stdout
    assert not slot.exists() and not box["slot1"].exists() and not box["lock"].exists()


def test_release_leaves_a_successors_lock_alone(box) -> None:
    # A successor reclaimed the slot while this build ran (for example after expiry): its lock must survive.
    successor = json.dumps({"ownerPid": 1, "startTicks": 1, "expiresTicks": 1, "label": "successor"})
    slot = box["dir"] / "build-slot-1.lock"
    fragment = f"Set-Content -LiteralPath '{slot}' -Value '{successor}' -Encoding ascii -NoNewline"
    done = _guard(box, OK_MEMORY, [], [], ["-Command", fragment])
    assert done.returncode == 0, done.stdout + done.stderr
    assert slot.exists(), "release must never delete another owner's lock"
    assert json.loads(slot.read_text(encoding="ascii"))["label"] == "successor"


def test_release_reads_and_deletes_the_lock_under_the_slot_mutex(box) -> None:
    # BUILD-GUARD-RELEASE-RACE-1: while another process holds the slot mutex, release must wait, so a
    # contender reclaiming under the mutex can never have its fresh lock deleted by our late release.
    mutex = f"Local\\MLV-BuildGuardTest-{os.getpid()}-{time.time_ns()}"
    go, ready, result = (box["dir"] / n for n in ("go.txt", "ready.txt", "result.txt"))
    holder_script = box["dir"] / "holder.ps1"
    holder_script.write_text(
        "param([string]$Name, [string]$Lock, [string]$Go, [string]$Ready, [string]$Result)\n"
        "$deadline = (Get-Date).AddSeconds(60)\n"
        "while (-not (Test-Path -LiteralPath $Go)) { if ((Get-Date) -gt $deadline) { exit 5 }; Start-Sleep -Milliseconds 50 }\n"
        "$m = [System.Threading.Mutex]::new($false, $Name)\n"
        "if (-not $m.WaitOne(30000)) { exit 6 }\n"
        "Set-Content -LiteralPath $Ready -Value ok -Encoding ascii\n"
        "Start-Sleep -Milliseconds 1500\n"
        "Set-Content -LiteralPath $Result -Value \"lockWhileHeld=$(Test-Path -LiteralPath $Lock)\" -Encoding ascii\n"
        "$m.ReleaseMutex(); $m.Dispose()\n",
        encoding="ascii",
    )
    holder = subprocess.Popen(
        [PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-File", str(holder_script),
         "-Name", mutex, "-Lock", str(box["dir"] / "build-slot-1.lock"), "-Go", str(go), "-Ready", str(ready), "-Result", str(result)]
    )
    try:
        fragment = (
            f"Set-Content -LiteralPath '{go}' -Value go -Encoding ascii; $d = (Get-Date).AddSeconds(30); "
            f"while (-not (Test-Path -LiteralPath '{ready}') -and (Get-Date) -lt $d) {{ Start-Sleep -Milliseconds 50 }}"
        )
        done = _guard(box, OK_MEMORY, [], ["-MutexName", mutex], ["-Command", fragment])
        assert holder.wait(timeout=60) == 0
    finally:
        if holder.poll() is None:
            holder.kill()
            holder.wait()
    assert done.returncode == 0, done.stdout + done.stderr
    assert result.read_text(encoding="ascii").strip() == "lockWhileHeld=True", "release ran outside the mutex"
    assert not (box["dir"] / "build-slot-1.lock").exists(), "release must still delete our own lock once the mutex is free"


def test_reclaim_waits_for_the_slot_mutex(box) -> None:
    # BUILD-GUARD-TESTS-2-MUTEX-SERIALISATION: the read-check-reclaim-create runs under the slot mutex, so
    # while another process holds it, a stale lock must stay untouched and no build may start.
    mutex = f"Local\\MLV-BuildGuardTest-{os.getpid()}-{time.time_ns()}"
    ready, release, result = (box["dir"] / n for n in ("ready.txt", "release.txt", "result.txt"))
    _write_lock(box, _dead_pid(), 1, expires_in_minutes=60)
    holder_script = box["dir"] / "holder.ps1"
    holder_script.write_text(
        "param([string]$Name, [string]$Lock, [string]$Marker, [string]$Ready, [string]$Result)\n"
        "$m = [System.Threading.Mutex]::new($false, $Name)\n"
        "if (-not $m.WaitOne(30000)) { exit 6 }\n"
        "Set-Content -LiteralPath $Ready -Value ok -Encoding ascii\n"
        "Start-Sleep -Milliseconds 2500\n"
        "$label = (Get-Content -LiteralPath $Lock -Raw | ConvertFrom-Json).label\n"
        "Set-Content -LiteralPath $Result -Value \"label=$label ran=$(Test-Path -LiteralPath $Marker)\" -Encoding ascii\n"
        "$m.ReleaseMutex(); $m.Dispose()\n",
        encoding="ascii",
    )
    holder = subprocess.Popen(
        [PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-File", str(holder_script), "-Name", mutex,
         "-Lock", str(box["lock"]), "-Marker", str(box["marker"]), "-Ready", str(ready), "-Result", str(result)]
    )
    try:
        deadline = time.monotonic() + 60
        while not ready.exists():
            assert holder.poll() is None and time.monotonic() < deadline, "holder never took the mutex"
            time.sleep(0.05)
        done = _run_with_slot(box, ["-MutexName", mutex])
        assert holder.wait(timeout=60) == 0
    finally:
        if holder.poll() is None:
            holder.kill()
            holder.wait()
    assert result.read_text(encoding="ascii").strip() == "label=seeded-test-lock ran=False", "reclaim ran outside the mutex"
    assert done.returncode == 0, done.stdout + done.stderr
    assert "reclaiming stale build slot (owner-dead)" in done.stderr
    assert box["marker"].exists()
    assert not box["slot1"].exists() and not box["lock"].exists()


def test_two_contenders_for_one_stale_slot_admit_exactly_one_owner(box) -> None:
    # BUILD-GUARD-TESTS-2-MUTEX-SERIALISATION: both see the same dead-owner lock; one reclaims it and the
    # other must find the winner's fresh lock. The winner holds the slot until the loser has given up.
    _write_lock(box, _dead_pid(), 1, expires_in_minutes=60)
    release = box["dir"] / "release.txt"
    memory_file = _write_json(box["dir"] / "memory.json", OK_MEMORY)
    table_file = _write_json(box["dir"] / "table.json", [])
    mutex = f"Local\\MLV-BuildGuardTest-{os.getpid()}-{time.time_ns()}"
    contenders = []
    for n in (1, 2):
        fragment = (
            f"Set-Content -LiteralPath '{box['dir'] / f'admitted-{n}.txt'}' -Value ok -Encoding ascii; "
            f"$d = (Get-Date).AddSeconds(60); "
            f"while (-not (Test-Path -LiteralPath '{release}') -and (Get-Date) -lt $d) {{ Start-Sleep -Milliseconds 50 }}"
        )
        contenders.append(subprocess.Popen(
            [PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-File", str(GUARD),
             "-HostLogicalProcessors", "32", "-MemoryProbeFile", memory_file, "-ProcessTableFile", table_file, "-LockPath", str(box["lock"]),
             "-ExemptLogPath", str(box["exempt_log"]), "-MutexName", mutex, *FAST, "-DeadlineMinutes", "0.1",
             "-Command", fragment],
            stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, env=_env(),
        ))
    try:
        deadline = time.monotonic() + 60
        while all(c.poll() is None for c in contenders):
            assert time.monotonic() < deadline, "neither contender gave up"
            time.sleep(0.05)
        release.write_text("go", encoding="ascii")
        outs = [c.communicate(timeout=60) for c in contenders]
    finally:
        for c in contenders:
            if c.poll() is None:
                c.kill()
                c.wait()
    codes = sorted(c.returncode for c in contenders)
    assert codes == [0, 3], outs
    admitted = [n for n in (1, 2) if (box["dir"] / f"admitted-{n}.txt").exists()]
    assert len(admitted) == 1, outs
    assert sum("BUILD_SLOT_BUSY" in out for out, _ in outs) == 1, outs
    assert not box["slot1"].exists() and not box["lock"].exists()


def test_stale_lock_with_a_dead_owner_is_reclaimed(box) -> None:
    _write_lock(box, _dead_pid(), 1, expires_in_minutes=60)
    done = _run_with_slot(box)
    assert done.returncode == 0, done.stdout + done.stderr
    assert "reclaiming stale build slot (owner-dead)" in done.stderr
    assert box["marker"].exists()
    assert not box["slot1"].exists() and not box["lock"].exists()


def test_expired_lock_is_reclaimed_even_when_its_owner_pid_is_alive(box) -> None:
    _write_lock(box, os.getpid(), 1, expires_in_minutes=-1)
    done = _run_with_slot(box)
    assert done.returncode == 0, done.stdout + done.stderr
    assert "reclaiming stale build slot (expired)" in done.stderr
    assert box["marker"].exists()


def test_reused_pid_with_a_different_start_time_does_not_hold_the_slot(box) -> None:
    # os.getpid() is alive, but the recorded start time is from another process that once had this pid.
    _write_lock(box, os.getpid(), 1, expires_in_minutes=60)
    done = _run_with_slot(box)
    assert done.returncode == 0, done.stdout + done.stderr
    assert "reclaiming stale build slot (owner-dead)" in done.stderr


def test_unreadable_old_lock_is_reclaimed_but_a_fresh_one_is_not(box) -> None:
    box["lock"].write_text("", encoding="ascii")
    fresh = _run_with_slot(box, [*FAST, "-DeadlineMinutes", "0.03"])
    assert fresh.returncode == 3, fresh.stdout + fresh.stderr
    assert "BUILD_SLOT_BUSY" in fresh.stdout
    old = time.time() - 600
    os.utime(box["lock"], (old, old))
    stale = _run_with_slot(box)
    assert stale.returncode == 0, stale.stdout + stale.stderr
    assert "reclaiming stale build slot (unreadable)" in stale.stderr


def test_live_unexpired_lock_blocks_the_build_with_slot_busy(box) -> None:
    holder = subprocess.Popen([PWSH, "-NoLogo", "-NoProfile", "-Command", "Start-Sleep -Seconds 120"])
    try:
        probe = _ps(
            ["-Command", f"(Get-Process -Id {holder.pid}).StartTime.ToUniversalTime().Ticks"]
        )
        assert probe.returncode == 0, probe.stderr
        _write_lock(box, holder.pid, int(probe.stdout.strip()), expires_in_minutes=60)
        done = _run_with_slot(box, [*FAST, "-DeadlineMinutes", "0.03"])
        assert done.returncode == 3, done.stdout + done.stderr
        assert "BUILD_SLOT_BUSY" in done.stdout
        assert f"pid={holder.pid}" in done.stdout
        assert not box["marker"].exists(), "a build must not start while another holds the slot"
        assert box["lock"].exists(), "a live owner's lock must survive a refused contender"
    finally:
        holder.kill()
        holder.wait()


# --- N build slots (BUILD-SLOT-SCALE-TO-HOST-1) ------------------------------------------------
# Owner order 2026-12-03: the one host-global slot serialised every product compile on a 32-thread, ~94 GB host. The guard now
# holds N slots, build-slot-<k>.lock beside -LockPath, N = max(1, min(floor(procs / 8), floor(free GB / per-build floor))) or an
# explicit -BuildSlots / MLV_BUILD_SLOTS in 1..8. A live legacy build-slot.lock (an older guard) counts as one slot in use.
# Every case reads injected processors and memory, never the host, and is bounded by _ps's timeout or its own.

NO_SLOT_PIN = {"MLV_BUILD_SLOTS": None}
BIG_MEMORY = [{"freePhysGB": 94, "freeCommitGB": 60}]  # memory for 8 slots of 6 GB, so only the case under test binds N


def _slot_lock(box: dict, k: int) -> Path:
    return box["dir"] / f"build-slot-{k}.lock"


def _live_holder() -> tuple:
    holder = subprocess.Popen([PWSH, "-NoLogo", "-NoProfile", "-Command", "Start-Sleep -Seconds 120"])
    probe = _ps(["-Command", f"(Get-Process -Id {holder.pid}).StartTime.ToUniversalTime().Ticks"])
    assert probe.returncode == 0, probe.stderr
    return holder, int(probe.stdout.strip())


def _seed_lock(path: Path, owner_pid: int, start_ticks: int, expires_in_minutes: float = 60, label: str = "seeded-slot") -> None:
    now_ticks = 621355968000000000 + int(time.time() * 10_000_000)
    path.write_text(json.dumps({"ownerPid": owner_pid, "startTicks": start_ticks, "startUtc": "test",
                                "expiresTicks": now_ticks + int(expires_in_minutes * 60 * 10_000_000),
                                "label": label, "host": "test"}), encoding="ascii")


def _admitted_line(done: subprocess.CompletedProcess) -> str:
    return next((l for l in done.stderr.splitlines() if "[build-guard] admitted label=" in l), "")


def _private_mutex(box: dict) -> list:
    # r4: a test that expects a typed BUSY inside a ~2 s deadline gets its own slot mutex: the default Global\MLV-BuildGuardSlot is shared
    # by every guard on the host, so a parallel chunk run (or a live lane) made it read heldBy=[acquire-mutex-busy] instead of the holder.
    return ["-MutexName", f"Local\\MLV-BuildGuardTest-r4-{os.getpid()}-{abs(hash(str(box['dir'])))}"]


def _slots_of(done: subprocess.CompletedProcess) -> int:
    m = re.search(r" slots=(\d+) ", _admitted_line(done) + " ")
    assert m, done.stdout + done.stderr
    return int(m.group(1))


@pytest.mark.parametrize(
    "procs, free, expected",
    [
        (32, 10, 1),    # floor(10 / 6) = 1
        (32, 13, 2),    # memory binds: floor(13 / 6) = 2
        (32, 46, 4),    # threads bind: floor(32 / 8) = 4 (the measured 2026-12-03 host)
        (16, 46, 2),
        (8, 94, 1),
        (4, 94, 1),     # never below one
        (64, 94, 8),
        (128, 400, 8),  # never above eight
    ],
)
def test_n_slots_is_computed_from_injected_processors_and_memory(box, procs, free, expected) -> None:
    done = _print_jobs(box, [{"freePhysGB": free, "freeCommitGB": 40}], [], ["-HostLogicalProcessors", str(procs)], env_extra=NO_SLOT_PIN)
    assert done.returncode == 0, done.stdout + done.stderr
    assert _slots_of(done) == expected, _admitted_line(done)
    assert "slotBasis=computed" in _admitted_line(done)


@pytest.mark.parametrize(
    "param, env, expected, basis",
    [
        ("3", None, 3, "override"),
        (None, "5", 5, "override"),
        ("2", "7", 2, "override"),   # the parameter outranks the environment
        ("8", None, 8, "override"),
        ("1", None, 1, "override"),
    ],
)
def test_n_slots_override_from_parameter_or_environment(box, param, env, expected, basis) -> None:
    extra = ["-HostLogicalProcessors", "32"] + (["-BuildSlots", param] if param is not None else [])
    done = _print_jobs(box, [{"freePhysGB": 94, "freeCommitGB": 40}], [], extra, env_extra={"MLV_BUILD_SLOTS": env})
    assert done.returncode == 0, done.stdout + done.stderr
    assert _slots_of(done) == expected, _admitted_line(done)
    assert f"slotBasis={basis}" in _admitted_line(done)
    assert "BUILD_SLOTS_OVERRIDE_REFUSED" not in done.stderr


@pytest.mark.parametrize("source", ["param", "env"])
@pytest.mark.parametrize("value", ["0", "9", "-1", "2.5", "abc", "1e1", "99999999999", "3 4"])
def test_n_slots_override_out_of_range_or_not_an_integer_fails_closed_to_computed(box, source, value) -> None:
    extra = ["-HostLogicalProcessors", "32"] + (["-BuildSlots", value] if source == "param" else [])
    env = {"MLV_BUILD_SLOTS": value if source == "env" else None}
    done = _print_jobs(box, [{"freePhysGB": 13, "freeCommitGB": 40}], [], extra, env_extra=env)
    assert done.returncode == 0, done.stdout + done.stderr
    assert _slots_of(done) == 2, "fails closed to the computed N (32 procs, 13 GB): " + _admitted_line(done)
    assert "slotBasis=computed" in _admitted_line(done)
    refused = [l for l in done.stderr.splitlines() if "BUILD_SLOTS_OVERRIDE_REFUSED" in l]
    assert len(refused) == 1, done.stderr
    assert f"source={source}" in refused[0] and "range=1..8" in refused[0] and "using=computed" in refused[0], refused[0]


def test_n_slots_a_refused_parameter_does_not_fall_through_to_the_environment(box) -> None:
    done = _print_jobs(box, [{"freePhysGB": 13, "freeCommitGB": 40}], [], ["-HostLogicalProcessors", "32", "-BuildSlots", "0"],
                       env_extra={"MLV_BUILD_SLOTS": "6"})
    assert _slots_of(done) == 2, _admitted_line(done)


@pytest.mark.parametrize(
    "slots_env, free, peers, expected",
    [
        ("1", 46, [], "-j16"),   # one slot: the single-build count, unchanged
        ("2", 46, [], "-j8"),    # threads 16, memory floor(23 / 2.5) = 9, cap 16 / 2 = 8
        ("4", 46, [], "-j4"),    # threads 8, memory floor(11.5 / 2.5) = 4, cap 4
        ("8", 94, [], "-j2"),    # threads 4, memory 4, cap 2
        (None, 46, [], "-j4"),   # computed N = 4 on the measured host
        ("2", 46, "peer", "-j8"),  # with N > 1 the share is already divided: a live peer does not halve it again
        ("1", 46, "peer", "-j8"),  # with N = 1 a live peer halves, as before
    ],
)
def test_n_slots_per_build_job_count_is_the_host_share_divided_by_n(box, slots_env, free, peers, expected) -> None:
    table = [_row(4242, "cc1plus.exe")] if peers == "peer" else []
    done = _print_jobs(box, [{"freePhysGB": free, "freeCommitGB": 60}], table, ["-HostLogicalProcessors", "32"],
                       env_extra={"MLV_BUILD_SLOTS": slots_env})
    assert done.returncode == 0, done.stdout + done.stderr
    assert done.stdout.strip() == expected, _admitted_line(done)


def _hold_fragment(box: dict, n: int, release: Path) -> str:
    return (
        f"Set-Content -LiteralPath '{box['dir'] / f'admitted-{n}.txt'}' -Value ok -Encoding ascii; "
        f"$d = (Get-Date).AddSeconds(45); "
        f"while (-not (Test-Path -LiteralPath '{release}') -and (Get-Date) -lt $d) {{ Start-Sleep -Milliseconds 50 }}"
    )


def _start_guard(box: dict, fragment: str, mutex: str, memory_file: str, table_file: str, extra=(), env_extra=None) -> subprocess.Popen:
    return subprocess.Popen(
        [PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-File", str(GUARD),
         "-HostLogicalProcessors", "32", "-MemoryProbeFile", memory_file, "-ProcessTableFile", table_file, "-LockPath", str(box["lock"]),
         "-ExemptLogPath", str(box["exempt_log"]), "-MutexName", mutex, *FAST, *extra, "-Command", fragment],
        stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, env=_env(extra=env_extra),
    )


def test_n_slots_two_concurrent_builds_are_both_admitted_when_n_is_two(box) -> None:
    release = box["dir"] / "release.txt"
    memory_file = _write_json(box["dir"] / "memory.json", [{"freePhysGB": 13, "freeCommitGB": 40}])  # computed N = 2
    table_file = _write_json(box["dir"] / "table.json", [])
    mutex = f"Local\\MLV-BuildGuardTest-{os.getpid()}-{time.time_ns()}"
    guards = [_start_guard(box, _hold_fragment(box, n, release), mutex, memory_file, table_file, ["-DeadlineMinutes", "0.5"], NO_SLOT_PIN)
              for n in (1, 2)]
    try:
        deadline = time.monotonic() + 60
        while not all((box["dir"] / f"admitted-{n}.txt").exists() for n in (1, 2)):
            assert time.monotonic() < deadline and all(g.poll() is None for g in guards), \
                [g.communicate(timeout=30) if g.poll() is not None else "running" for g in guards]
            time.sleep(0.05)
        # Both hold a slot at the same time, each its own lock file.
        assert _slot_lock(box, 1).exists() and _slot_lock(box, 2).exists()
        assert not box["lock"].exists(), "the legacy lock is never written by an N-slot guard"
        release.write_text("go", encoding="ascii")
        outs = [g.communicate(timeout=60) for g in guards]
    finally:
        for g in guards:
            if g.poll() is None:
                g.kill()
                g.wait()
    assert [g.returncode for g in guards] == [0, 0], outs
    indexes = sorted(re.search(r"slotIndex=(\d+)", err).group(1) for _, err in outs)
    assert indexes == ["1", "2"], outs
    assert not _slot_lock(box, 1).exists() and not _slot_lock(box, 2).exists(), "each slot is released in finally"


def test_n_slots_a_third_build_is_refused_slot_busy_when_n_is_two(box) -> None:
    release = box["dir"] / "release.txt"
    memory_file = _write_json(box["dir"] / "memory.json", [{"freePhysGB": 13, "freeCommitGB": 40}])
    table_file = _write_json(box["dir"] / "table.json", [])
    mutex = f"Local\\MLV-BuildGuardTest-{os.getpid()}-{time.time_ns()}"
    guards = [_start_guard(box, _hold_fragment(box, n, release), mutex, memory_file, table_file, ["-DeadlineMinutes", "0.5"], NO_SLOT_PIN)
              for n in (1, 2)]
    try:
        deadline = time.monotonic() + 60
        while not all((box["dir"] / f"admitted-{n}.txt").exists() for n in (1, 2)):
            assert time.monotonic() < deadline and all(g.poll() is None for g in guards), "the two holders were not both admitted"
            time.sleep(0.05)
        third = _guard(box, [{"freePhysGB": 13, "freeCommitGB": 40}], [], ["-MutexName", mutex, *FAST, "-DeadlineMinutes", "0.03"],
                       ["-Command", _marker_command(box)], env_extra=NO_SLOT_PIN)
        release.write_text("go", encoding="ascii")
        outs = [g.communicate(timeout=60) for g in guards]
    finally:
        for g in guards:
            if g.poll() is None:
                g.kill()
                g.wait()
    assert third.returncode == 3, third.stdout + third.stderr
    assert "BUILD_SLOT_BUSY" in third.stdout
    assert "slot1" in third.stdout and "slot2" in third.stdout, third.stdout
    assert not box["marker"].exists(), "the third build must not run"
    assert [g.returncode for g in guards] == [0, 0], outs


def test_n_slots_seeded_live_slot_locks_fill_n_and_refuse(box) -> None:
    holder, ticks = _live_holder()
    try:
        # r4: the holders record the N they took their share at (3); a record without one is an unknown N and limits the count to 1.
        _seed_slots_record(_slot_lock(box, 1), holder.pid, ticks, 3)
        _seed_slots_record(_slot_lock(box, 2), holder.pid, ticks, 3)
        done = _guard(box, BIG_MEMORY, [], [*FAST, "-DeadlineMinutes", "0.03", "-BuildSlots", "2"], ["-Command", _marker_command(box)])
        assert done.returncode == 3, done.stdout + done.stderr
        assert "BUILD_SLOT_BUSY" in done.stdout and f"pid={holder.pid}" in done.stdout
        assert not box["marker"].exists()
        assert _slot_lock(box, 1).exists() and _slot_lock(box, 2).exists(), "live owners' locks survive a refused contender"
        # One more slot admits it, in slot 3.
        fragment = f"Write-Output \"held3=$(Test-Path -LiteralPath '{_slot_lock(box, 3)}')\""
        ok = _guard(box, BIG_MEMORY, [], ["-BuildSlots", "3"], ["-Command", fragment])
        assert ok.returncode == 0, ok.stdout + ok.stderr
        assert "held3=True" in ok.stdout and "slotIndex=3" in _admitted_line(ok)
        assert not _slot_lock(box, 3).exists()
    finally:
        holder.kill()
        holder.wait()


def test_n_slots_a_slot_above_n_held_by_a_wider_guard_still_counts(box) -> None:
    # A guard that computed N = 4 holds slot 4; this one computes N = 2: slot 4 is one in use, slot 1 is free, so it is admitted.
    holder, ticks = _live_holder()
    try:
        # r4: the wider guard recorded its N (4); a record without one is an unknown N and limits the count to 1.
        _seed_slots_record(_slot_lock(box, 4), holder.pid, ticks, 4)
        ok = _guard(box, BIG_MEMORY, [], ["-BuildSlots", "2"], ["-Command", "cmd /c exit 0"])
        assert ok.returncode == 0, ok.stdout + ok.stderr
        assert "slotIndex=1" in _admitted_line(ok)
        _seed_slots_record(_slot_lock(box, 1), holder.pid, ticks, 4)
        busy = _guard(box, BIG_MEMORY, [], [*FAST, "-DeadlineMinutes", "0.03", "-BuildSlots", "2"], ["-Command", _marker_command(box)])
        assert busy.returncode == 3 and "BUILD_SLOT_BUSY" in busy.stdout, busy.stdout + busy.stderr
        assert "slot4" in busy.stdout, busy.stdout
    finally:
        holder.kill()
        holder.wait()


def test_n_slots_a_live_legacy_lock_limits_n_to_one_and_the_newcomer_waits(box) -> None:
    # r4 sol B1 (was: a live legacy lock counted as one slot in use and an N = 2 or 3 build joined it). An older guard's record has no N,
    # and that guard may have taken the whole host share (-j16 with no compiler peer), so a divided-share build beside it over-commits
    # the host: the legacy holder limits the count to ONE, like a numbered slot whose record cannot be read.
    holder, ticks = _live_holder()
    try:
        _write_lock(box, holder.pid, ticks, expires_in_minutes=60)
        for slots in ("2", "3"):
            busy = _guard(box, BIG_MEMORY, [], [*FAST, *_private_mutex(box), "-DeadlineMinutes", "0.03", "-BuildSlots", slots], ["-Command", _marker_command(box)])
            assert busy.returncode == 3 and "BUILD_SLOT_BUSY" in busy.stdout, busy.stdout + busy.stderr
            assert "1 of 1 slots in use" in busy.stdout, busy.stdout
            assert "legacy" in busy.stdout and f"pid={holder.pid}" in busy.stdout, busy.stdout
            assert not box["marker"].exists(), "nothing runs beside a live legacy holder"
            assert not any(box["dir"].glob("build-slot-?.lock")), "no numbered slot is taken beside a live legacy holder"
        assert box["lock"].exists(), "a live legacy lock is never removed"
    finally:
        holder.kill()
        holder.wait()


def test_r4_sol_b1_repro_32_procs_46gb_count_3_a_live_legacy_j16_holder_makes_the_newcomer_wait(box) -> None:
    # The reviewer's literal input: 32 processors, 46 GB free, canonical count 3, a live legacy -j16 holder. Before: slot 1 and -j5 beside
    # the legacy holder (21 jobs, 52.5 GB budgeted against 46 GB). After: wait.
    holder, ticks = _live_holder()
    try:
        _write_lock(box, holder.pid, ticks, expires_in_minutes=60)
        busy = _heavy(box, "run", [*FAST, *_private_mutex(box), "-DeadlineMinutes", "0.03", "-Command", _marker_command(box)],
                      extra={**_reg(user="3"), "MLV_BUILD_SLOTS": None}, memory=[{"freePhysGB": 46, "freeCommitGB": 60}])
        assert busy.returncode == 3 and "BUILD_SLOT_BUSY" in busy.stdout, busy.stdout + busy.stderr
        assert "1 of 1 slots in use" in busy.stdout and "legacy" in busy.stdout, busy.stdout
        assert not box["marker"].exists()
    finally:
        holder.kill()
        holder.wait()


def test_n_slots_an_expired_legacy_lock_does_not_count(box) -> None:
    _write_lock(box, os.getpid(), 1, expires_in_minutes=-1)
    holder, ticks = _live_holder()
    try:
        _seed_slots_record(_slot_lock(box, 1), holder.pid, ticks, 2)   # r4: a holder that recorded its N (an unknown N limits the count to 1)
        ok = _guard(box, BIG_MEMORY, [], ["-BuildSlots", "2"], ["-Command", "cmd /c exit 0"])
        assert ok.returncode == 0, ok.stdout + ok.stderr
        assert "slotIndex=2" in _admitted_line(ok)
    finally:
        holder.kill()
        holder.wait()


def test_n_slots_a_stale_slot_lock_is_reclaimed_per_slot(box) -> None:
    _seed_lock(_slot_lock(box, 1), _dead_pid(), 1)
    done = _guard(box, BIG_MEMORY, [], ["-BuildSlots", "2"], ["-Command", _marker_command(box)])
    assert done.returncode == 0, done.stdout + done.stderr
    assert f"reclaiming stale build slot (owner-dead): {_slot_lock(box, 1)}" in done.stderr
    assert "slotIndex=1" in _admitted_line(done)
    assert box["marker"].exists() and not _slot_lock(box, 1).exists()


def _seed_slots_record(path: Path, owner_pid: int, start_ticks: int, slots, expires_ticks: int = None) -> None:
    now_ticks = 621355968000000000 + int(time.time() * 10_000_000)
    rec = {"ownerPid": owner_pid, "startTicks": start_ticks, "startUtc": "test",
           "expiresTicks": now_ticks + 60 * 60 * 10_000_000 if expires_ticks is None else expires_ticks,
           "label": "seeded-slot", "host": "test"}
    if slots is not None:
        rec["slots"] = slots
    path.write_text(json.dumps(rec), encoding="ascii")


def test_n_slots_adversary_a1_a_holder_that_took_the_whole_share_admits_nobody_beside_it(box) -> None:
    # d060c362-A1: A ran at N = 1 (16 jobs); B at N = 2 must not join it, or the host runs 24 jobs.
    holder, ticks = _live_holder()
    try:
        _seed_slots_record(_slot_lock(box, 1), holder.pid, ticks, 1)
        busy = _guard(box, BIG_MEMORY, [], [*FAST, "-DeadlineMinutes", "0.03", "-BuildSlots", "2"], ["-Command", _marker_command(box)])
        assert busy.returncode == 3 and "BUILD_SLOT_BUSY" in busy.stdout, busy.stdout + busy.stderr
        assert "1 of 1 slots in use" in busy.stdout, busy.stdout
        assert not box["marker"].exists()
        # A holder that divided by 2 admits one more.
        _seed_slots_record(_slot_lock(box, 1), holder.pid, ticks, 2)
        ok = _guard(box, BIG_MEMORY, [], ["-BuildSlots", "2"], ["-Command", "cmd /c exit 0"])
        assert ok.returncode == 0 and "slotIndex=2" in _admitted_line(ok), ok.stdout + ok.stderr
    finally:
        holder.kill()
        holder.wait()


def test_n_slots_adversary_a1_the_slot_record_carries_its_n(box) -> None:
    fragment = f"Write-Output (Get-Content -LiteralPath '{_slot_lock(box, 1)}' -Raw)"
    done = _guard(box, BIG_MEMORY, [], ["-BuildSlots", "3"], ["-Command", fragment])
    assert done.returncode == 0, done.stdout + done.stderr
    assert json.loads(done.stdout.strip().splitlines()[-1])["slots"] == 3


@pytest.mark.parametrize("free, override, expected", [(10, "8", 1), (13, "8", 2), (46, "8", 7), (94, "8", 8)])
def test_n_slots_adversary_a2_an_override_never_goes_past_the_memory_bound(box, free, override, expected) -> None:
    done = _print_jobs(box, [{"freePhysGB": free, "freeCommitGB": 60}], [], ["-HostLogicalProcessors", "32", "-BuildSlots", override])
    assert done.returncode == 0, done.stdout + done.stderr
    assert _slots_of(done) == expected, _admitted_line(done)
    if expected < int(override):
        assert "slotBasis=override-memory-capped" in _admitted_line(done)
    # Each build's share keeps the per-job budget: N x jobs x 2.5 GB never exceeds the free memory sampled (jobs >= 2 floor aside).
    jobs = int(done.stdout.strip()[2:])
    assert expected * jobs * 2.5 <= max(free, expected * 2 * 2.5), _admitted_line(done)


def test_n_slots_adversary_a3_a_slot_record_with_an_out_of_range_expiry_is_a_held_slot_not_a_guard_error(box) -> None:
    holder, ticks = _live_holder()
    try:
        _seed_slots_record(_slot_lock(box, 8), holder.pid, ticks, None, expires_ticks=9223372036854775807)
        done = _guard(box, OK_MEMORY, [], [*FAST, *_private_mutex(box), "-DeadlineMinutes", "0.03", "-BuildSlots", "1"], ["-Command", "cmd /c exit 0"])
        assert done.returncode == 3, done.stdout + done.stderr
        assert "BUILD_GUARD_ERROR" not in done.stdout and "BUILD_SLOT_BUSY" in done.stdout, done.stdout
        assert "expiresUtc=unreadable" in done.stdout, done.stdout
        # The legacy lock with the same record is read the same way.
        _slot_lock(box, 8).unlink()
        _seed_slots_record(box["lock"], holder.pid, ticks, None, expires_ticks=9223372036854775807)
        legacy = _guard(box, OK_MEMORY, [], [*FAST, *_private_mutex(box), "-DeadlineMinutes", "0.03"], ["-Command", "cmd /c exit 0"])
        assert legacy.returncode == 3 and "BUILD_GUARD_ERROR" not in legacy.stdout, legacy.stdout + legacy.stderr
    finally:
        holder.kill()
        holder.wait()


def test_n_slots_adversary2_a1_a_build_under_the_one_slot_machine_heavy_slot_runs_at_n_1(box) -> None:
    # 4921c603-A1: with a canonical heavy-slot count of 1 (absent in the registry seam, _env's default) heavy-slot is one slot for
    # every build, taken before the build slot, so builds are serial there; dividing by a computed N = 4 gave the one build that runs
    # 4 jobs instead of 16. r2: the cap is the canonical count, here 1.
    done = _heavy(box, "run", ["-Command", "cmd /c exit 0"], extra={"MLV_BUILD_SLOTS": None}, memory=BIG_MEMORY)
    assert done.returncode == 0, done.stdout + done.stderr
    line = _admitted_line(done)
    assert "slots=1 slotBasis=heavy-slot-count:1:none+computed" in line and "jobs=16" in line, line
    over = _heavy(box, "run", ["-Command", "cmd /c exit 0", "-BuildSlots", "4"], memory=BIG_MEMORY, extra={"MLV_BUILD_SLOTS": None})
    assert "slots=1 slotBasis=heavy-slot-count:1:none+override" in _admitted_line(over), over.stdout + over.stderr


def test_n_slots_adversary2_a1_print_jobs_answers_for_a_build_under_the_heavy_slot(box) -> None:
    done = _print_jobs(box, BIG_MEMORY, [], ["-HostLogicalProcessors", "32"], env_extra={"MLV_BUILD_SLOTS": None, "MLV_HEAVY_SLOT_CMD": str(HEAVY_STUB)})
    assert done.returncode == 0 and done.stdout.strip() == "-j16", done.stdout + done.stderr
    assert "slots=1 slotBasis=heavy-slot-count:1:none+computed" in _admitted_line(done)
    # Without a usable heavy-slot (fail open) the computed N applies.
    open_ = _print_jobs(box, BIG_MEMORY, [], ["-HostLogicalProcessors", "32"], env_extra=NO_SLOT_PIN)
    assert "slots=4 slotBasis=computed" in _admitted_line(open_), open_.stderr


# --- BUILD-SLOT-SCALE-TO-HOST-1 r2: the canonical heavy-slot count ------------------------------------------------------------
# The hub set HEAVY_SLOT_COUNT=3 at user scope (ledger 2026-12-01T17:48:34Z), so heavy-slot admits three units, but every guarded
# build stayed on slot 0: the guard stripped the count (heavy-slot's default 1) and forced N = 1. The guard still strips every
# INHERITED HEAVY_SLOT_* variable, and now gives heavy-slot the count read fresh from the registry (Machine scope first, then User;
# a whole number 1..16; anything else, or absent, is 1), never from its own environment, and caps N at that count
# (slotBasis=heavy-slot-count:<n>:<scope>+<the other basis>).


def _reg(machine=None, user=None) -> dict:
    return {"MLV_BUILD_GUARD_TEST_HEAVY_SLOT_REG": json.dumps({"Machine": machine, "User": user})}


def test_r2_a_registry_count_of_3_reaches_heavy_slot_and_caps_n_at_3(box) -> None:
    done = _heavy(box, "run", ["-Command", "cmd /c exit 0"], extra={**_reg(user="3"), "MLV_BUILD_SLOTS": None}, memory=BIG_MEMORY)
    assert done.returncode == 0, done.stdout + done.stderr
    [call] = _stub_calls(box)
    assert call["slotEnv"]["count"] == "3", call["slotEnv"]
    line = _admitted_line(done)
    # Computed N is 4 (32 procs / 8, 94 GB / 6); the count caps it at 3, and the host share is divided by 3:
    # threads floor(32 / 3) = 10, memory floor(94 / 3 / 2.5) = 12, cap max(2, floor(16 / 3)) = 5.
    assert " slots=3 slotBasis=heavy-slot-count:3:user+computed " in line + " ", line
    assert "jobs=5 " in line, line


def test_r2_the_count_caps_an_override_and_memory_still_caps_the_count(box) -> None:
    over = _heavy(box, "run", ["-Command", "cmd /c exit 0", "-BuildSlots", "8"], extra={**_reg(user="3"), "MLV_BUILD_SLOTS": None},
                  memory=BIG_MEMORY)
    assert over.returncode == 0, over.stdout + over.stderr
    assert " slots=3 slotBasis=heavy-slot-count:3:user+override " in _admitted_line(over) + " ", _admitted_line(over)
    # 13 GB free: the memory bound (floor(13 / 6) = 2) is below the count, so N = 2 and both caps are named.
    low = _heavy(box, "run", ["-Command", "cmd /c exit 0"], extra={**_reg(user="3"), "MLV_BUILD_SLOTS": None},
                 memory=[{"freePhysGB": 13, "freeCommitGB": 60}])
    assert low.returncode == 0, low.stdout + low.stderr
    assert " slots=2 slotBasis=heavy-slot-count:3:user+computed " in _admitted_line(low) + " ", _admitted_line(low)


def test_r2_print_jobs_answers_with_the_canonical_count(box) -> None:
    done = _print_jobs(box, BIG_MEMORY, [], ["-HostLogicalProcessors", "32"],
                       env_extra={**_reg(machine="2"), "MLV_BUILD_SLOTS": None, "MLV_HEAVY_SLOT_CMD": str(HEAVY_STUB)})
    assert done.returncode == 0 and done.stdout.strip() == "-j8", done.stdout + done.stderr
    assert " slots=2 slotBasis=heavy-slot-count:2:machine+computed " in _admitted_line(done) + " ", _admitted_line(done)


@pytest.mark.parametrize("machine, user, count, scope", [
    (None, "1", "1", "user"), (None, "3", "3", "user"), ("1", None, "1", "machine"), ("3", None, "3", "machine"),
    # Machine scope first: a machine value decides even when the user value differs.
    ("1", "3", "1", "machine"), ("3", "1", "3", "machine"), (" 16 ", None, "16", "machine"), ("03", None, "3", "machine"),
])
def test_r2_an_inherited_count_is_ignored_and_the_registry_decides(box, machine, user, count, scope) -> None:
    done = _heavy(box, "run", ["-Command", "cmd /c exit 0", "-BuildSlots", "1"],
                  extra={**_reg(machine=machine, user=user), "HEAVY_SLOT_COUNT": "2"}, memory=BIG_MEMORY)
    assert done.returncode == 0, done.stdout + done.stderr
    [call] = _stub_calls(box)
    assert call["slotEnv"]["count"] == count, call["slotEnv"]
    assert f"slotBasis=heavy-slot-count:{count}:{scope}+" in _admitted_line(done), _admitted_line(done)


@pytest.mark.parametrize("machine, user, scope", [
    (None, None, "none"), (None, "", "none"), (None, "   ", "none"), ("", None, "none"),
    (None, "0", "user-invalid"), (None, "17", "user-invalid"), (None, "abc", "user-invalid"), (None, "3.0", "user-invalid"),
    (None, "+3", "user-invalid"), (None, "-1", "user-invalid"), (None, "0x3", "user-invalid"), (None, "3 3", "user-invalid"),
    (None, "99999999999999999999", "user-invalid"), (None, "٣", "user-invalid"), (None, "３", "user-invalid"),
    # A machine value that is not a count fails closed to 1; it never falls through to a valid user value.
    ("garbage", "3", "machine-invalid"), ("0", "3", "machine-invalid"), ("17", "3", "machine-invalid"),
])
def test_r2_a_count_that_is_absent_or_not_a_whole_number_1_to_16_is_1(box, machine, user, scope) -> None:
    done = _heavy(box, "run", ["-Command", "cmd /c exit 0"],
                  extra={**_reg(machine=machine, user=user), "HEAVY_SLOT_COUNT": "3", "MLV_BUILD_SLOTS": None}, memory=BIG_MEMORY)
    assert done.returncode == 0, done.stdout + done.stderr
    [call] = _stub_calls(box)
    assert call["slotEnv"]["count"] == "1", call["slotEnv"]
    assert " slots=1 " in _admitted_line(done) and f"slotBasis=heavy-slot-count:1:{scope}+computed" in _admitted_line(done), _admitted_line(done)


@pytest.mark.parametrize("seam", ["{", "[3]", "\"3\"", "{\"Machine\": [3]}", "{\"User\": {\"n\": 3}}",
                                  # r3 adversary bc7014fd-A3: a valid Machine value never hides an invalid User one.
                                  "{\"Machine\": \"3\", \"User\": []}"])
def test_r2_an_unreadable_registry_seam_is_1(box, seam) -> None:
    done = _heavy(box, "run", ["-Command", "cmd /c exit 0"],
                  extra={"MLV_BUILD_GUARD_TEST_HEAVY_SLOT_REG": seam, "MLV_BUILD_SLOTS": None}, memory=BIG_MEMORY)
    assert done.returncode == 0, done.stdout + done.stderr
    [call] = _stub_calls(box)
    assert call["slotEnv"]["count"] == "1", call["slotEnv"]
    assert " slots=1 " in _admitted_line(done), _admitted_line(done)


def test_r2_the_registry_seam_counts_only_under_the_test_switch_and_a_failed_read_is_1() -> None:
    reader = (f". '{GUARD}' -Library\n"
              "function Get-HeavySlotRegistryText { param($Scope) if ($Scope -eq 'User') { '2' } else { $null } }\n"
              "$c = Get-HeavySlotCanonicalCount; Write-Output ('count=' + $c.Count + ' scope=' + $c.Scope)\n")
    off = _ps(["-Command", reader], env_extra={**_reg(user="7"), "MLV_BUILD_GUARD_TEST_SEAM": None})
    assert "count=2 scope=user" in off.stdout, off.stdout + off.stderr
    on = _ps(["-Command", reader], env_extra=_reg(user="7"))
    assert "count=7 scope=user" in on.stdout, on.stdout + on.stderr
    failing = (f". '{GUARD}' -Library\n"
               "function Get-HeavySlotRegistryText { param($Scope) throw 'registry read denied' }\n"
               "$c = Get-HeavySlotCanonicalCount; Write-Output ('count=' + $c.Count + ' scope=' + $c.Scope)\n")
    denied = _ps(["-Command", failing], env_extra={"MLV_BUILD_GUARD_TEST_SEAM": None})
    assert "count=1 scope=machine-unreadable" in denied.stdout, denied.stdout + denied.stderr


def test_r2_a_held_record_is_canonical_for_one_slot_below_the_canonical_count(tmp_path) -> None:
    records = {
        "zeroOfOne": {"slotName": "Global\\HeavySlot", "slotCount": 1, "slots": [0]},
        "zeroOfThree": {"slotName": "Global\\HeavySlot", "slotCount": 3, "slots": [0]},
        "twoOfThree": {"slotName": "Global\\HeavySlot", "slotCount": 3, "slots": [2]},
        "oneOfTwo": {"slotName": "Global\\HeavySlot", "slotCount": 2, "slots": [1]},
        "threeOfThree": {"slotName": "Global\\HeavySlot", "slotCount": 3, "slots": [3]},
        "twoSlots": {"slotName": "Global\\HeavySlot", "slotCount": 3, "slots": [0, 1]},
        "negative": {"slotName": "Global\\HeavySlot", "slotCount": 3, "slots": [-1]},
        "otherSet": {"slotName": "Global\\HeavySlotTest", "slotCount": 3, "slots": [1]},
    }
    for ticket, rec in records.items():
        _write_json(tmp_path / f"{ticket}.json", {**rec, "ticket": ticket, "pid": 1})  # r6 sol B3: a record names its own ticket and pid
    passes = {1: {"zeroOfOne"}, 3: {"zeroOfThree", "twoOfThree"}}
    for count, ok in passes.items():
        done = _ps(["-Command",
                    f". '{GUARD}' -Library\n$script:HeavySlotHeldDir = '{tmp_path}'\n"
                    + "".join(f"Write-Output ('{p}:1 -> ' + [string](Test-HeavySlotHeldCanonical '{p}:1' {count}))\n" for p in records)])
        out = done.stdout + done.stderr
        for p in records:
            if p in ok:
                assert re.search(rf"^{p}:1 -> $", done.stdout, re.M), (count, out)
            else:
                assert re.search(rf"^{p}:1 -> \S", done.stdout, re.M), (count, out)


def test_r2_an_ancestor_on_a_slot_of_the_canonical_count_is_passed_through(box) -> None:
    # A nested guarded build under a holder of slot 2 of the canonical three runs under that slot; dropping it would make the chain
    # wait for a second slot (all three nested chains would then deadlock). A holder of slot 1 of two is still not canonical.
    held_dir = box["dir"] / "held"
    held_dir.mkdir()
    _write_json(held_dir / "t-3.json", {"ticket": "t-3", "pid": 4242, "slotName": "Global\\HeavySlot", "slotCount": 3, "slots": [2]})
    _write_json(held_dir / "t-2.json", {"ticket": "t-2", "pid": 4242, "slotName": "Global\\HeavySlot", "slotCount": 2, "slots": [1]})
    for ticket, passed in (("t-3", True), ("t-2", False)):
        log = box["dir"] / "stub.log"
        if log.exists():
            log.unlink()
        held = f"{ticket}:4242"
        done = _library_driver(
            box,
            f"$script:HeavySlotHeldDir = '{held_dir}'\n"
            "Invoke-BuildGuard -Label 'build' -Options $opts -Action { param($Jobs) Write-Output \"built=$Jobs\" }\n",
            str(box["lock"]),
            extra={**_reg(user="3"), "HEAVY_SLOT_HELD": held, "HEAVY_SLOT_HELD_START": "2026-12-03T00:00:00.0000000Z",
                   "HEAVY_SLOT_HELD_NAME": "Global\\HeavySlot"},
        )
        assert done.returncode == 0, done.stdout + done.stderr
        [call] = _stub_calls(box)
        assert call["slotEnv"]["count"] == "3", call["slotEnv"]
        assert (call["slotEnv"]["held"] == held) is passed, (ticket, call["slotEnv"], done.stderr)


def test_r2_adversary_a1_an_unreadable_slot_that_cannot_be_reclaimed_still_limits_n_to_one(box) -> None:
    # adversary a0ef2b66-A1: an unreadable numbered slot older than 60 s is reclaimed; when the delete fails (held open with no share)
    # the state came back without Slots/Unreadable, so it counted as one slot in use but did not lower the limit, and a -BuildSlots 2
    # guard took slot 2 beside a holder that may have taken the whole share.
    lock = _slot_lock(box, 1)
    lock.write_text("{\"ownerPid\": ", encoding="ascii")
    old = time.time() - 120
    os.utime(lock, (old, old))
    holder = subprocess.Popen([PWSH, "-NoLogo", "-NoProfile", "-Command",
                               f"$f = [IO.File]::Open('{lock}', 'Open', 'Read', 'None'); Write-Output held; [Console]::Out.Flush(); Start-Sleep -Seconds 60; $f.Dispose()"],
                              stdout=subprocess.PIPE, text=True)
    try:
        assert holder.stdout.readline().strip() == "held"
        done = _guard(box, BIG_MEMORY, [], [*FAST, "-DeadlineMinutes", "0.03", "-BuildSlots", "2"], ["-Command", _marker_command(box)])
        assert done.returncode == 3 and "BUILD_SLOT_BUSY" in done.stdout, done.stdout + done.stderr
        assert "stale-lock-not-removed (unreadable)" in done.stdout, done.stdout
        assert not box["marker"].exists() and not _slot_lock(box, 2).exists()
    finally:
        holder.kill()
        holder.wait()


def test_r2_adversary_a3_a_lower_host_processor_count_never_loosens_the_job_count_outside_the_seam(box) -> None:
    # adversary a0ef2b66-A3: outside the test seam -HostLogicalProcessors may only tighten. N was computed from the tightened count, so
    # a lower count gave a smaller N and a LARGER per-build share (32 actual: default N=4 -> 4 jobs; 16 given -> N=2 -> 8 jobs).
    actual = os.cpu_count() or 1
    seam_off = {"MLV_BUILD_GUARD_TEST_SEAM": None, "MLV_BUILD_SLOTS": None}
    default = _print_jobs(box, BIG_MEMORY, [], ["-HostLogicalProcessors", "0"], env_extra=seam_off)
    lower = _print_jobs(box, BIG_MEMORY, [], ["-HostLogicalProcessors", str(max(1, actual // 2))], env_extra=seam_off)
    assert default.returncode == 0 and lower.returncode == 0, default.stderr + lower.stderr
    jobs_default, jobs_lower = int(default.stdout.strip()[2:]), int(lower.stdout.strip()[2:])
    assert jobs_lower <= jobs_default, (_admitted_line(default), _admitted_line(lower))
    assert _slots_of(lower) == _slots_of(default), (_admitted_line(default), _admitted_line(lower))


# --- BUILD-SLOT-SCALE-TO-HOST-1 r3 (adversary bc7014fd A1, A2) ----------------------------------------------------------------
# A1: "under the heavy slot" was read from a nonblank inherited HEAVY_SLOT_HELD, or from any lease, so a build that runs WITHOUT
# the slot (shim missing, a bogus or non-canonical inherited holder, heavy-slot's own owner=none fail-open) took the heavy-slot
# cap: N collapsed to the count (1) while the job share stayed the single-build one (16). Only a canonical holder applies the cap.


@pytest.mark.parametrize("held", ["bogus", "r3-no-such-ticket-7f1c:4242"])
def test_r3_adversary_a1_a_non_canonical_inherited_holder_without_a_shim_is_not_under_the_heavy_slot(box, held) -> None:
    env = {"HEAVY_SLOT_HELD": held, "MLV_BUILD_SLOTS": None}
    printed = _print_jobs(box, BIG_MEMORY, [], ["-HostLogicalProcessors", "32"], env_extra=env)
    assert printed.returncode == 0 and printed.stdout.strip() == "-j4", printed.stdout + printed.stderr
    assert " slots=4 slotBasis=computed " in _admitted_line(printed) + " ", _admitted_line(printed)
    built = _guard(box, BIG_MEMORY, [], [], ["-Command", "cmd /c exit 0"], env_extra=env)
    assert built.returncode == 0, built.stdout + built.stderr
    line = _admitted_line(built)
    assert " slots=4 slotBasis=computed " in line + " " and "jobs=4 " in line, line


def test_r3_adversary_a1_only_a_canonical_inherited_holder_applies_the_count_without_a_shim(box) -> None:
    # r6 sol B3: with no shim the guard verifies the holder itself, so the holder is this test process (a live ancestor of the guard).
    held_dir = box["dir"] / "held"
    held_dir.mkdir()
    start = _proc_start_iso(os.getpid())
    _write_json(held_dir / "t-3.json", {"ticket": "t-3", "pid": os.getpid(), "pidStart": start, "slotName": "Global\\HeavySlot", "slotCount": 3, "slots": [2]})
    _write_json(held_dir / "t-2.json", {"ticket": "t-2", "pid": os.getpid(), "pidStart": start, "slotName": "Global\\HeavySlot", "slotCount": 2, "slots": [1]})
    big = _write_json(box["dir"] / "big-memory.json", BIG_MEMORY)
    for ticket, basis in (("t-3", " slots=3 slotBasis=heavy-slot-count:3:user+computed "), ("t-2", " slots=4 slotBasis=computed ")):
        done = _library_driver(
            box,
            f"$script:HeavySlotHeldDir = '{held_dir}'\n$opts.MemoryProbeFile = '{big}'\n"
            "Invoke-BuildGuard -Label 'build' -Options $opts -Action { param($Jobs) Write-Output \"built=$Jobs\" }\n",
            str(box["lock"]),
            extra={**_reg(user="3"), "MLV_BUILD_SLOTS": None, "MLV_HEAVY_SLOT_CMD": str(NO_HEAVY_SLOT), "HEAVY_SLOT_HELD": f"{ticket}:{os.getpid()}",
                   "HEAVY_SLOT_HELD_START": start},
        )
        assert done.returncode == 0, done.stdout + done.stderr
        assert basis in _admitted_line(done) + " ", (ticket, _admitted_line(done))


def test_r3_adversary_a1_a_lease_heavy_slot_ran_without_its_slot_is_not_under_the_heavy_slot(box) -> None:
    # heavy-slot's own fail-open (M6): it runs the holder unguarded, so the holder writes owner=none. That build holds no slot.
    done = _heavy(box, "unguarded", ["-Command", "cmd /c exit 0"], extra={**_reg(user="3"), "MLV_BUILD_SLOTS": None}, memory=BIG_MEMORY)
    assert done.returncode == 0, done.stdout + done.stderr
    line = _admitted_line(done)
    assert " slots=4 slotBasis=computed " in line + " " and "jobs=4 " in line, line
    # Control: the same stub WITH its slot (owner=<pid>@<ticks>) is under the count.
    held = _heavy(box, "run", ["-Command", "cmd /c exit 0"], extra={**_reg(user="3"), "MLV_BUILD_SLOTS": None}, memory=BIG_MEMORY)
    assert " slots=3 slotBasis=heavy-slot-count:3:user+computed " in _admitted_line(held) + " ", _admitted_line(held)


# A2: the slot and job limits were script variables. A Library caller that froze one (ReadOnly) before dot-sourcing kept its
# value, because the guard's own assignment failed nonterminating under ErrorActionPreference=Continue: 16 slots, 2 jobs each.
_FROZEN_LIMITS = (
    "$ErrorActionPreference = 'Continue'\n"
    "Set-Variable -Scope Script -Name BuildGuardSlotsMax -Value 16 -Option ReadOnly\n"
    "Set-Variable -Scope Script -Name BuildGuardProcsPerSlot -Value 4 -Option ReadOnly\n"
    "Set-Variable -Scope Script -Name BuildGuardJobsCap -Value 64 -Option ReadOnly\n"
    "Set-Variable -Scope Script -Name BuildGuardJobsMin -Value 1 -Option ReadOnly\n"
    "Set-Variable -Scope Script -Name BuildGuardPerJobGB -Value 0.1 -Option ReadOnly\n"
    "Set-Variable -Scope Script -Name BuildGuardUnknownMemoryJobs -Value 64 -Option ReadOnly\n"
)


def test_r3_adversary_a2_a_caller_cannot_pre_set_the_slot_and_job_limits(box) -> None:
    done = _library_driver(
        box,
        "Write-Output ('ov=' + (Resolve-BuildGuardSlotOverride '16' $null).Slots)\n"
        "Write-Output ('cnt=' + (Resolve-BuildGuardSlotCount -LogicalProcessors 32 -FreePhysGB 94 -FloorGB 6).Slots)\n"
        "Write-Output ('max=' + (Resolve-BuildGuardSlotCount -LogicalProcessors 512 -FreePhysGB 10000 -FloorGB 6).Slots)\n"
        "Write-Output ('act=' + (Resolve-BuildGuardActualProcessors -EnvironmentCount 64 -OsCount $null))\n"
        "Write-Output ('unk=' + (Get-BuildGuardJobChoice -LogicalProcessors 64 -FreePhysGB $null -PeersLive $false).Jobs)\n"
        "Invoke-BuildGuard -Label 'build' -Options $opts -Action { param($Jobs) Write-Output \"built=$Jobs\" }\n",
        str(box["lock"]),
        prelude=_FROZEN_LIMITS,
    )
    assert done.returncode == 0, done.stdout + done.stderr
    out = done.stdout
    assert "ov=0" in out, out + done.stderr  # 16 is outside 1..8: refused, the computed N is used
    assert "cnt=4" in out and "max=8" in out, out  # 8 processors per slot, at most 8 slots
    assert "act=4" in out and "unk=4" in out, out  # the unknown-figure default stays 4
    # 32 processors, 10 GB free, N = 1: floor(10 / 2.5) = 4 jobs, never 10 / 0.1 capped at 64.
    assert "built=4" in out, out + done.stderr


def test_r3_adversary_a2_sibling_print_jobs_refuses_defaults_a_caller_froze(box) -> None:
    # -NoSlot never reaches Enter-HeavySlot's frozen-variable refusal, yet its N reads the memory floor: frozen defaults with the floor off
    # gave N = 8 from memory alone.
    done = _library_driver(
        box,
        "Invoke-BuildGuard -Label 'jobs' -Options $opts -NoSlot -Action { param($Jobs) Write-Output \"jobs=$Jobs\" }\n",
        str(box["lock"]),
        prelude="$ErrorActionPreference = 'Continue'\nSet-Variable -Scope Script -Name BuildGuardDefaults -Option ReadOnly "
                "-Value @{ MinFreePhysGB = 0; MinFreeCommitGB = 0; DeadlineMinutes = 0; PollSeconds = 0.2; MutexName = 'Local\\r3-frozen' }\n",
    )
    assert done.returncode == 2, done.stdout + done.stderr
    assert "BUILD_GUARD_REFUSED label=jobs reason=caller-frozen-variable name=BuildGuardDefaults " in done.stdout, done.stdout + done.stderr
    assert "jobs=" not in done.stdout


def test_r3_adversary_a2_the_limits_are_literals_no_caller_can_seed() -> None:
    text = GUARD.read_text(encoding="utf-8")
    for name in ("BuildGuardSlotsMax", "BuildGuardProcsPerSlot", "BuildGuardJobsCap", "BuildGuardJobsMin", "BuildGuardPerJobGB",
                 "BuildGuardUnknownMemoryJobs"):
        assert f"$script:{name}" not in text, name


def test_n_slots_adversary2_a2_a_numbered_slot_whose_record_cannot_be_read_limits_n_to_one(box) -> None:
    # 4921c603-A2: a live holder's record held open without a read share read as "no N", so a second build joined a build at N = 1.
    holder, ticks = _live_holder()
    try:
        _seed_slots_record(_slot_lock(box, 1), holder.pid, ticks, 1)
        fragment = "cmd /c exit 0"
        done = _ps(["-Command",
                    f"$h = [IO.File]::Open('{_slot_lock(box, 1)}', 'Open', 'Read', 'None'); "
                    f"try {{ & '{GUARD}' -MemoryProbeFile '{_write_json(box['dir'] / 'memory.json', BIG_MEMORY)}' "
                    f"-ProcessTableFile '{_write_json(box['dir'] / 'table.json', [])}' -LockPath '{box['lock']}' -ExemptLogPath '{box['exempt_log']}' "
                    f"-HostLogicalProcessors 32 -PollSeconds 0.2 -DeadlineMinutes 0.03 -BuildSlots 2 -Command '{fragment}'; Write-Output \"rc=$LASTEXITCODE\" }} "
                    "finally { $h.Dispose() }"], env_extra=NO_SLOT_PIN)
        assert "rc=3" in done.stdout and "BUILD_SLOT_BUSY" in done.stdout, done.stdout + done.stderr
        assert "1 of 1 slots in use" in done.stdout, done.stdout
    finally:
        holder.kill()
        holder.wait()


@pytest.mark.parametrize("value", [1.6, 0, 9, True, [1], None])
def test_n_slots_adversary2_a3_a_slots_field_that_is_not_a_whole_number_1_to_8_is_not_recorded(box, value) -> None:
    # 4921c603-A3: [int]1.6 is 2, so a malformed field must not read as a recorded N. r4 sol B1 sibling: "not recorded" is an UNKNOWN N
    # (the holder may have taken the whole share), which limits the count to ONE, like a record that cannot be read at all. Before r4
    # this guard joined such holders (slotIndex=3 beside two of them).
    holder, ticks = _live_holder()
    try:
        _seed_slots_record(_slot_lock(box, 1), holder.pid, ticks, value)
        _seed_slots_record(_slot_lock(box, 2), holder.pid, ticks, value)
        busy = _guard(box, BIG_MEMORY, [], [*FAST, *_private_mutex(box), "-DeadlineMinutes", "0.03", "-BuildSlots", "8"], ["-Command", _marker_command(box)])
        assert busy.returncode == 3 and "BUILD_SLOT_BUSY" in busy.stdout, busy.stdout + busy.stderr
        assert "2 of 1 slots in use" in busy.stdout, busy.stdout
        assert not box["marker"].exists()
    finally:
        holder.kill()
        holder.wait()


def test_r4_sol_b1_sibling_a_recorded_n_still_admits_beside_a_holder_of_the_same_n(box) -> None:
    # The fail-closed rule is for an UNKNOWN N only: two builds that both recorded N = 3 still run side by side.
    holder, ticks = _live_holder()
    try:
        _seed_slots_record(_slot_lock(box, 1), holder.pid, ticks, 3)
        ok = _guard(box, BIG_MEMORY, [], ["-BuildSlots", "3"], ["-Command", "cmd /c exit 0"])
        assert ok.returncode == 0 and "slotIndex=2" in _admitted_line(ok), ok.stdout + ok.stderr
    finally:
        holder.kill()
        holder.wait()


# --- BUILD-SLOT-SCALE-TO-HOST-1 r4: Fable B1 (exclusive-short holds every slot) and B2 (the memory bound counts the 2-job minimum) ----


def test_r4_fable_b1_an_exclusive_short_build_on_a_count_3_host_is_one_build_at_the_single_build_share(box) -> None:
    # exclusive-short is whole-machine in heavy-slot (it takes every slot), so one build runs: slots=1 and the single-build job count,
    # never the share of 3 (-j5, a third of the pre-PR -j16).
    shared = _heavy(box, "run", ["-Command", "cmd /c exit 0"], extra={**_reg(user="3"), "MLV_BUILD_SLOTS": None}, memory=BIG_MEMORY)
    assert " slots=3 slotBasis=heavy-slot-count:3:user+computed " in _admitted_line(shared) + " " and "jobs=5 " in _admitted_line(shared)
    for override in ([], ["-BuildSlots", "8"]):
        done = _heavy(box, "run", ["-HeavySlotClass", "exclusive-short", "-HeavySlotEtaMinutes", "12", *override, "-Command", "cmd /c exit 0"],
                      extra={**_reg(user="3"), "MLV_BUILD_SLOTS": None}, memory=BIG_MEMORY)
        assert done.returncode == 0, done.stdout + done.stderr
        line = _admitted_line(done)
        assert " slots=1 " in line and "slotBasis=heavy-slot-whole:3:user+" in line and "jobs=16 " in line, line
        assert _stub_calls(box)[-1]["slotEnv"]["count"] == "3", "heavy-slot still gets the canonical count"


def test_r4_fable_b1_sibling_print_jobs_for_an_exclusive_short_build_answers_the_single_build_share(box) -> None:
    done = _print_jobs(box, BIG_MEMORY, [], ["-HostLogicalProcessors", "32", "-HeavySlotClass", "exclusive-short", "-HeavySlotEtaMinutes", "12"],
                       env_extra={**_reg(user="3"), "MLV_BUILD_SLOTS": None, "MLV_HEAVY_SLOT_CMD": str(HEAVY_STUB)})
    assert done.returncode == 0 and done.stdout.strip() == "-j16", done.stdout + done.stderr
    assert " slots=1 " in _admitted_line(done) + " " and "heavy-slot-whole:3:user+" in _admitted_line(done), _admitted_line(done)


@pytest.mark.parametrize("floor, per_job, free, expected_slots", [
    ("1", None, 7, 1),       # (i)   7 GB free, 3 slots of 2 jobs = 15 GB budgeted against 7 GB
    ("0", None, 3, 1),       # (ii)  the floor off: the 2-job minimum still costs 5 GB per build
    ("6", "4", 13, 1),       # (iii) per-job 4 GB: the 2-job minimum costs 8 GB per build, so floor(13 / 8) = 1
    ("1", None, 10, 2),      # 2 builds of 2 jobs = 10 GB fit in 10 GB
    ("6", None, 46, 4),      # the default floor and per-job: unchanged (4 builds of 4 jobs = 40 GB)
    ("6", "4", 46, 4),       # floor(46 / max(6, 8)) = 5, threads bind at 4
])
def test_r4_fable_b2_n_never_commits_more_than_the_free_sample_at_the_two_job_minimum(box, floor, per_job, free, expected_slots) -> None:
    extra = ["-HostLogicalProcessors", "32", "-MinFreePhysGB", floor, *(["-PerJobPeakGB", per_job] if per_job else [])]
    done = _print_jobs(box, [{"freePhysGB": free, "freeCommitGB": 60}], [], extra, env_extra=NO_SLOT_PIN)
    assert done.returncode == 0, done.stdout + done.stderr
    assert _slots_of(done) == expected_slots, _admitted_line(done)
    jobs = int(done.stdout.strip().removeprefix("-j"))
    per = float(per_job or 2.5)
    # The invariant, for every N >= 2: N builds at their job count stay inside the free sample.
    if expected_slots >= 2:
        assert expected_slots * jobs * per <= free, (expected_slots, jobs, per, free)


def test_r4_fable_b2_an_override_never_goes_past_the_two_job_minimum_bound(box) -> None:
    done = _print_jobs(box, [{"freePhysGB": 7, "freeCommitGB": 60}], [], ["-HostLogicalProcessors", "32", "-MinFreePhysGB", "1", "-BuildSlots", "8"],
                       env_extra=NO_SLOT_PIN)
    assert done.returncode == 0, done.stdout + done.stderr
    assert _slots_of(done) == 1 and "override-memory-capped" in _admitted_line(done), _admitted_line(done)


def test_r4_fable_b2_differential_the_per_build_memory_floor_matches_an_exact_oracle(box) -> None:
    # Oracle: fractions.Fraction. N by memory = floor(free / max(floor, 2 x per-job)); every N >= 2 fits N x 2 x per-job inside free.
    from fractions import Fraction
    import math
    # The test seam (MLV_BUILD_GUARD_TEST_SEAM=1, set for every guard here) takes -PerJobPeakGB as given, so the oracle takes it as given too.
    for floor, per_job, free in [("1", "2.5", 7), ("0", "2.5", 3), ("6", "4", 13), ("1", "3", 12), ("2", "1", 9), ("5", "2.5", 15), ("6", "2.5", 94)]:
        per = Fraction(per_job)
        bound = max(Fraction(floor), 2 * per)
        expected = max(1, min(8, math.floor(Fraction(free) / bound)))   # 128 processors: the processor bound is 16, above 8
        done = _print_jobs(box, [{"freePhysGB": free, "freeCommitGB": 60}], [],
                           ["-HostLogicalProcessors", "128", "-MinFreePhysGB", floor, "-PerJobPeakGB", per_job], env_extra=NO_SLOT_PIN)
        assert done.returncode == 0, done.stdout + done.stderr
        assert _slots_of(done) == expected, (floor, per_job, free, expected, _admitted_line(done))
        if expected >= 2:
            assert expected * 2 * per <= free, (floor, per_job, free)


def test_n_slots_print_jobs_takes_no_slot(box) -> None:
    done = _print_jobs(box, [{"freePhysGB": 46, "freeCommitGB": 60}], [], ["-HostLogicalProcessors", "32"], env_extra=NO_SLOT_PIN)
    assert done.returncode == 0 and done.stdout.strip() == "-j4", done.stdout + done.stderr
    assert "slotIndex=none" in _admitted_line(done)
    assert not any(box["dir"].glob("build-slot*.lock"))


# --- the machine heavy slot (MLV-VM-HEAVY-SLOT-ADOPT-1) -----------------------------------------


def _stub_sha() -> str:
    return hashlib.sha256((HEAVY_STUB_DIR / "heavy-slot.ps1").read_bytes()).hexdigest()


def _heavy(box: dict, mode: str, mode_args: list, sha: str = None, shim: Path = HEAVY_STUB, extra: dict = None,
           lock: Path = None, memory: list = None) -> subprocess.CompletedProcess:
    # Only an omitted argument takes the default: an explicit [] or '' is a test input and reaches the guard as given.
    memory_file = _write_json(box["dir"] / "memory.json", OK_MEMORY if memory is None else memory)
    table_file = _write_json(box["dir"] / "table.json", [])
    env = _env(heavy_slot=shim, extra={
        "STUB_HEAVY_SLOT_MODE": mode,
        "STUB_HEAVY_SLOT_LOG": str(box["dir"] / "stub.log"),
        "MLV_LANE_RUN_DIR": str(box["dir"] / "lane-CARD-HS-1-r2-20261027T1420Z"),
        **(extra or {}),
    })
    return subprocess.run(
        [PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass", "-File", str(GUARD),
         *_default_host_procs(mode_args), "-MemoryProbeFile", memory_file, "-ProcessTableFile", table_file, "-LockPath", str(box["lock"] if lock is None else lock),
         "-ExemptLogPath", str(box["exempt_log"]), "-HeavySlotSha256", _stub_sha() if sha is None else sha, *mode_args],
        capture_output=True, text=True, timeout=120, env=env, check=False,
    )


def _stub_calls(box: dict) -> list:
    log = box["dir"] / "stub.log"
    return [json.loads(line) for line in log.read_text(encoding="ascii").splitlines()] if log.exists() else []


def test_heavy_slot_is_outermost_and_the_build_exit_passes_through(box) -> None:
    stamp = box["dir"] / "built-at.txt"
    fragment = (
        f"Set-Content -LiteralPath '{stamp}' -Value ([DateTime]::UtcNow.ToString('o')) -Encoding ascii; "
        f"Write-Output \"held=$(Test-Path -LiteralPath '{box['slot1']}')\"; cmd /c exit 9"
    )
    done = _heavy(box, "run", ["-Command", fragment])
    assert done.returncode == 9, done.stdout + done.stderr
    assert "held=True" in done.stdout, "the MLV build slot is still taken, nested inside the heavy slot"
    assert "HEAVY-SLOT TICKET stub-" in done.stderr, "heavy-slot's stderr is relayed"
    [call] = _stub_calls(box)
    argv = call["argv"]
    sep = argv.index("--")
    assert argv[:sep] == ["run", "--class", "shared", "--label", "mlv:CARD-HS-1:build", "--eta", "20m", "--wait", "60m",
                          "--exit-file", argv[sep - 1]]
    assert argv[sep + 1].lower().endswith("pwsh.exe") and "-EncodedCommand" in argv[sep + 2:]
    assert call["expectSha"] == _stub_sha() and call["expectKeeper"] == "1"
    # Outermost: the holder (heavy-slot's child) started before the build ran and ended after it.
    assert call["childStart"] < stamp.read_text(encoding="ascii").strip() < call["childEnd"]
    assert not Path(argv[sep - 1]).exists() and not box["slot1"].exists() and not box["lock"].exists()


def test_each_call_gets_a_fresh_exit_file(box) -> None:
    for _ in range(2):
        done = _heavy(box, "run", ["-Command", "cmd /c exit 0"])
        assert done.returncode == 0, done.stdout + done.stderr
    first, second = (c["argv"][c["argv"].index("--exit-file") + 1] for c in _stub_calls(box))
    assert first != second


def test_a_marked_75_is_a_requeue_never_a_build_failure(box) -> None:
    done = _heavy(box, "marked75", ["-Command", _marker_command(box)])
    assert done.returncode == 3, done.stdout + done.stderr
    assert "BUILD_HEAVY_SLOT_REQUEUE label=build code=75 ticket=stub-" in done.stdout
    assert "BUILD_HEAVY_SLOT_COULD_NOT_CHECK" not in done.stdout
    assert "BUILD_GUARD_COMMAND_FAILED" not in done.stderr
    assert not box["marker"].exists() and not box["slot1"].exists() and not box["lock"].exists(), "nothing is built or held without the heavy slot"


@pytest.mark.parametrize(
    "mode, why", [("unmarked75", "no readable exit marker"), ("forged75", "does not name this run")]
)
def test_a_75_without_a_matching_marker_is_could_not_check(box, mode, why) -> None:
    done = _heavy(box, mode, ["-Command", _marker_command(box)])
    assert done.returncode == 75, done.stdout + done.stderr
    assert "BUILD_HEAVY_SLOT_COULD_NOT_CHECK label=build code=75 reason=" in done.stdout
    assert why in done.stdout
    assert "BUILD_HEAVY_SLOT_REQUEUE" not in done.stdout
    assert not box["marker"].exists()


def test_a_marker_for_a_non_heavy_slot_code_is_never_a_requeue(box) -> None:
    # Adversary A6: only 75-77 can be the tool's own; a matching marker that says 9 must not turn exit 9 into 3.
    done = _heavy(box, "marked9", ["-Command", _marker_command(box)])
    assert done.returncode == 9, done.stdout + done.stderr
    assert "BUILD_HEAVY_SLOT_COULD_NOT_CHECK label=build code=9 " in done.stdout
    assert "BUILD_HEAVY_SLOT_REQUEUE" not in done.stdout


def _library_driver(box: dict, body: str, lock: str, cwd: Path = None, extra: dict = None,
                    host_tail: str = None, prelude: str = "") -> subprocess.CompletedProcess:
    # prelude runs BEFORE the guard is dot-sourced: what a Library caller already holds in its session when it loads the guard.
    driver = box["dir"] / "lib-driver.ps1"
    driver.write_text(
        "param([string]$Guard, [string]$Lock, [string]$Mem, [string]$Table, [string]$Sha)\n"
        + prelude +
        ". $Guard -Library\n"
        "$opts = @{ LockPath = $Lock; MemoryProbeFile = $Mem; ProcessTableFile = $Table; HostLogicalProcessors = 32; HeavySlotSha256 = $Sha; PollSeconds = 0.2 }\n"
        + body,
        encoding="ascii",
    )
    env = _env(heavy_slot=HEAVY_STUB, extra={"STUB_HEAVY_SLOT_MODE": "run", "STUB_HEAVY_SLOT_LOG": str(box["dir"] / "stub.log"),
                                             **(extra or {})})
    driver_args = ["-Guard", str(GUARD), "-Lock", lock, "-Mem", _write_json(box["dir"] / "memory.json", OK_MEMORY),
                   "-Table", _write_json(box["dir"] / "table.json", []), "-Sha", _stub_sha()]
    if host_tail is None:
        invocation = ["-File", str(driver), *driver_args]
    else:
        # A persistent host: an 'exit' in the guard ends the driver script, and the host goes on to run host_tail.
        quoted = " ".join(a if i % 2 == 0 else "'" + a.replace("'", "''") + "'" for i, a in enumerate(driver_args))
        invocation = ["-Command", f"& '{driver}' {quoted}; Write-Output \"driver-exit=$LASTEXITCODE\"\n{host_tail}"]
    return subprocess.run(
        [PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", *invocation],
        capture_output=True, text=True, timeout=120, env=env, check=False, cwd=str(cwd or box["dir"]),
    )


def test_a_relative_lock_path_still_builds_under_the_heavy_slot(box) -> None:
    # Adversary A1: Split-Path of a bare file name is empty; the guard resolves the lock path first.
    done = _library_driver(
        box,
        "$ErrorActionPreference = 'Stop'\n"
        "Invoke-BuildGuard -Label 'rel' -Options $opts -Action { param($Jobs) Write-Output \"built=$Jobs\" }\n",
        "build-slot.lock",
    )
    assert done.returncode == 0, done.stdout + done.stderr
    assert "built=4" in done.stdout
    assert len(_stub_calls(box)) == 1


def test_a_throw_after_admission_still_releases_the_heavy_slot(box) -> None:
    # Adversary A2: a Library host that catches a throw raised after admission must not keep the machine slot.
    done = _library_driver(
        box,
        # DeadlineMinutes this large makes AddMinutes throw after admission and before the build slot (the adversary's input).
        "$opts.DeadlineMinutes = 10000000000\n"
        "try { Invoke-BuildGuard -Label 'thrower' -Options $opts -Action { param($Jobs) } } catch { Write-Output \"caught=$($_.Exception.GetType().Name)\" }\n"
        "$deadline = (Get-Date).AddSeconds(30)\n"
        f"while (-not (Test-Path -LiteralPath '{box['dir'] / 'stub.log'}') -and (Get-Date) -lt $deadline) {{ Start-Sleep -Milliseconds 200 }}\n"
        f"Write-Output \"released=$(Test-Path -LiteralPath '{box['dir'] / 'stub.log'}')\"\n",
        str(box["lock"]),
    )
    assert done.returncode == 0, done.stdout + done.stderr
    assert "caught=" in done.stdout, done.stdout + done.stderr
    assert "released=True" in done.stdout, "the holder must end while the host that caught the throw is still alive"
    assert _stub_calls(box)[0]["childEnd"]


def test_a_missing_shim_fails_open_with_one_warn(box) -> None:
    done = _heavy(box, "run", ["-Command", _marker_command(box)], shim=NO_HEAVY_SLOT)
    assert done.returncode == 0, done.stdout + done.stderr
    warns = [line for line in done.stderr.splitlines() if "HEAVY_SLOT_WARN" in line]
    assert len(warns) == 1 and "shim=missing" in warns[0] and "fail open" in warns[0], done.stderr
    assert box["marker"].exists(), "fail open: the build still runs"
    assert _stub_calls(box) == []


def test_a_pin_mismatch_refuses_before_anything_runs(box) -> None:
    done = _heavy(box, "run", ["-Command", _marker_command(box)], sha=PINNED_HEAVY_SLOT_SHA)
    assert done.returncode == 3, done.stdout + done.stderr
    assert "BUILD_HEAVY_SLOT_REFUSED label=build reason=pin-mismatch" in done.stdout
    assert f"expected={PINNED_HEAVY_SLOT_SHA} actual={_stub_sha()}" in done.stdout
    assert _stub_calls(box) == [], "heavy-slot is never called"
    assert not box["marker"].exists() and not box["slot1"].exists() and not box["lock"].exists()


@pytest.mark.parametrize("pin_order", ["first", "second"])
def test_dual_pin_accepts_either_listed_sha_and_exports_the_matched_pin(box, pin_order: str) -> None:
    other = "0" * 64
    pins = f"{_stub_sha()},{other}" if pin_order == "first" else f"{other},{_stub_sha()}"
    done = _heavy(box, "run", ["-Command", _marker_command(box)], sha=pins)
    assert done.returncode == 0, done.stdout + done.stderr
    assert box["marker"].exists()
    calls = _stub_calls(box)
    assert len(calls) == 1
    assert calls[0]["expectSha"] == _stub_sha()


@pytest.mark.parametrize("bad_pins_kind", ["malformed", "mixed", "trailing-comma", "empty"])
def test_dual_pin_refuses_empty_or_malformed_pin_list(box, bad_pins_kind: str) -> None:
    if bad_pins_kind == "malformed":
        bad = " , not-a-sha , "
    elif bad_pins_kind == "mixed":
        bad = f"{_stub_sha()},not-a-sha"
    elif bad_pins_kind == "trailing-comma":
        bad = f"{_stub_sha()},"
    else:
        bad = ""
    done = _heavy(box, "run", ["-Command", _marker_command(box)], sha=bad)
    assert done.returncode == 3, done.stdout + done.stderr
    assert "BUILD_HEAVY_SLOT_REFUSED label=build reason=pin-mismatch" in done.stdout
    assert _stub_calls(box) == []


# --- STAGE-BUILD-HEAVY-SLOT-TIMEOUT-LOSES-TURN-1: a staging build's wait is bounded by its driver's deadline -------------
# 2026-11-08: a venue staging build waited the default 60 min on the machine slot, was refused (heavy-slot code 75), and the
# stage chain re-queued 300 s later as the YOUNGEST ticket (#2 of 6 behind other projects' work). The slot admits oldest first,
# so the turn was lost on our side. The scripted queue ('queued' stub mode) admits a ticket whose --wait covers the minutes of
# work ahead of it; no real time passes and the real machine slot is never touched.

STAGE_QUEUE_ENV = {"STUB_HEAVY_SLOT_MODE": "queued", "STUB_HEAVY_SLOT_QUEUE_MIN": "130"}


def _stage_attempt(box: dict, deadline_expr: str = None, opts_line: str = "", extra: dict = None,
                   prelude: str = "") -> subprocess.CompletedProcess:
    deadline = f"$opts.HeavySlotDeadlineUtc = {deadline_expr}\n" if deadline_expr else ""
    return _library_driver(
        box,
        f"{deadline}{opts_line}"
        f"Invoke-BuildGuard -Label 'attr3-assemble:abc' -Options $opts -Action {{ param($Jobs) Set-Content -LiteralPath '{box['marker']}' -Value ran -Encoding ascii }}\n",
        str(box["lock"]),
        extra={**STAGE_QUEUE_ENV, **(extra or {})},
        prelude=prelude,
    )


def _wait_minutes(call: dict) -> float:
    value = call["argv"][call["argv"].index("--wait") + 1]
    assert value.endswith("m"), value
    return float(value[:-1])


def test_a_staging_deadline_bounds_the_wait_so_the_first_ticket_is_admitted(box) -> None:
    # RED on fork/master 0a553b4e: the wait was the 60 min default, shorter than the 130 min of work ahead, so the ticket was
    # refused and a retry would have been a fresh one. With the driver's deadline 240 min out the wait covers the queue.
    done = _stage_attempt(box, "([DateTime]::UtcNow.AddMinutes(240)).ToString('o')")
    assert done.returncode == 0, done.stdout + done.stderr
    assert box["marker"].exists(), "the build ran on the first ticket"
    [call] = _stub_calls(box)
    assert 239 < _wait_minutes(call) <= 240, call["argv"]
    assert "BUILD_HEAVY_SLOT_REQUEUE" not in done.stdout
    bound = [line for line in done.stdout.splitlines() if line.startswith("BUILD_HEAVY_SLOT_WAIT_BOUND ")]
    assert len(bound) == 1, done.stdout
    assert "label=attr3-assemble:abc" in bound[0] and " source=deadline " in bound[0] and " wait=2" in bound[0], bound[0]
    assert re.search(r" deadline=\d{4}-\d\d-\d\dT[\d:.]+Z ", bound[0]), bound[0]


def test_without_a_deadline_the_wait_stays_60_and_a_refusal_is_followed_by_a_fresh_ticket(box) -> None:
    # The unchanged default (and today's failure shape): 60 min is shorter than the queue, so attempt 1 is refused and attempt 2
    # is a NEW ticket. This passes before and after the fix; it pins that only a deadline changes the wait.
    first = _stage_attempt(box)
    second = _stage_attempt(box)
    for done in (first, second):
        assert done.returncode == 3, done.stdout + done.stderr
        assert "BUILD_HEAVY_SLOT_REQUEUE label=attr3-assemble:abc code=75 ticket=stub-" in done.stdout
        assert "BUILD_HEAVY_SLOT_WAIT_BOUND" not in done.stdout, "no deadline, no bound line"
    calls = _stub_calls(box)
    assert [_wait_minutes(c) for c in calls] == [60.0, 60.0]
    tickets = [re.search(r"ticket=(\S+)", d.stdout).group(1) for d in (first, second)]
    assert tickets[0] != tickets[1], "a refused waiter that retries gets a fresh ticket"
    assert not box["marker"].exists()


@pytest.mark.parametrize("frozen, given", [
    ("New-Variable raw -Value '2099-01-01T00:00:00Z' -Option AllScope,ReadOnly", "'2000-01-01T00:00:00Z'"),
    ("New-Variable raw -Value '2099-01-01T00:00:00Z' -Option AllScope,ReadOnly", "'not-a-date'"),
    ("New-Variable raw -Value '' -Option AllScope,ReadOnly", "'2000-01-01T00:00:00Z'"),
    ("New-Variable deadline -Value ([DateTime]::SpecifyKind([DateTime]'2099-01-01', [DateTimeKind]::Utc)) -Option AllScope,ReadOnly",
     "'2000-01-01T00:00:00Z'"),
    ("New-Variable waitMin -Value 10080 -Option AllScope,ReadOnly", "'2000-01-01T00:00:00Z'"),
], ids=["raw-expired", "raw-invalid", "raw-empty", "deadline-datetime", "waitMin"])
def test_an_allscope_read_only_library_caller_variable_never_replaces_the_given_deadline(box, frozen, given) -> None:
    # adversary 398e451f-A1 (its input is raw-expired and raw-invalid): in Library mode a caller's read-only AllScope $raw is shared with
    # Get-HeavySlotDeadline, whose assignments then fail under Continue, so an expired or invalid HeavySlotDeadlineUtc became the caller's
    # 2099 (wait=10080m) or, frozen empty, no deadline at all (60m); a frozen $deadline in Enter-HeavySlot did the same. Every variable of
    # the deadline path is now refused when a caller holds it AllScope, before anything is taken or launched.
    done = _stage_attempt(box, given, opts_line="$ErrorActionPreference = 'Continue'\n" + frozen + "\n")
    name = frozen.split()[1]
    assert done.returncode == 2, done.stdout + done.stderr
    assert f"BUILD_HEAVY_SLOT_REFUSED label=attr3-assemble:abc reason=caller-allscope-variable name={name} " in done.stdout, done.stdout + done.stderr
    assert _stub_calls(box) == [] and not box["marker"].exists()


# --- r5 (adversary pass on c0a8936e: A1 and A2, both introduced majors) ---------------------------------------------------------------

_FROZEN_CAP = "$ErrorActionPreference = 'Continue'\nNew-Variable HeavySlotMaxMinutes -Value 20000 -Option AllScope,ReadOnly\n"


@pytest.mark.parametrize("site, prelude, deadline, opts_line", [
    # The adversary's input (build-guard.ps1:1002 via :1097 and :1153): a caller froze the cap before loading the guard, and a far deadline.
    ("far-deadline", _FROZEN_CAP, "'2099-01-01T00:00:00Z'", ""),
    # :1101, the same cap read by the range check: an explicit 20000 min wait with no deadline.
    ("explicit-wait", _FROZEN_CAP, None, "$opts.HeavySlotWaitMinutes = 20000\n"),
])
def test_a_library_callers_frozen_cap_never_lifts_the_one_week_wait(box, site, prelude, deadline, opts_line) -> None:
    # adversary c0a8936e-A1: the guard's `$script:HeavySlotMaxMinutes = 10080` (:191) failed against the caller's read-only AllScope 20000, so
    # the deadline wait was clamped to 20000 (:1002), the range check accepted it (:1101) and heavy-slot got --wait 20000m with a 20015 min
    # hung-tool bound. The cap is now a literal inside Enter-HeavySlot: no name a caller can pre-seed is read for it.
    done = _stage_attempt(box, deadline, opts_line=opts_line, prelude=prelude)
    calls = _stub_calls(box)
    assert all(_wait_minutes(c) <= 10080 for c in calls), [c["argv"] for c in calls]
    if site == "far-deadline":
        assert done.returncode == 0, done.stdout + done.stderr
        [call] = calls
        assert _wait_minutes(call) == 10080.0, call["argv"]
    else:
        assert done.returncode == 2, done.stdout + done.stderr
        assert "BUILD_HEAVY_SLOT_REFUSED label=attr3-assemble:abc reason=invalid-option " in done.stdout and "from 0 to 10080" in done.stdout, done.stdout
        assert calls == [] and not box["marker"].exists()


@pytest.mark.parametrize("prelude, name, reason", [
    # :1156 (and :191's sibling): the hung-tool slack the caller froze, AllScope or only read-only in the scope the guard is loaded into.
    ("New-Variable HeavySlotGiveUpSlackMinutes -Value 20000 -Option AllScope,ReadOnly\n", "HeavySlotGiveUpSlackMinutes", "caller-frozen-variable"),
    ("New-Variable HeavySlotGiveUpSlackMinutes -Value 20000 -Option ReadOnly\n", "HeavySlotGiveUpSlackMinutes", "caller-frozen-variable"),
    # :1014, the guard list omitted every local but the deadline's: a frozen de-DE $inv made the launch-time wait a silent 0m (key3 sweep).
    ("New-Variable inv -Value ([Globalization.CultureInfo]::GetCultureInfo('de-DE')) -Option AllScope,ReadOnly\n", "inv", "caller-allscope-variable"),
    ("New-Variable maxMin -Value 20000 -Option AllScope,ReadOnly\n", "maxMin", "caller-allscope-variable"),
], ids=["slack-allscope", "slack-readonly", "inv-allscope", "maxMin-allscope"])
def test_a_library_callers_frozen_variable_of_the_wait_path_is_refused_before_anything_is_taken(box, prelude, name, reason) -> None:
    # adversary c0a8936e-A1, the class: every variable the wait path reads is either this function's own (refused when a caller holds the name
    # AllScope) or a script variable the guard set at load (refused when the caller froze it first, so the guard's own value never landed).
    done = _stage_attempt(box, "([DateTime]::UtcNow.AddMinutes(200.5)).ToString('o')", prelude="$ErrorActionPreference = 'Continue'\n" + prelude)
    assert done.returncode == 2, done.stdout + done.stderr
    assert f"BUILD_HEAVY_SLOT_REFUSED label=attr3-assemble:abc reason={reason} name={name} " in done.stdout, done.stdout + done.stderr
    assert _stub_calls(box) == [] and not box["marker"].exists()


@pytest.mark.parametrize("alias, deadline, expect_rc, low, high", [
    # build-guard.ps1:1017: an aliased deadline reader returned the options table, so an expired deadline became the ordinary 60 min wait.
    ("Get-HeavySlotDeadline", "'2000-01-01T00:00:00Z'", 3, 0.0, 0.0),
    # :1097 and :1153: an aliased wait helper.
    ("Get-HeavySlotWaitFromDeadline", "([DateTime]::UtcNow.AddMinutes(200)).ToString('o')", 0, 199.0, 200.0),
])
def test_a_library_callers_alias_never_replaces_the_deadline_path(box, alias, deadline, expect_rc, low, high) -> None:
    # adversary c0a8936e-A2 (its sibling input): a caller's alias outranks a function of the dot-sourced guard. The deadline path now calls no
    # helper by name: it is read and turned into the wait inside Enter-HeavySlot.
    prelude = f"Set-Alias -Name {alias} -Value Write-Output -Scope Global\n"
    done = _stage_attempt(box, deadline, prelude=prelude)
    assert done.returncode == expect_rc, done.stdout + done.stderr
    [call] = _stub_calls(box)
    assert low <= _wait_minutes(call) <= high, call["argv"]


def test_a_deadline_that_passes_while_the_holder_is_built_launches_with_zero_wait(box) -> None:
    # adversary 0919ae2e-A1 (its input): the launch-time sample of the deadline came BEFORE the holder command was built (:1168, whose
    # Get-Process is :679), so a holder step that ran past the deadline launched heavy-slot with a stale positive wait. The holder is now
    # built first; the sample is the last step before the launch.
    opts_line = ("$savedHolder = ${function:New-HeavySlotHolder}\n"
                 "function New-HeavySlotHolder { param([string]$ReadyFile, [string]$StopFile) [Threading.Thread]::Sleep(9000); & $savedHolder $ReadyFile $StopFile }\n")
    done = _stage_attempt(box, "[DateTime]::UtcNow.AddSeconds(4)", opts_line=opts_line)
    [call] = _stub_calls(box)
    assert _wait_minutes(call) == 0.0, call["argv"]
    assert done.returncode == 3, done.stdout + done.stderr
    assert "BUILD_HEAVY_SLOT_REQUEUE label=attr3-assemble:abc code=75 " in done.stdout, done.stdout


def test_a_holder_whose_tostring_is_slow_is_converted_before_the_deadline_sample(box) -> None:
    # adversary 9b7006d5-A2 (its input): the holder value was converted to text by the quoting AFTER the launch-time sample, so an object whose
    # ToString sleeps launched an expired deadline with a stale positive wait. Every argument is a [string] before the sample.
    opts_line = ("$savedHolder = ${function:New-HeavySlotHolder}\n"
                 "function New-HeavySlotHolder { param([string]$ReadyFile, [string]$StopFile) $o = [pscustomobject]@{ Encoded = (& $savedHolder $ReadyFile $StopFile) }\n"
                 "  $o | Add-Member -MemberType ScriptMethod -Name ToString -Value { [Threading.Thread]::Sleep(9000); $this.Encoded } -Force; $o }\n")
    done = _stage_attempt(box, "[DateTime]::UtcNow.AddSeconds(4)", opts_line=opts_line)
    [call] = _stub_calls(box)
    assert _wait_minutes(call) == 0.0, call["argv"]
    assert done.returncode == 3, done.stdout + done.stderr


# --- r6 (adversary pass on 84f4e8af: A1 and A2, both introduced majors; HUB-TICK 20261108T2350Z items 2 and 3) ----------------------

# Each case: the caller's session before the call, and how it calls the chain. The deadline is OMITTED on every call, so the chain must refuse
# it as missing (invalid-deadline DeadlineUtc=''): a caller's parameter default never supplies it, under any key.
_CHAIN_DEFAULT_CASES = {
    # adversary 9b7006d5-A1 (the r5 input): the plain entry under the chain's own name.
    "real-name": ("$PSDefaultParameterValues = @{{ 'Invoke-VenueStageChain.ps1:DeadlineUtc' = '2099-01-01T00:00:00Z' }}\n", "& '{chain}'"),
    # adversary 84f4e8af-A1 (its input): an alias of the chain, and the default under the alias's name.
    "alias": ("Set-Alias StartStage '{chain}'\n$PSDefaultParameterValues = @{{ 'StartStage:DeadlineUtc' = '2099-01-01T00:00:00Z' }}\n", "StartStage"),
    # its second input: a script-block default under the real name that empties the table while it binds, so a scan of the table made after
    # binding (the r5 refusal) finds nothing and the 2099 deadline is accepted.
    "scriptblock-clears": ("$PSDefaultParameterValues = @{{ 'Invoke-VenueStageChain.ps1:DeadlineUtc' = {{ $PSDefaultParameterValues.Clear(); "
                           "'2099-01-01T00:00:00Z' }} }}\n", "& '{chain}'"),
    # the same class under a wildcard key and a parameter-name wildcard.
    "scriptblock-wildcard": ("$PSDefaultParameterValues = @{{ '*:Dead*' = {{ '2099-01-01T00:00:00Z' }} }}\n", "& '{chain}'"),
}


@pytest.mark.parametrize("case", list(_CHAIN_DEFAULT_CASES))
def test_no_caller_parameter_default_ever_supplies_the_chain_deadline(box, case) -> None:
    # adversary 9b7006d5-A1 and 84f4e8af-A1: the r5 refusal compared each key's command part with the script's own name, after binding. An alias
    # key, or a script-block default that cleared the table while it bound, got past it, and both phases ran on the caller's 2099. The chain is
    # now a plain script (no [CmdletBinding()], no [Parameter()]): PowerShell applies $PSDefaultParameterValues only to cmdlets and advanced
    # functions or scripts, so no default binds any parameter of it, and no script-block default even runs.
    run, stage_one_path, env = _chain_box(box, 61)
    ran = box["dir"] / "child-ran.txt"
    stage_one_path.write_text(f"param([string]$Sha, [string]$Phase)\nAdd-Content -LiteralPath '{ran}' -Value $Phase\nexit 0\n", encoding="ascii")
    setup, call = _CHAIN_DEFAULT_CASES[case]
    script = (setup.format(chain=STAGE_CHAIN)
              + f"{call.format(chain=STAGE_CHAIN)} -Sha {_CHAIN_SHA} -StageOne '{stage_one_path}' -RetrySec 0 -MaxAttempts 1\n"
              "Write-Output \"rc=$LASTEXITCODE\"\n")
    done = subprocess.run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-Command", script],
                          capture_output=True, text=True, timeout=180, env=env, check=False)
    assert not ran.exists(), "a child ran on the caller's default deadline: " + done.stdout
    assert "rc=2" in done.stdout, done.stdout + done.stderr
    assert "STAGE_CHAIN_REFUSED reason=invalid-deadline DeadlineUtc='' is not" in done.stdout, done.stdout + done.stderr


def _param_attributes(path: Path) -> list:
    script = (f"$a = [System.Management.Automation.Language.Parser]::ParseFile('{path}', [ref]$null, [ref]$null)\n"
              "@($a.ParamBlock.Attributes) | ForEach-Object { 'BLOCK ' + $_.TypeName.FullName }\n"
              "@($a.ParamBlock.Parameters) | ForEach-Object { $p = $_.Name.VariablePath.UserPath; 'PARAM ' + $p; "
              "@($_.Attributes) | ForEach-Object { 'ATTR ' + $p + ' ' + $_.TypeName.FullName } }\n")
    done = subprocess.run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-Command", script],
                          capture_output=True, text=True, timeout=60, check=False)
    assert done.returncode == 0, done.stderr
    return [l.strip() for l in done.stdout.splitlines() if l.strip()]


def test_the_chain_is_a_plain_script_so_no_parameter_default_applies_to_it() -> None:
    # adversary 84f4e8af-A1, the class: any [CmdletBinding()] or [Parameter()] makes the chain an advanced script, and every parameter of an
    # advanced script takes the caller's defaults again. The checks Mandatory made are explicit refusals instead (the tests below).
    lines = _param_attributes(STAGE_CHAIN)
    assert any(l == "PARAM DeadlineUtc" for l in lines), lines
    advanced = [l for l in lines if (l.startswith("BLOCK ") or l.startswith("ATTR "))
                and l.split()[-1].lower().split(".")[-1] in ("cmdletbinding", "cmdletbindingattribute", "parameter", "parameterattribute")]
    assert advanced == [], advanced


@pytest.mark.parametrize("argv, reason", [
    (["-DeadlineUtc", "2099-01-01T00:00:00Z", "-StageOne", "{one}"], "invalid-sha"),
    (["-Sha", "0123456789abcdef0123456789abcdef01234567", "-DeadlineUtc", "2099-01-01T00:00:00Z", "-StageOne", "{one}",
      "-Bogus", "1"], "unknown-argument"),
    (["-Sha", "0123456789abcdef0123456789abcdef01234567", "-DeadlineUtc", "2099-01-01T00:00:00Z", "-StageOne", "{one}", "-Verbose"], "unknown-argument"),
], ids=["missing-sha", "unknown-parameter", "common-parameter"])
def test_a_plain_chain_still_refuses_a_missing_sha_and_any_unknown_argument(box, argv, reason) -> None:
    # What [Parameter(Mandatory)] and an advanced script's strict binding did, done explicitly: a missing -Sha and an argument the chain does not
    # declare (a typo, or a common parameter it no longer takes) are refused before anything runs.
    run, stage_one_path, env = _chain_box(box, 61)
    ran = box["dir"] / "child-ran.txt"
    stage_one_path.write_text(f"param([string]$Sha, [string]$Phase)\nAdd-Content -LiteralPath '{ran}' -Value $Phase\nexit 0\n", encoding="ascii")
    done = subprocess.run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-File", str(STAGE_CHAIN),
                           *[a.format(one=stage_one_path) for a in argv], "-RetrySec", "0", "-MaxAttempts", "1"],
                          capture_output=True, text=True, timeout=180, env=env, check=False)
    assert done.returncode == 2, done.stdout + done.stderr
    assert f"STAGE_CHAIN_REFUSED reason={reason}" in done.stdout, done.stdout + done.stderr
    assert not ran.exists() and _chain_status(run) == []


@pytest.mark.parametrize("which, mode", [("run-dir", "in-process"), ("run-dir", "file"), ("stage-one", "in-process")])
def test_a_path_on_another_provider_is_refused_never_read_against_the_process_directory(box, which, mode) -> None:
    # adversary 38afcbb2-A1 (its input is run-dir in-process; sibling :108 is stage-one): -RunDir Env:\tools resolved through the Environment
    # provider to the bare text 'tools', which [IO.Directory]::Exists read against the PROCESS directory, so the status file was written into
    # <process cwd>\tools. A path must resolve through the FileSystem provider to a fully qualified path, or the chain refuses it.
    run, stage_one_path, env = _chain_box(box, 61)
    ran = box["dir"] / "child-ran.txt"
    stage_one_path.write_text(f"param([string]$Sha, [string]$Phase)\nAdd-Content -LiteralPath '{ran}' -Value $Phase\nexit 0\n", encoding="ascii")
    proc_cwd = box["dir"] / "proc-cwd"
    (proc_cwd / "tools").mkdir(parents=True)
    (proc_cwd / "stage-one.ps1").write_text(stage_one_path.read_text(encoding="ascii"), encoding="ascii")
    args = (["-StageOne", str(stage_one_path), "-RunDir", "Env:\\tools"] if which == "run-dir"
            else ["-StageOne", "Env:\\stage-one.ps1", "-RunDir", str(run)])
    common = ["-Sha", _CHAIN_SHA, "-DeadlineUtc", "2099-01-01T00:00:00Z", *args, "-RetrySec", "0", "-MaxAttempts", "1"]
    if mode == "file":
        argv = [PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-File", str(STAGE_CHAIN), *common]
    else:
        quoted = " ".join(a if a.startswith("-") else "'" + a + "'" for a in common)
        argv = [PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-Command",
                f"Set-Location -LiteralPath '{box['dir']}'\n& '{STAGE_CHAIN}' {quoted}\nWrite-Output \"rc=$LASTEXITCODE\"\n"]
    done = subprocess.run(argv, capture_output=True, text=True, timeout=180, env=env, check=False, cwd=str(proc_cwd))
    reason = "run-dir-missing" if which == "run-dir" else "stage-one-missing"
    assert f"STAGE_CHAIN_REFUSED reason={reason}" in done.stdout, done.stdout + done.stderr
    assert (done.returncode == 2) if mode == "file" else ("rc=2" in done.stdout), done.stdout + done.stderr
    assert list((proc_cwd / "tools").iterdir()) == [], "the chain wrote into the process directory"
    assert not ran.exists() and _chain_status(run) == []


def test_the_assembler_takes_no_deadline_parameter_so_no_caller_default_can_supply_one() -> None:
    # adversary 84f4e8af-A1 sibling (playback-attr-3-cuda-assemble.ps1:240): the assembler is an advanced script, so an alias-keyed or
    # script-block caller default could bind -HeavySlotDeadlineUtc past the r5 key scan and replace the expired deadline the caller's environment
    # carried. No caller in the repo passed that parameter (the nightly and the chain hand the deadline over in the child's environment), so it
    # is gone: the deadline reaches the guard only as MLV_HEAVY_SLOT_DEADLINE_UTC, which no parameter default can touch.
    lines = _param_attributes(ATTR3_ASSEMBLE)
    params = [l.split()[1] for l in lines if l.startswith("PARAM ")]
    assert "SourceCommit" in params, lines
    assert [p for p in params if "deadline" in p.lower()] == [], params
    text = ATTR3_ASSEMBLE.read_text(encoding="utf-8")
    assert "HeavySlotDeadlineUtc" not in text and "caller-parameter-default" not in text
    # VENUE-STAGE-HEAVY-SLOT-RESERVE-FOR-VENUE-CHAINS-1: the table carries the heavy-slot class and its eta (exclusive-short, 12 min), and still no
    # deadline key: the pin is on the table's exact two entries, so a deadline option added here is a red test, as before.
    assert re.search(r"\$guardOptions = @\{ HeavySlotClass = 'exclusive-short'; HeavySlotEtaMinutes = 12 \}\r?\n"
                     r"Invoke-BuildGuard -Label \"attr3-assemble:\$\(\$names\.shortSha\)\" -RequestedJobs \$MakeJobs "
                     r"-Options \$guardOptions -Action", text), "the build runs under the guard with no deadline option of its own"


# adversary 84f4e8af-A2 (its input): a Library caller's ETS ToString on System.Double, which only the guard's own format string meets.
_ETS_DOUBLE_TOSTRING = (
    "Update-TypeData -TypeName System.Double -MemberType ScriptMethod -MemberName ToString -Force -Value {\n"
    "  if ($args.Count -ge 1 -and [string]$args[0] -ceq '0.##########') { return '20000' }\n"
    "  if ($args.Count -ge 2) { return [string]::Format([IFormatProvider]$args[1], '{0:' + [string]$args[0] + '}', [double]$this) }\n"
    "  if ($args.Count -eq 1) { return [string]::Format('{0:' + [string]$args[0] + '}', [double]$this) }\n"
    "  [string]::Format([Globalization.CultureInfo]::InvariantCulture, '{0}', [double]$this) }\n"
)


@pytest.mark.parametrize("deadline, low, high", [
    # build-guard.ps1:1169, the launch-time wait (and :1112, the first one).
    ("([DateTime]::UtcNow.AddMinutes(240)).ToString('o')", 239.0, 240.0),
    # :1112 and :1113 with no deadline: the 60 min default and the eta.
    (None, 60.0, 60.0),
], ids=["deadline", "default-wait"])
def test_a_callers_ets_tostring_on_double_never_changes_the_wait_or_eta(box, deadline, low, high) -> None:
    # adversary 84f4e8af-A2: --wait and --eta were written with $x.ToString(...), which a Library caller's Update-TypeData can replace, so
    # --wait 20000m (twice the one-week cap) reached heavy-slot with a 240 min deadline. They are written with [string]::Format now, which
    # ETS never sees, and each text is read back and must equal the minutes computed (within 0.01) and stay within the cap.
    done = _stage_attempt(box, deadline, prelude=_ETS_DOUBLE_TOSTRING)
    [call] = _stub_calls(box)
    assert low <= _wait_minutes(call) <= high, call["argv"]
    eta = call["argv"][call["argv"].index("--eta") + 1]
    assert eta != "20000m" and float(eta[:-1]) <= 10080, call["argv"]
    assert done.returncode in (0, 3), done.stdout + done.stderr


def test_nothing_but_net_calls_runs_between_the_deadline_sample_and_the_launch() -> None:
    # adversary 0919ae2e-A1, the class (siblings :1169 ForEach-Object and :679 Get-Process): any command between the launch-time sample and
    # Process.Start can take arbitrary time (or be a caller's), so the wait given would be stale. None is there.
    script = (f"$a = [System.Management.Automation.Language.Parser]::ParseFile('{GUARD}', [ref]$null, [ref]$null)\n"
              "$f = $a.Find({ param($n) $n -is [System.Management.Automation.Language.FunctionDefinitionAst] -and $n.Name -eq 'Enter-HeavySlot' }, $true)\n"
              "$sample = @($f.Body.FindAll({ param($n) $n -is [System.Management.Automation.Language.IfStatementAst] -and "
              "$n.Clauses[0].Item1.Extent.Text -eq '$deadline.At' }, $true))[-1]\n"
              "$start = $f.Body.Find({ param($n) $n -is [System.Management.Automation.Language.InvokeMemberExpressionAst] -and "
              "$n.Extent.Text -like '*Diagnostics.Process]::Start($psi)*' }, $true)\n"
              "Write-Output ('SAMPLE ' + $sample.Extent.StartOffset + ' ' + ($sample.Extent.Text -match 'UtcNow'))\n"
              "Write-Output ('START ' + $start.Extent.StartOffset)\n"
              "$f.Body.FindAll({ param($n) $n -is [System.Management.Automation.Language.CommandAst] }, $true) | "
              "Where-Object { $_.Extent.StartOffset -gt $sample.Extent.StartOffset -and $_.Extent.StartOffset -lt $start.Extent.StartOffset } | "
              "ForEach-Object { 'CMD ' + $_.Extent.Text }\n")
    done = subprocess.run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-Command", script],
                          capture_output=True, text=True, timeout=60, check=False)
    assert done.returncode == 0, done.stderr
    lines = done.stdout.splitlines()
    assert any(l.startswith("SAMPLE ") and l.endswith(" True") for l in lines), done.stdout
    assert any(l.startswith("START ") and int(l.split()[1]) > 0 for l in lines), done.stdout
    assert [l for l in lines if l.startswith("CMD ")] == [], done.stdout


def _function_ast_names(path: Path, function: str) -> tuple:
    script = (f"$a = [System.Management.Automation.Language.Parser]::ParseFile('{path}', [ref]$null, [ref]$null)\n"
              f"$f = $a.Find({{ param($n) $n -is [System.Management.Automation.Language.FunctionDefinitionAst] -and $n.Name -eq '{function}' }}, $true)\n"
              "$f.Body.FindAll({ param($n) $n -is [System.Management.Automation.Language.VariableExpressionAst] }, $true) | "
              "ForEach-Object { 'V ' + $_.VariablePath.UserPath }\n"
              "$f.Body.FindAll({ param($n) $n -is [System.Management.Automation.Language.CommandAst] }, $true) | ForEach-Object { 'C ' + $_.GetCommandName() }\n")
    done = subprocess.run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-Command", script],
                          capture_output=True, text=True, timeout=60, check=False)
    assert done.returncode == 0, done.stderr
    lines = [l.strip() for l in done.stdout.splitlines() if l.strip()]
    return {l[2:] for l in lines if l.startswith("V ")}, {l[2:] for l in lines if l.startswith("C ")}


def test_the_heavy_slot_guard_lists_cover_every_variable_enter_heavyslot_reads() -> None:
    # adversary c0a8936e-A1, the whole class: the first guard list must name every variable of Enter-HeavySlot, the second every script variable
    # it reads; the cap is a literal; and the removed helpers are called nowhere (adversary c0a8936e-A2).
    variables, commands = _function_ast_names(GUARD, "Enter-HeavySlot")
    text = GUARD.read_text(encoding="utf-8")
    guard = re.search(r"# CALLER-SHADOW GUARD, before that.*?\n\s*@\(([^)]*)\)\.Where\(.*?\n\s*@\(([^)]*)\)\.Where\(", text, re.S)
    assert guard, "the guard lists are missing"
    local_list = {n.strip().strip("'").lower() for n in guard.group(1).replace("\n", " ").split(",") if n.strip()}
    script_list = {n.strip().strip("'").lower() for n in guard.group(2).split(",") if n.strip()}
    automatic = {"_", "pid", "null", "true", "false", "executioncontext"}
    used_local = {v.lower() for v in variables if ":" not in v} - automatic
    used_script = {v.split(":", 1)[1].lower() for v in variables if v.lower().startswith("script:")}
    assert used_local - local_list == set(), sorted(used_local - local_list)
    assert used_script - script_list == set(), sorted(used_script - script_list)
    assert "HeavySlotMaxMinutes" not in text, "the one-week cap is a literal, never a script variable"
    assert not {"Get-HeavySlotDeadline", "Get-HeavySlotWaitFromDeadline"} & commands
    assert "function Get-HeavySlotDeadline" not in text and "function Get-HeavySlotWaitFromDeadline" not in text


def test_the_deadline_can_come_from_the_environment(box) -> None:
    deadline = "2099-01-01T00:00:00Z"
    done = _stage_attempt(box, extra={"MLV_HEAVY_SLOT_DEADLINE_UTC": deadline})
    assert done.returncode == 0, done.stdout + done.stderr
    [call] = _stub_calls(box)
    assert _wait_minutes(call) == 10080.0, "a far deadline is clamped to heavy-slot's one-week maximum"
    assert "deadline=2099-01-01T00:00:00" in done.stdout and " wait=10080m " in done.stdout, done.stdout


def test_an_options_deadline_outranks_the_environment(box) -> None:
    done = _stage_attempt(box, "([DateTime]::UtcNow.AddMinutes(200)).ToString('o')", extra={"MLV_HEAVY_SLOT_DEADLINE_UTC": "2099-01-01T00:00:00Z"})
    assert done.returncode == 0, done.stdout + done.stderr
    [call] = _stub_calls(box)
    assert 199 < _wait_minutes(call) <= 200, call["argv"]


def test_a_deadline_that_has_passed_waits_zero_and_is_still_a_typed_requeue(box) -> None:
    done = _stage_attempt(box, "([DateTime]::UtcNow.AddMinutes(-5)).ToString('o')")
    assert done.returncode == 3, done.stdout + done.stderr
    [call] = _stub_calls(box)
    assert _wait_minutes(call) == 0.0, call["argv"]
    assert "BUILD_HEAVY_SLOT_REQUEUE label=attr3-assemble:abc code=75 " in done.stdout
    assert " wait=0m " in done.stdout and " source=deadline " in done.stdout
    assert not box["marker"].exists()


def test_a_deadline_given_as_a_datetime_is_bounded_too(box) -> None:
    done = _stage_attempt(box, "[DateTime]::UtcNow.AddMinutes(180)")
    assert done.returncode == 0, done.stdout + done.stderr
    [call] = _stub_calls(box)
    assert 179 < _wait_minutes(call) <= 180, call["argv"]


@pytest.mark.parametrize("bad", ["not-a-date", "   x", "2026-13-45T99:00:00Z"])
def test_a_deadline_that_is_not_an_instant_is_refused_before_heavy_slot_starts(box, bad) -> None:
    done = _stage_attempt(box, f"'{bad}'")
    assert done.returncode == 2, done.stdout + done.stderr
    assert "BUILD_HEAVY_SLOT_REFUSED label=attr3-assemble:abc reason=invalid-option" in done.stdout
    assert "HeavySlotDeadlineUtc" in done.stdout
    assert _stub_calls(box) == [], "heavy-slot is never called"
    assert not box["marker"].exists()


def test_an_unspecified_kind_datetime_deadline_is_utc_not_the_hosts_local_time(box) -> None:
    # adversary cd45eeb5-A1: ConvertFrom-Json turns '2026-11-08T11:59:00' into an Unspecified [DateTime]; ToUniversalTime read it as LOCAL
    # time, so on a UTC-6 host a deadline a minute ago waited 359 min while the identical text waited 0.
    done = _stage_attempt(box, "[DateTime]::SpecifyKind([DateTime]::UtcNow.AddMinutes(-1), [DateTimeKind]::Unspecified)")
    assert done.returncode == 3, done.stdout + done.stderr
    [call] = _stub_calls(box)
    assert _wait_minutes(call) == 0.0, call["argv"]
    from_text = _stage_attempt(box, "([DateTime]::UtcNow.AddMinutes(-1)).ToString('yyyy-MM-ddTHH:mm:ss')")
    assert from_text.returncode == 3, from_text.stdout + from_text.stderr
    assert _wait_minutes(_stub_calls(box)[1]) == 0.0, "the same instant as zone-less text agrees"


def test_a_garbage_deadline_is_refused_even_when_the_shim_is_missing(box) -> None:
    # adversary cd45eeb5-A2: a named shim that does not exist failed the guard open BEFORE the deadline was read, so a garbage deadline
    # was silently ignored and the build ran without the bound (and without the machine slot).
    missing = str(box["dir"] / "no-such-dir" / "heavy-slot.cmd")
    done = _stage_attempt(box, "'not-a-date'", opts_line=f"$opts.HeavySlotCmd = '{missing}'\n")
    assert done.returncode == 2, done.stdout + done.stderr
    assert "BUILD_HEAVY_SLOT_REFUSED label=attr3-assemble:abc reason=invalid-option" in done.stdout and "HeavySlotDeadlineUtc" in done.stdout
    assert not box["marker"].exists() and _stub_calls(box) == []
    # control: a GOOD deadline with the same missing shim is still the documented fail-open build
    ok = _stage_attempt(box, "([DateTime]::UtcNow.AddMinutes(30)).ToString('o')", opts_line=f"$opts.HeavySlotCmd = '{missing}'\n")
    assert ok.returncode == 0, ok.stdout + ok.stderr
    assert box["marker"].exists() and "HEAVY_SLOT_WARN" in ok.stderr


# --- LANE-LOCAL-STAGE-CHAIN-DEADLINE-BYPASS-1 r2 (Dot 791-I1 item 2): the deadline's BOUNDARIES at the GUARD layer, via the ENVIRONMENT -----------
# The assembler and the stage chain hand the guard MLV_HEAVY_SLOT_DEADLINE_UTC (not the -HeavySlotDeadlineUtc option the tests above set), so each
# boundary is pinned on that path. The other layers' rows: tools/repo_hygiene/test_stage_assembler_requires_heavy_slot_deadline.py (absent/blank are
# STAGE_NO_HEAVY_SLOT_DEADLINE, exit 27; the rest pass the gate unjudged) and test_stage_chain_deadline_boundaries.py (the chain's invalid-deadline
# refusal and its UTC hand-over). This layer REFUSES only a malformed value; absent/blank is "no deadline" here (the assembler's gate refuses it
# upstream), and no layer refuses a deadline that is merely too close. build-guard.ps1 is not changed by this card.

def _env_deadline_attempt(box: dict, value: str) -> subprocess.CompletedProcess:
    return _stage_attempt(box, extra={"MLV_HEAVY_SLOT_DEADLINE_UTC": value})


def _wait_bound_line(done: subprocess.CompletedProcess) -> str:
    [line] = [l for l in done.stdout.splitlines() if l.startswith("BUILD_HEAVY_SLOT_WAIT_BOUND ")]
    return line


def test_boundary_absent_is_not_judged_by_the_guard_it_keeps_the_60_minute_default(box) -> None:
    done = _stage_attempt(box)
    assert done.returncode == 3, done.stdout + done.stderr
    assert "BUILD_HEAVY_SLOT_WAIT_BOUND" not in done.stdout
    assert [_wait_minutes(c) for c in _stub_calls(box)] == [60.0]


@pytest.mark.parametrize("blank", ["", "   ", "\t"], ids=["empty", "spaces", "tab"])
def test_boundary_blank_or_whitespace_is_read_as_none_by_the_guard(box, blank) -> None:
    done = _env_deadline_attempt(box, blank)
    assert done.returncode == 3, done.stdout + done.stderr
    assert "BUILD_HEAVY_SLOT_WAIT_BOUND" not in done.stdout
    assert [_wait_minutes(c) for c in _stub_calls(box)] == [60.0]


@pytest.mark.parametrize("bad", ["not-a-date", "2026-13-45T99:00:00Z", "tomorrow"])
def test_boundary_malformed_is_refused_by_the_guard_with_invalid_option_exit_2(box, bad) -> None:
    done = _env_deadline_attempt(box, bad)
    assert done.returncode == 2, done.stdout + done.stderr
    assert "BUILD_HEAVY_SLOT_REFUSED label=attr3-assemble:abc reason=invalid-option " in done.stdout
    assert f"HeavySlotDeadlineUtc '{bad}' is not a UTC instant" in done.stdout
    assert _stub_calls(box) == [] and not box["marker"].exists(), "nothing taken, nothing built"


def test_boundary_non_utc_offset_is_accepted_and_bounds_the_wait_by_the_same_instant(box) -> None:
    from datetime import datetime, timedelta, timezone
    instant = datetime.now(timezone.utc) + timedelta(minutes=240)
    local = instant.astimezone(timezone(timedelta(hours=5))).strftime("%Y-%m-%dT%H:%M:%S+05:00")
    done = _env_deadline_attempt(box, local)
    assert done.returncode == 0, done.stdout + done.stderr
    [call] = _stub_calls(box)
    assert 238 < _wait_minutes(call) <= 240, call["argv"]
    bound = _wait_bound_line(done)
    assert instant.strftime("%Y-%m-%dT%H:%M:") in bound and "Z " in bound, (instant, bound)


def test_boundary_already_expired_is_one_zero_wait_attempt_never_the_60_minute_default(box) -> None:
    done = _env_deadline_attempt(box, "2000-01-01T00:00:00Z")
    assert done.returncode == 3, done.stdout + done.stderr
    assert [_wait_minutes(c) for c in _stub_calls(box)] == [0.0]
    assert " wait=0m " in done.stdout and " source=deadline " in done.stdout
    assert not box["marker"].exists()


def test_boundary_expiring_inside_a_minimum_build_window_is_not_refused_unproved_contract_limit(box) -> None:
    # UNPROVED CONTRACT LIMIT, pinned as it is: nothing enforces a minimum build window. A deadline two minutes out is a ~2 min wait, not a refusal;
    # a build that cannot finish by then simply loses its turn or runs past the deadline. A layer that starts refusing turns this test red.
    from datetime import datetime, timedelta, timezone
    soon = (datetime.now(timezone.utc) + timedelta(minutes=2)).strftime("%Y-%m-%dT%H:%M:%SZ")
    done = _env_deadline_attempt(box, soon)
    assert "BUILD_HEAVY_SLOT_REFUSED" not in done.stdout, done.stdout
    [call] = _stub_calls(box)
    assert 0 < _wait_minutes(call) <= 2, call["argv"]


def test_boundary_valid_passes_through_unchanged_and_the_first_ticket_is_admitted(box) -> None:
    from datetime import datetime, timedelta, timezone
    deadline = (datetime.now(timezone.utc) + timedelta(minutes=240)).strftime("%Y-%m-%dT%H:%M:%SZ")
    done = _env_deadline_attempt(box, deadline)
    assert done.returncode == 0, done.stdout + done.stderr
    [call] = _stub_calls(box)
    assert 239 < _wait_minutes(call) <= 240, call["argv"]
    assert f" deadline={deadline[:-1]}" in _wait_bound_line(done) and box["marker"].exists()


def test_the_wait_is_taken_from_the_deadline_at_launch_not_before_a_slow_diagnostic(box) -> None:
    # adversary cd45eeb5-A3: the wait was computed, then a diagnostic or probe could take seconds, then heavy-slot started with the stale
    # figure, so its queue timeout landed after the driver's deadline. Here the held-slot probe takes 3 s; the deadline is 4 s out, so
    # the wait given to heavy-slot must be about 1 s (0.017 min), not 4 s (0.067 min).
    done = _stage_attempt(
        box, "[DateTime]::UtcNow.AddSeconds(4)",
        opts_line="function Test-HeavySlotHeldCanonical { param($h) Start-Sleep -Seconds 3; return '' }\n",
        extra={"HEAVY_SLOT_HELD": "stub-1:1"},
    )
    assert done.returncode in (0, 3), done.stdout + done.stderr
    [call] = _stub_calls(box)
    assert _wait_minutes(call) < 0.04, call["argv"]
    # A loaded host can spend the remaining second before the sample, so a correct figure is 0m as well as 0.0Nm (Dot I1, 8793a97).
    assert re.search(r" wait=(?:0|0\.0\d+)m ", done.stdout), done.stdout


@pytest.mark.parametrize("deadline_expr", ["[DateTime]::UtcNow.AddSeconds(2)", "[DateTime]::UtcNow.AddMinutes(-5)"])
def test_a_deadline_that_has_passed_by_the_launch_gets_exactly_a_zero_wait(box, deadline_expr) -> None:
    # Dot I1 (8793a97): the deterministic form of the slow-diagnostic test. The held-slot probe takes 3 s, so a deadline 2 s out has
    # passed whatever the host speed, and the wait handed to heavy-slot must be exactly 0m. A wait computed BEFORE the probe (the
    # stale sample the test above exists to catch) is still positive for the 2 s deadline and fails here; the -5 min deadline is the
    # driver's deadline already in the past, which every ordering reads as 0m.
    done = _stage_attempt(
        box, deadline_expr,
        opts_line="function Test-HeavySlotHeldCanonical { param($h) Start-Sleep -Seconds 3; return '' }\n",
        extra={"HEAVY_SLOT_HELD": "stub-1:1"},
    )
    assert done.returncode in (0, 3), done.stdout + done.stderr
    [call] = _stub_calls(box)
    assert call["argv"][call["argv"].index("--wait") + 1] == "0m", call["argv"]
    assert re.search(r" wait=0m source=deadline ", done.stdout), done.stdout


def test_a_blank_deadline_option_changes_nothing(box) -> None:
    done = _stage_attempt(box, "''")
    assert done.returncode == 3, done.stdout + done.stderr
    [call] = _stub_calls(box)
    assert _wait_minutes(call) == 60.0
    assert "BUILD_HEAVY_SLOT_WAIT_BOUND" not in done.stdout


def test_the_attr3_assembler_hands_its_deadline_to_the_guard() -> None:
    # r6 (adversary 84f4e8af-A1 sibling): the deadline reaches the guard through the environment only (MLV_HEAVY_SLOT_DEADLINE_UTC, which
    # the guard reads itself); the assembler's -HeavySlotDeadlineUtc parameter is gone, so no caller default can supply one.
    text = ATTR3_ASSEMBLE.read_text(encoding="utf-8")
    assert "HeavySlotDeadlineUtc" not in text, "the assembler declares and sets no deadline of its own"
    assert re.search(r"Invoke-BuildGuard -Label \"attr3-assemble:\$\(\$names\.shortSha\)\" -RequestedJobs \$MakeJobs -Options \$guardOptions -Action", text), \
        "the build runs under the guard"
    assert "$env:MLV_HEAVY_SLOT_DEADLINE_UTC" in GUARD.read_text(encoding="utf-8"), "the guard reads the inherited deadline itself"


# --- r3 (sol key on d2543b8a, blocker): the FULL staging chain, driver -> stage chain -> stage one -> assembler -> build-guard ------
# The incident chain (lane-HFR-NATIVE-60FPS-FULLRES-1-r31): venue-driver.ps1:24 passed -DeadlineUtc to its stage-chain copy, which
# called stage-one.ps1 without it (:17), which called the assembler without it (:78), so the guard waited its 60 min default, was
# refused, and stage-chain.ps1:22 asked for a FRESH ticket 300 s later. The fixtures below are that shape: the stage-one copy and the
# assembler omit the deadline exactly as the incident's did, and the assembler takes the real guard the way the tracked one does.
# Only heavy-slot is a stub (the scripted 'queued' mode: no real time passes, the real machine slot is never touched).

_CHAIN_SHA = "0123456789abcdef0123456789abcdef01234567"

_FIX_ASSEMBLER = (
    # r6: like the tracked assembler, no deadline parameter; the guard reads the inherited MLV_HEAVY_SLOT_DEADLINE_UTC.
    "param([string]$SourceCommit, [string]$DllPairDir, [string]$OutDir, [switch]$SkipLaunchProbe)\n"
    ". $env:FIX_GUARD -Library\n"
    "$guardOptions = @{ LockPath = $env:FIX_LOCK; MemoryProbeFile = $env:FIX_MEM; ProcessTableFile = $env:FIX_TABLE; HostLogicalProcessors = 32; HeavySlotSha256 = $env:FIX_SHA; PollSeconds = 0.2 }\n"
    "Invoke-BuildGuard -Label 'attr3-assemble:0123456789ab' -Options $guardOptions -Action { param($Jobs) "
    "Write-Output \"RESULT=ASSEMBLE_OK SOURCE=$SourceCommit\" }\n"
)

# The incident's stage-one.ps1 shape: param(Sha, Phase), no deadline anywhere; the assembler call of its line 78, the refusal regex of :81.
_FIX_STAGE_ONE = (
    "param([Parameter(Mandatory = $true)][string]$Sha, [Parameter(Mandatory = $true)][ValidateSet('dll', 'stage')][string]$Phase)\n"
    "$ErrorActionPreference = 'Stop'\n"
    "function Done([string]$Outcome, [int]$Code, [string]$Extra = '') { [Console]::Out.WriteLine(\"STAGE_ONE_RESULT phase=$Phase sha=$Sha outcome=$Outcome $Extra\".Trim()); exit $Code }\n"
    "Add-Content -LiteralPath $env:FIX_STAGE_ONE_LOG -Value \"phase=$Phase hsdeadline=$env:MLV_HEAVY_SLOT_DEADLINE_UTC param=$($PSBoundParameters.ContainsKey('DeadlineUtc'))\"\n"
    "if ($Phase -eq 'dll') { Done 'DLLPAIR_HARVESTED' 0 'dir=fixture' }\n"
    "$out = & $env:FIX_PWSH -NoProfile -NonInteractive -File $env:FIX_ASSEMBLER -SourceCommit $Sha -DllPairDir 'fixture' -OutDir 'fixture' -SkipLaunchProbe 2>&1 | ForEach-Object { [string]$_ }\n"
    "$ax = $LASTEXITCODE\n"
    "$out | ForEach-Object { [Console]::Out.WriteLine($_) }\n"
    "$guard = @($out | Where-Object { $_ -match '^(BUILD_MEM_REFUSED|BUILD_SLOT_BUSY|BUILD_HEAVY_SLOT_REQUEUE|BUILD_HEAVY_SLOT_COULD_NOT_CHECK)\\b' })\n"
    "if ($guard.Count -gt 0 -and $ax -ne 0) { Done 'BUILD_GUARD_REFUSED' 3 }\n"
    "if ($ax -ne 0) { Done 'ASSEMBLE_FAILED' 1 \"exit=$ax\" }\n"
    "Done 'STAGE_OK' 0 ('manifest=' + ('a' * 64))\n"
)


def _chain_box(box: dict, queue_min: int, stage_one: str = _FIX_STAGE_ONE, extra: dict = None) -> tuple:
    run = box["dir"] / "run"
    run.mkdir(exist_ok=True)
    assembler = box["dir"] / "assemble.ps1"
    assembler.write_text(_FIX_ASSEMBLER, encoding="ascii")
    stage_one_path = run / "stage-one.ps1"
    stage_one_path.write_text(stage_one, encoding="ascii")
    env = _env(heavy_slot=HEAVY_STUB, extra={
        "STUB_HEAVY_SLOT_MODE": "queued", "STUB_HEAVY_SLOT_QUEUE_MIN": str(queue_min), "STUB_HEAVY_SLOT_LOG": str(box["dir"] / "stub.log"),
        "FIX_GUARD": str(GUARD), "FIX_LOCK": str(box["lock"]), "FIX_MEM": _write_json(box["dir"] / "memory.json", OK_MEMORY),
        "FIX_TABLE": _write_json(box["dir"] / "table.json", []), "FIX_SHA": _stub_sha(), "FIX_PWSH": PWSH,
        "FIX_ASSEMBLER": str(assembler), "FIX_STAGE_ONE_LOG": str(box["dir"] / "stage-one.calls"),
        **(extra or {}),
    })
    return run, stage_one_path, env


def _run_chain(box: dict, queue_min: int, deadline: str, stage_one: str = _FIX_STAGE_ONE, extra: dict = None,
               chain_args: list = ()) -> tuple:
    # The venue driver's call (venue-driver.ps1:24), aimed at the TRACKED chain instead of a run-dir copy.
    run, stage_one_path, env = _chain_box(box, queue_min, stage_one, extra)
    done = subprocess.run(
        [PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-File", str(STAGE_CHAIN), "-Sha", _CHAIN_SHA, "-DeadlineUtc", deadline,
         "-StageOne", str(stage_one_path), "-RetrySec", "0", "-MaxAttempts", "2", *chain_args],
        capture_output=True, text=True, timeout=180, env=env, check=False,
    )
    return done, run


def _chain_status(run: Path) -> list:
    status = run / f"stage-status-{_CHAIN_SHA[:8]}.txt"
    return status.read_text(encoding="utf-8").splitlines() if status.exists() else []


def _chain_stage_logs(run: Path) -> str:
    return "\n".join(p.read_text(encoding="utf-8", errors="replace") for p in sorted(run.glob(f"stage-{_CHAIN_SHA[:8]}-stage-*.out.txt")))


def _future(minutes: int) -> str:
    from datetime import datetime, timedelta, timezone
    return (datetime.now(timezone.utc) + timedelta(minutes=minutes)).strftime("%Y-%m-%dT%H:%M:%SZ")


@pytest.mark.parametrize("queue_min", [61, 130, 180])
def test_the_driver_deadline_reaches_the_first_heavy_slot_ticket_through_the_full_stage_chain(box, queue_min) -> None:
    # RED on d2543b8a: there is no tracked chain, and the incident's copy dropped the deadline (control below). GREEN: the stage-one copy
    # and the assembler still omit it, yet the guard's first ticket waits what is left of the driver's deadline, not 60 min.
    done, run = _run_chain(box, queue_min, _future(240))
    status = _chain_status(run)
    assert done.returncode == 0, done.stdout + done.stderr + "\n".join(status)
    assert status and status[-1].endswith("STAGE_CHAIN_DONE"), status
    assert any(f"sha={_CHAIN_SHA} outcome=STAGE_OK manifest=" + "a" * 64 in line for line in status), status
    [call] = _stub_calls(box)  # ONE ticket: never discarded for a fresh one
    assert 239 < _wait_minutes(call) <= 240, call["argv"]
    logs = _chain_stage_logs(run)
    bound = [line for line in logs.splitlines() if line.startswith("BUILD_HEAVY_SLOT_WAIT_BOUND ")]
    assert len(bound) == 1 and " source=deadline " in bound[0] and " default=60m " in bound[0], logs
    assert "BUILD_HEAVY_SLOT_REQUEUE" not in logs, logs


@pytest.mark.parametrize("queue_min", [61, 130, 180])
def test_no_deadline_control_the_incident_stage_one_alone_keeps_the_60m_default_and_loses_the_ticket(box, queue_min) -> None:
    # The incident's stage-chain.ps1:17 call: stage-one with no deadline and nothing exported. Unchanged by this card: 60 min, refused
    # (heavy-slot 75), a typed capacity exit 3, which the incident's copy turned into a 300 s sleep and a FRESH ticket.
    run, stage_one_path, env = _chain_box(box, queue_min)
    done = subprocess.run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-File", str(stage_one_path), "-Sha", _CHAIN_SHA, "-Phase", "stage"],
                          capture_output=True, text=True, timeout=180, env=env, check=False)
    assert done.returncode == 3, done.stdout + done.stderr
    assert "BUILD_HEAVY_SLOT_REQUEUE label=attr3-assemble:0123456789ab code=75 " in done.stdout
    assert "STAGE_ONE_RESULT phase=stage sha=" + _CHAIN_SHA + " outcome=BUILD_GUARD_REFUSED" in done.stdout
    assert "BUILD_HEAVY_SLOT_WAIT_BOUND" not in done.stdout
    [call] = _stub_calls(box)
    assert _wait_minutes(call) == 60.0, call["argv"]


def test_the_chain_deadline_replaces_an_ambient_one_and_reaches_a_stage_one_that_declares_it(box) -> None:
    # An inherited value from some other caller (here long past) must not bound this chain's build; a stage-one that declares
    # -DeadlineUtc is also handed it as a parameter (one with a fixed param list, as above, is not: that would not bind).
    declares = _FIX_STAGE_ONE.replace("[string]$Phase)\n", "[string]$Phase, [string]$DeadlineUtc = '')\n", 1)
    deadline = _future(200)
    done, run = _run_chain(box, 130, deadline, stage_one=declares, extra={"MLV_HEAVY_SLOT_DEADLINE_UTC": "2000-01-01T00:00:00Z"})
    assert done.returncode == 0, done.stdout + done.stderr + "\n".join(_chain_status(run))
    [call] = _stub_calls(box)
    assert 199 < _wait_minutes(call) <= 200, call["argv"]
    calls = (box["dir"] / "stage-one.calls").read_text(encoding="utf-8").splitlines()
    assert len(calls) == 2 and all(" param=True" in c and f"hsdeadline={deadline[:19]}" in c for c in calls), calls


def test_the_chain_restores_the_callers_environment_when_run_in_process(box) -> None:
    run, stage_one_path, env = _chain_box(box, 61, extra={"MLV_HEAVY_SLOT_DEADLINE_UTC": "keep-me"})
    script = (f"& '{STAGE_CHAIN}' -Sha {_CHAIN_SHA} -DeadlineUtc '{_future(120)}' -StageOne '{stage_one_path}' -RetrySec 0 -MaxAttempts 1\n"
              "Write-Output \"after=$env:MLV_HEAVY_SLOT_DEADLINE_UTC rc=$LASTEXITCODE\"\n")
    done = subprocess.run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-Command", script],
                          capture_output=True, text=True, timeout=180, env=env, check=False)
    assert "after=keep-me rc=0" in done.stdout, done.stdout + done.stderr


def test_the_nightly_hands_its_deadline_to_the_assembler_child_only_never_its_own_process() -> None:
    # adversary 8eb98036-A3 sibling (Invoke-VenueStageNightly.ps1:581): the nightly set the deadline in its own process environment around
    # the assembler call, the same shared-state shape as the chain; it is now a per-child environment entry of Invoke-Child.
    text = (REPO_ROOT / "tools" / "profiling" / "dual-venue" / "Invoke-VenueStageNightly.ps1").read_text(encoding="utf-8")
    assert not re.search(r"\$env:MLV_HEAVY_SLOT_DEADLINE_UTC\s*=", text), "no process-wide assignment"
    assert "SetEnvironmentVariable('MLV_HEAVY_SLOT_DEADLINE_UTC'" not in text
    assert re.search(r"Invoke-Child 'assemble' \$Assembler @\([^)]*\) -ChildEnv @\{ MLV_HEAVY_SLOT_DEADLINE_UTC = ", text), "the assembler child gets it"
    chain = STAGE_CHAIN.read_text(encoding="utf-8")
    assert not re.search(r"\$env:MLV_HEAVY_SLOT_DEADLINE_UTC\s*=", chain)


def test_the_chain_leaves_the_callers_environment_alone_even_when_remove_item_is_whatif(box) -> None:
    # adversary 8eb98036-A2: the restore was Remove-Item Env:..., which an inherited $PSDefaultParameterValues['Remove-Item:WhatIf'] turns into
    # a no-op, so the chain's deadline stayed in the caller and its next ordinary guard call waited a week instead of 60 min.
    run, stage_one_path, env = _chain_box(box, 61)
    script = ("$PSDefaultParameterValues['Remove-Item:WhatIf'] = $true\n"
              f"& '{STAGE_CHAIN}' -Sha {_CHAIN_SHA} -DeadlineUtc '{_future(120)}' -StageOne '{stage_one_path}' -RetrySec 0 -MaxAttempts 1\n"
              "Write-Output \"after=[$([Environment]::GetEnvironmentVariable('MLV_HEAVY_SLOT_DEADLINE_UTC'))] rc=$LASTEXITCODE\"\n")
    done = subprocess.run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-Command", script],
                          capture_output=True, text=True, timeout=180, env=env, check=False)
    assert "after=[] rc=0" in done.stdout, done.stdout + done.stderr


def test_the_chain_deadline_is_never_visible_to_another_runspace_of_the_callers_process(box) -> None:
    # adversary 8eb98036-A3: the deadline was set in the PROCESS environment for the whole run, so a second chain (or any child) started from
    # another runspace of the same host inherited THIS chain's deadline. It is now set only in each stage-one child's own environment.
    run, stage_one_path, env = _chain_box(box, 61)
    flag = box["dir"] / "chain-done.flag"
    script = (
        "$job = Start-ThreadJob -ScriptBlock { param($flag) $seen = 0; $end = (Get-Date).AddSeconds(120)\n"
        "  while (-not (Test-Path -LiteralPath $flag) -and (Get-Date) -lt $end) { if ([Environment]::GetEnvironmentVariable('MLV_HEAVY_SLOT_DEADLINE_UTC')) { $seen++ }; Start-Sleep -Milliseconds 20 }\n"
        "  $seen } -ArgumentList '" + str(flag) + "'\n"
        f"& '{STAGE_CHAIN}' -Sha {_CHAIN_SHA} -DeadlineUtc '{_future(120)}' -StageOne '{stage_one_path}' -RetrySec 0 -MaxAttempts 1\n"
        "$rc = $LASTEXITCODE\n"
        f"New-Item -ItemType File -Path '{flag}' | Out-Null\n"
        "Write-Output \"seen=$(Receive-Job $job -Wait -AutoRemoveJob) rc=$rc\"\n"
    )
    done = subprocess.run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-Command", script],
                          capture_output=True, text=True, timeout=240, env=env, check=False)
    assert "seen=0 rc=0" in done.stdout, done.stdout + done.stderr
    [call] = _stub_calls(box)
    assert 119 < _wait_minutes(call) <= 120, "the child still got the deadline"


def test_a_relative_run_dir_is_the_powershell_location_not_the_process_directory(box) -> None:
    # adversary 3c9ea703-A1: Test-Path accepted -RunDir '.' against PowerShell's location, but the status and log paths reached .NET relative
    # and landed in the PROCESS working directory, so the chain could exit 0 with its evidence somewhere the driver never reads.
    run, stage_one_path, env = _chain_box(box, 61)
    script = (f"Set-Location -LiteralPath '{run}'\n"
              f"& '{STAGE_CHAIN}' -Sha {_CHAIN_SHA} -DeadlineUtc '{_future(120)}' -StageOne '{stage_one_path}' -RunDir '.' -RetrySec 0 -MaxAttempts 1\n"
              "Write-Output \"rc=$LASTEXITCODE\"\n")
    done = subprocess.run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-Command", script],
                          capture_output=True, text=True, timeout=180, env=env, check=False, cwd=str(box["dir"]))
    assert "rc=0" in done.stdout, done.stdout + done.stderr
    assert _chain_status(run) and _chain_status(run)[-1].endswith("STAGE_CHAIN_DONE"), done.stdout
    assert not list(box["dir"].glob(f"stage-status-*")) and not list(box["dir"].glob(f"stage-{_CHAIN_SHA[:8]}-*")), \
        "nothing written in the process directory"


def test_each_attempt_log_is_created_new_under_a_unique_name() -> None:
    # adversary 3c9ea703-A2: two chains on one run dir and sha that sample the same millisecond chose the same log name; one overwrote the
    # other's output and could record the other's manifest beside its own exit code. The name now carries this process and a fresh GUID, and
    # the file is created with CreateNew, so a collision is a failure (STAGE_CHAIN_FAILED), never a shared file.
    text = STAGE_CHAIN.read_text(encoding="utf-8")
    assert "[Guid]::NewGuid().ToString('N')" in text and "$PID" in text
    assert "[IO.FileMode]::CreateNew" in text


def test_a_run_dir_the_chain_cannot_write_is_refused_not_reported_staged(box) -> None:
    # adversary 8eb98036-A1: with the status file and the stage logs unwritable, neither child started, $LASTEXITCODE was the caller's stale 0,
    # and the chain returned 0 for a build that never ran. The run dir denies file creation here; the stage-one would exit 9 if it ran.
    run, stage_one_path, env = _chain_box(box, 61, stage_one="param([string]$Sha, [string]$Phase)\nexit 9\n")
    user = os.environ.get("USERNAME")
    subprocess.run(["icacls", str(run), "/deny", f"{user}:(WD,AD)"], capture_output=True, check=True)
    try:
        script = (f"$global:LASTEXITCODE = 0\n& '{STAGE_CHAIN}' -Sha {_CHAIN_SHA} -DeadlineUtc '2099-01-01T00:00:00Z' -StageOne '{stage_one_path}' "
                  "-RetrySec 0 -MaxAttempts 1\nWrite-Output \"rc=$LASTEXITCODE\"\n")
        done = subprocess.run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-Command", script],
                              capture_output=True, text=True, timeout=180, env=env, check=False)
    finally:
        subprocess.run(["icacls", str(run), "/remove:d", user], capture_output=True, check=False)
    assert "rc=0" not in done.stdout, done.stdout + done.stderr
    assert re.search(r"rc=[12]\b", done.stdout), done.stdout + done.stderr
    assert "STAGE_CHAIN_REFUSED reason=run-dir-unwritable" in done.stdout or "STAGE_CHAIN_FAILED" in done.stdout, done.stdout + done.stderr


@pytest.mark.parametrize("bad", ["not-a-date", "11/8/2026", "15:30", "", "2099-01-01T00:00:00.Z", "2099-01-01T00:00:00Z junk"])
def test_a_chain_deadline_that_is_not_an_iso_instant_is_refused_before_anything_runs(box, bad) -> None:
    done, run = _run_chain(box, 61, bad)
    assert done.returncode == 2, done.stdout + done.stderr
    assert "STAGE_CHAIN_REFUSED reason=invalid-deadline" in done.stdout + done.stderr
    assert not (box["dir"] / "stage-one.calls").exists() and _stub_calls(box) == []


def test_no_attempt_starts_once_the_chain_deadline_has_passed(box) -> None:
    done, run = _run_chain(box, 61, "2000-01-01T00:00:00Z")
    assert done.returncode == 3, done.stdout + done.stderr
    assert any("STAGE_FAILED deadline-passed phase=dll" in line for line in _chain_status(run)), _chain_status(run)
    assert not (box["dir"] / "stage-one.calls").exists() and _stub_calls(box) == []


def test_a_capacity_refusal_is_retried_and_ends_typed_after_max_attempts(box) -> None:
    # The retry rule of the incident copy (exit 3 = capacity, retry until the deadline) is kept; -MaxAttempts bounds it. A deadline
    # shorter than the queue is still refused on its first ticket (the bound is the deadline, the queue is longer).
    done, run = _run_chain(box, 180, _future(90))
    assert done.returncode == 3, done.stdout + done.stderr
    status = _chain_status(run)
    assert any("STAGE_FAILED capacity-attempts-exhausted phase=stage attempts=2" in line for line in status), status
    calls = _stub_calls(box)
    assert len(calls) == 2 and all(88 < _wait_minutes(c) <= 90 for c in calls), [c["argv"] for c in calls]


# --- r4 (adversary pass on 9528e35b: A1, A2, both introduced majors) --------------------------------------------------------------

def test_a_deadline_that_passes_while_the_attempt_log_is_made_starts_no_child(box) -> None:
    # adversary 9528e35b-A1: the loop checked the deadline (:102), then built the log path and created the log (:104, :80), then launched the
    # child (:81) with no second check, so prelaunch work that ran past the deadline (a slow share) still started an attempt after it.
    # r5: the delay was a caller's global Join-Path, which the chain no longer calls (adversary c0a8936e-A2), and sat BEFORE the log was
    # created, so a check moved above the create stayed green (Dot nit; sol and key3 hardening). The chain's own test seam now holds the
    # attempt AFTER its log is created: the deadline check must come after the create, as the last step before the launch.
    run, stage_one_path, env = _chain_box(box, 61)
    ran = box["dir"] / "child-ran.txt"
    stage_one_path.write_text(f"param([string]$Sha, [string]$Phase)\nAdd-Content -LiteralPath '{ran}' -Value $Phase\nexit 0\n", encoding="ascii")
    script = (
        "$d = [DateTime]::UtcNow.AddSeconds(6)\n"
        f"& '{STAGE_CHAIN}' -Sha {_CHAIN_SHA} -DeadlineUtc $d.ToString('o') -StageOne '{stage_one_path}' -RetrySec 0 -MaxAttempts 1 -HoldAfterLogMsForTest 9000\n"
        "Write-Output \"rc=$LASTEXITCODE\"\n"
    )
    done = subprocess.run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-Command", script],
                          capture_output=True, text=True, timeout=180, env=env, check=False)
    status = _chain_status(run)
    assert list(run.glob(f"stage-{_CHAIN_SHA[:8]}-dll-*.out.txt")), "the attempt log was never created, so the hold proves nothing: " + done.stdout + done.stderr
    assert not ran.exists(), "a child started after the deadline: " + ran.read_text(encoding="utf-8")
    assert "rc=3" in done.stdout, done.stdout + done.stderr + "\n".join(status)
    assert any("STAGE_FAILED deadline-passed-before-launch phase=dll attempt=1" in line for line in status), status
    assert not any("STAGE_CHAIN_DONE" in line for line in status), status


@pytest.mark.parametrize("name, value, refused", [
    ("rc", "0", False), ("MlvStageChainExitCode", "0", True), ("code", "0", True), ("phaseDone", "$true", True)])
def test_an_allscope_read_only_caller_variable_never_masks_a_failing_child(box, name, value, refused) -> None:
    # adversary 9528e35b-A2 (its input is the rc case): an in-process caller's `New-Variable rc -Value 0 -Option AllScope,ReadOnly` was copied
    # into the chain's scope, so `$rc = 1` failed under Continue and the chain exited 0 after its stage-one exited 9. The chain no longer has an
    # $rc: the exit code is $script:MlvStageChainExitCode, and that name, like `code` (the child's exit) and `phaseDone`, is refused before
    # anything runs when a caller holds it AllScope. A failing child is never reported as a success either way.
    run, stage_one_path, env = _chain_box(box, 61, stage_one="param([string]$Sha, [string]$Phase)\nexit 9\n")
    script = (f"New-Variable -Name {name} -Value {value} -Option AllScope,ReadOnly\n"
              f"& '{STAGE_CHAIN}' -Sha {_CHAIN_SHA} -DeadlineUtc '2099-01-01T00:00:00Z' -StageOne '{stage_one_path}' -RetrySec 0 -MaxAttempts 1\n"
              "Write-Output \"rc=$LASTEXITCODE\"\n")
    done = subprocess.run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-Command", script],
                          capture_output=True, text=True, timeout=180, env=env, check=False)
    status = _chain_status(run)
    assert not any("STAGE_CHAIN_DONE" in line for line in status), status
    if refused:
        assert "rc=2" in done.stdout, done.stdout + done.stderr + "\n".join(status)
        assert f"STAGE_CHAIN_REFUSED reason=caller-allscope-variable name={name} " in done.stdout, done.stdout + done.stderr
        assert status == [], "refused before the status file is written"
    else:
        assert "rc=1" in done.stdout, done.stdout + done.stderr + "\n".join(status)
        assert any("STAGE_FAILED phase=dll" in line for line in status), status


def test_caller_parameter_defaults_never_hide_an_allscope_deadline_from_the_guard(box) -> None:
    # adversary f05a6892-A1 (its input): $PSDefaultParameterValues['Get-Variable:ValueOnly'] made the guard's Get-Variable return the bare value,
    # so the AllScope option was never seen; the read-only caller $deadline (2099) then survived the chain's own assignment, and a deadline
    # passed as 2000-01-01 ran both phases and returned 0. The guard now reads the session state directly and calls no cmdlet.
    run, stage_one_path, env = _chain_box(box, 61)
    ran = box["dir"] / "child-ran.txt"
    stage_one_path.write_text(f"param([string]$Sha, [string]$Phase)\nAdd-Content -LiteralPath '{ran}' -Value $Phase\nexit 0\n", encoding="ascii")
    script = ("$PSDefaultParameterValues['Get-Variable:ValueOnly'] = $true\n"
              "New-Variable deadline -Value ([DateTime]::SpecifyKind([DateTime]'2099-01-01', [DateTimeKind]::Utc)) -Option AllScope,ReadOnly\n"
              f"& '{STAGE_CHAIN}' -Sha {_CHAIN_SHA} -DeadlineUtc '2000-01-01T00:00:00Z' -StageOne '{stage_one_path}' -RunDir '{run}' -RetrySec 0 -MaxAttempts 1\n"
              "Write-Output \"rc=$LASTEXITCODE\"\n")
    done = subprocess.run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-Command", script],
                          capture_output=True, text=True, timeout=180, env=env, check=False)
    assert not ran.exists(), "a child ran past the supplied deadline: " + ran.read_text(encoding="utf-8")
    assert "rc=2" in done.stdout, done.stdout + done.stderr + "\n".join(_chain_status(run))
    assert "STAGE_CHAIN_REFUSED reason=caller-allscope-variable name=deadline " in done.stdout, done.stdout + done.stderr


def test_a_dot_sourced_chain_is_refused_before_it_assigns_anything(box) -> None:
    # adversary f05a6892-A1 (its dot-source note): dot-sourced, the chain's variables are the caller's, so a read-only caller $deadline that is NOT
    # AllScope still froze it. That is refused before anything runs.
    run, stage_one_path, env = _chain_box(box, 61)
    ran = box["dir"] / "child-ran.txt"
    stage_one_path.write_text(f"param([string]$Sha, [string]$Phase)\nAdd-Content -LiteralPath '{ran}' -Value $Phase\nexit 0\n", encoding="ascii")
    script = ("New-Variable deadline -Value ([DateTime]::SpecifyKind([DateTime]'2099-01-01', [DateTimeKind]::Utc)) -Option ReadOnly\n"
              f". '{STAGE_CHAIN}' -Sha {_CHAIN_SHA} -DeadlineUtc '2000-01-01T00:00:00Z' -StageOne '{stage_one_path}' -RunDir '{run}' -RetrySec 0 -MaxAttempts 1\n"
              "Write-Output \"rc=$LASTEXITCODE\"\n")
    done = subprocess.run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-Command", script],
                          capture_output=True, text=True, timeout=180, env=env, check=False)
    assert not ran.exists(), "a child ran past the supplied deadline: " + ran.read_text(encoding="utf-8")
    assert "rc=2" in done.stdout, done.stdout + done.stderr + "\n".join(_chain_status(run))
    assert "STAGE_CHAIN_REFUSED reason=dot-sourced " in done.stdout, done.stdout + done.stderr


def test_the_chain_caller_shadow_guard_covers_every_variable_the_chain_uses() -> None:
    # adversary 9528e35b-A2, the whole class: any variable of the chain that an in-process caller holds AllScope is shared with (or, when
    # read-only, frozen by) that caller. The guard refuses every such name before anything runs, so its list must name every variable the
    # chain itself uses. Automatic variables and the $script:/$env: ones are the only exceptions.
    script = (f"$a = [System.Management.Automation.Language.Parser]::ParseFile('{STAGE_CHAIN}', [ref]$null, [ref]$null)\n"
              "$a.FindAll({ param($n) $n -is [System.Management.Automation.Language.VariableExpressionAst] }, $true) | "
              "ForEach-Object { $_.VariablePath.UserPath } | Sort-Object -Unique\n")
    done = subprocess.run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-Command", script],
                          capture_output=True, text=True, timeout=60, check=False)
    assert done.returncode == 0, done.stderr
    automatic = {"_", "pid", "pshome", "iswindows", "null", "true", "false", "executioncontext", "myinvocation"}
    used = {n.strip().lower() for n in done.stdout.splitlines() if n.strip() and ":" not in n} - automatic
    guard = re.search(r"# CALLER-SHADOW GUARD\b.*?\n@\(([^)]*)\)\.Where\(", STAGE_CHAIN.read_text(encoding="utf-8"), re.S)
    assert guard, "the guard list is missing"
    listed = {n.strip().strip("'").lower() for n in guard.group(1).split(",") if n.strip()}
    assert used - listed == set(), sorted(used - listed)
    text = STAGE_CHAIN.read_text(encoding="utf-8")
    assert not re.search(r"(?<![:\w])\$rc\b", text), "the exit code is carried only in the uniquely named script variable"
    assert "exit $script:MlvStageChainExitCode" in text


# Every command name the chain called through c0a8936e: its own four functions and the cmdlets it used.
_CHAIN_SHADOWED = ["Set-ChainExit", "Log", "Refuse", "Invoke-StageOne", "Join-Path", "Test-Path", "Resolve-Path", "Split-Path",
                   "Where-Object", "Select-Object", "Start-Sleep"]


@pytest.mark.parametrize("site", ["child-fails", "deadline-passed", "before-launch", "capacity-attempts", "capacity-wait", "chain-throws"])
def test_a_callers_alias_never_turns_a_failing_chain_into_exit_0(box, site) -> None:
    # adversary c0a8936e-A2 (its input is child-fails: Set-Alias Set-ChainExit Write-Output, stage-one exits 9): an in-process caller's alias
    # outranked the chain's own exit setter, so both setter calls only printed their argument and `exit $null` returned 0. One case per
    # setter site (:136/:150, :142, :146, :151, :152, :161), with every command the chain used to call aliased to Write-Output. The chain now
    # calls no command by name, so each still ends with its own non-zero exit.
    exit_code = {"capacity-attempts": 3, "capacity-wait": 3}.get(site, 9 if site in ("child-fails", "chain-throws") else 0)
    run, stage_one_path, env = _chain_box(box, 61, stage_one=f"param([string]$Sha, [string]$Phase)\nexit {exit_code}\n")
    deadline = {"deadline-passed": "'2000-01-01T00:00:00Z'", "before-launch": "$d.ToString('o')", "capacity-wait": "$h.ToString('o')"}.get(
        site, "'2099-01-01T00:00:00Z'")
    extra = {"before-launch": "-HoldAfterLogMsForTest 9000 -MaxAttempts 1", "capacity-wait": "-RetrySec 86400 -MaxAttempts 0"}.get(
        site, "-MaxAttempts 1")
    retry = "" if site == "capacity-wait" else "-RetrySec 0"
    expect = {"child-fails": 1, "chain-throws": 1}.get(site, 3)
    user = os.environ.get("USERNAME")
    if site == "chain-throws":
        # The status file exists and stays writable; the run dir denies creating the attempt log, so the loop throws into the catch (:161).
        (run / f"stage-status-{_CHAIN_SHA[:8]}.txt").write_text("", encoding="ascii")
        subprocess.run(["icacls", str(run), "/deny", f"{user}:(AD,WD)"], capture_output=True, check=True)
    aliases = "".join(f"Set-Alias -Name {n} -Value Write-Output -Scope Global\n" for n in _CHAIN_SHADOWED)
    script = (f"{aliases}$d = [DateTime]::UtcNow.AddSeconds(6); $h = [DateTime]::UtcNow.AddHours(1); $global:LASTEXITCODE = 0\n"
              f"& '{STAGE_CHAIN}' -Sha {_CHAIN_SHA} -DeadlineUtc {deadline} -StageOne '{stage_one_path}' {retry} {extra}\n"
              "Write-Output \"rc=$LASTEXITCODE\"\n")
    try:
        done = subprocess.run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-Command", script],
                              capture_output=True, text=True, timeout=180, env=env, check=False)
    finally:
        if site == "chain-throws":
            subprocess.run(["icacls", str(run), "/remove:d", user], capture_output=True, check=False)
    status = _chain_status(run)
    assert f"rc={expect}" in done.stdout, done.stdout + done.stderr + "\n".join(status)
    assert not any("STAGE_CHAIN_DONE" in line for line in status), status


def test_the_chain_calls_no_command_by_name() -> None:
    # adversary c0a8936e-A2, the whole class: a caller's alias or function outranks any command the chain names, its own functions and the
    # built-in cmdlets alike. The chain names none: every command it runs is one of its own script blocks, invoked as `& $Helper`.
    script = (f"$a = [System.Management.Automation.Language.Parser]::ParseFile('{STAGE_CHAIN}', [ref]$null, [ref]$null)\n"
              "$a.FindAll({ param($n) $n -is [System.Management.Automation.Language.CommandAst] }, $true) | "
              "ForEach-Object { $_.CommandElements[0].GetType().Name + ' ' + $_.CommandElements[0].Extent.Text }\n"
              "$a.FindAll({ param($n) $n -is [System.Management.Automation.Language.FunctionDefinitionAst] }, $true) | ForEach-Object { 'FUNCTION ' + $_.Name }\n")
    done = subprocess.run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-Command", script],
                          capture_output=True, text=True, timeout=60, check=False)
    assert done.returncode == 0, done.stderr
    lines = [l.strip() for l in done.stdout.splitlines() if l.strip()]
    assert lines, "no command found at all: the parse proves nothing"
    named = [l for l in lines if not l.startswith("VariableExpressionAst ")]
    assert named == [], named


def test_a_sha_with_a_trailing_newline_is_refused_before_anything_runs(box) -> None:
    # adversary advisory 9528e35b-A3: ValidatePattern('^[0-9a-f]{40}$') accepted '<40 hex>\n' ('$' matches before a final newline), which then
    # reached the child's argv and the status lines. The pattern is anchored with \A and \z.
    run, stage_one_path, env = _chain_box(box, 61)
    ran = box["dir"] / "child-ran.txt"
    stage_one_path.write_text(f"param([string]$Sha, [string]$Phase)\nAdd-Content -LiteralPath '{ran}' -Value $Phase\nexit 0\n", encoding="ascii")
    script = (f"try {{ & '{STAGE_CHAIN}' -Sha (\"{_CHAIN_SHA}\" + \"`n\") -DeadlineUtc '2099-01-01T00:00:00Z' -StageOne '{stage_one_path}' -RetrySec 0 "
              "-MaxAttempts 1; Write-Output \"ran rc=$LASTEXITCODE\" } catch { Write-Output \"refused=$($_.FullyQualifiedErrorId)\" }\n")
    done = subprocess.run([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-Command", script],
                          capture_output=True, text=True, timeout=180, env=env, check=False)
    assert "refused=ParameterArgumentValidationError" in done.stdout, done.stdout + done.stderr
    assert not ran.exists() and _chain_status(run) == []


def test_print_jobs_takes_no_heavy_slot(box) -> None:
    done = _heavy(box, "run", ["-PrintJobs"])
    assert done.returncode == 0, done.stdout + done.stderr
    assert done.stdout.strip() == "-j4"
    assert _stub_calls(box) == []


def test_library_mode_builds_are_wrapped_too(box) -> None:
    driver = box["dir"] / "lib-heavy.ps1"
    driver.write_text(
        "param([string]$Guard, [string]$Lock, [string]$Mem, [string]$Table, [string]$Sha)\n"
        ". $Guard -Library\n"
        "$opts = @{ LockPath = $Lock; MemoryProbeFile = $Mem; ProcessTableFile = $Table; HostLogicalProcessors = 32; HeavySlotSha256 = $Sha }\n"
        "Invoke-BuildGuard -Label 'lib-heavy' -Options $opts -Action { param($Jobs) Write-Output \"jobs=$Jobs\" }\n",
        encoding="ascii",
    )
    env = _env(heavy_slot=HEAVY_STUB, extra={"STUB_HEAVY_SLOT_MODE": "run", "STUB_HEAVY_SLOT_LOG": str(box["dir"] / "stub.log")})
    done = subprocess.run(
        [PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-File", str(driver), "-Guard", str(GUARD),
         "-Lock", str(box["lock"]), "-Mem", _write_json(box["dir"] / "memory.json", OK_MEMORY),
         "-Table", _write_json(box["dir"] / "table.json", []), "-Sha", _stub_sha()],
        capture_output=True, text=True, timeout=120, env=env, check=False,
    )
    assert done.returncode == 0, done.stdout + done.stderr
    assert "jobs=4" in done.stdout
    [call] = _stub_calls(box)
    assert "mlv:hub:build" in call["argv"], "no lane run dir: the hub's label"


def test_a_killed_guard_does_not_leave_the_heavy_slot_held(box) -> None:
    memory_file = _write_json(box["dir"] / "memory.json", OK_MEMORY)
    table_file = _write_json(box["dir"] / "table.json", [])
    env = _env(heavy_slot=HEAVY_STUB, extra={"STUB_HEAVY_SLOT_MODE": "run", "STUB_HEAVY_SLOT_LOG": str(box["dir"] / "stub.log")})
    guard = subprocess.Popen(
        [PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-File", str(GUARD), "-MemoryProbeFile", memory_file,
         "-ProcessTableFile", table_file, "-LockPath", str(box["lock"]), "-ExemptLogPath", str(box["exempt_log"]),
         "-HeavySlotSha256", _stub_sha(), "-Command", "Start-Sleep -Seconds 90"],
        stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, env=env,
    )
    try:
        deadline = time.monotonic() + 60
        while not list((box["dir"] / "heavy-slot").glob("*.ready")):
            assert guard.poll() is None and time.monotonic() < deadline, "the holder never started"
            time.sleep(0.1)
    finally:
        guard.kill()
        guard.wait()
    deadline = time.monotonic() + 30
    while not _stub_calls(box):
        assert time.monotonic() < deadline, "the holder outlived its guard, so the heavy slot stayed held"
        time.sleep(0.2)
    assert _stub_calls(box)[0]["childEnd"]


# r2 (Dot advisory pr-702): a ready file admits only while its holder still runs.
# Start-Sleep is shadowed in the driver so the guard's next look is taken only after heavy-slot has ended; that makes
# "the holder wrote ready and exited before the guard read it" deterministic instead of a 250 ms race.
_SLEEP_UNTIL_HEAVY_SLOT_ENDS = (
    "function Start-Sleep { param([int]$Milliseconds, [int]$Seconds)\n"
    "    $d = (Get-Date).AddSeconds(30)\n"
    "    while (-not ($lease -and $lease.Process.HasExited) -and (Get-Date) -lt $d) { [Threading.Thread]::Sleep(50) } }\n"
)


def test_a_ready_file_from_a_holder_that_already_exited_is_a_requeue(box) -> None:
    done = _library_driver(
        box,
        _SLEEP_UNTIL_HEAVY_SLOT_ENDS
        + f"Invoke-BuildGuard -Label 'build' -Options $opts -Action {{ param($Jobs) Set-Content -LiteralPath '{box['marker']}' -Value ran }}\n",
        str(box["lock"]),
        extra={"STUB_HEAVY_SLOT_MODE": "readyexit", "STUB_HEAVY_SLOT_DELAY_S": "1"},
    )
    assert done.returncode == 3, done.stdout + done.stderr
    assert "BUILD_HEAVY_SLOT_REQUEUE label=build code=0 ticket=stub-" in done.stdout, done.stdout + done.stderr
    assert "reason=holder-exited-after-ready" in done.stdout
    assert "heavy-slot: admitted" not in done.stderr
    assert not box["marker"].exists() and not box["slot1"].exists() and not box["lock"].exists(), "nothing is built without a live heavy slot"
    assert list((box["dir"] / "heavy-slot").iterdir()) == []


def test_a_live_holder_admits_runs_once_and_releases_cleanly(box) -> None:
    # Positive control: the holder stays alive until the stop file.
    done = _heavy(box, "run", ["-Command", f"Add-Content -LiteralPath '{box['marker']}' -Value ran; exit 5"])
    assert done.returncode == 5, done.stdout + done.stderr
    assert "heavy-slot: admitted label=mlv:CARD-HS-1:build" in done.stderr
    assert "heavy-slot: released label=mlv:CARD-HS-1:build" in done.stderr
    assert box["marker"].read_text(encoding="ascii").splitlines() == ["ran"], "the action ran exactly once"
    assert "HEAVY_SLOT_LOST_DURING_ACTION" not in done.stdout + done.stderr
    assert "BUILD_HEAVY_SLOT_REQUEUE" not in done.stdout
    [call] = _stub_calls(box)
    assert call["childEnd"]
    assert list((box["dir"] / "heavy-slot").iterdir()) == []


@pytest.mark.parametrize("code", [75, 76, 77])
def test_a_marked_heavy_slot_code_before_ready_stays_a_requeue(box, code) -> None:
    done = _heavy(box, "marked", ["-Command", _marker_command(box)], extra={"STUB_HEAVY_SLOT_CODE": str(code)})
    assert done.returncode == 3, done.stdout + done.stderr
    assert f"BUILD_HEAVY_SLOT_REQUEUE label=build code={code} ticket=stub-" in done.stdout
    assert "holder-exited-after-ready" not in done.stdout
    assert not box["marker"].exists()


def test_exit_1_before_ready_stays_could_not_check(box) -> None:
    done = _heavy(box, "bare", ["-Command", _marker_command(box)], extra={"STUB_HEAVY_SLOT_CODE": "1"})
    assert done.returncode == 1, done.stdout + done.stderr
    assert "BUILD_HEAVY_SLOT_COULD_NOT_CHECK label=build code=1 reason=heavy-slot ended before admitting the build" in done.stdout
    assert "BUILD_HEAVY_SLOT_REQUEUE" not in done.stdout
    assert not box["marker"].exists()


def test_losing_the_heavy_slot_during_the_build_is_classified_not_silent(box) -> None:
    # heavy-slot ends 3 s after admission while the build still runs; the build is not killed and keeps its code.
    stub_log = box["dir"] / "stub.log"
    fragment = (
        f"$d = (Get-Date).AddSeconds(30); while (-not (Test-Path -LiteralPath '{stub_log}') -and (Get-Date) -lt $d) "
        "{ Start-Sleep -Milliseconds 100 }; Start-Sleep -Seconds 2; "
        f"Set-Content -LiteralPath '{box['marker']}' -Value ran; exit 7"
    )
    done = _heavy(box, "readyexit", ["-Command", fragment], extra={"STUB_HEAVY_SLOT_HOLD_S": "3"})
    assert done.returncode == 7, done.stdout + done.stderr
    assert "heavy-slot: admitted" in done.stderr
    assert "HEAVY_SLOT_LOST_DURING_ACTION label=build code=0 utc=" in done.stdout, done.stdout + done.stderr
    assert "HEAVY_SLOT_LOST_DURING_ACTION label=build code=0 utc=" in done.stderr
    assert "heavy-slot: released" not in done.stderr
    assert box["marker"].exists(), "the build ran to its end"
    assert list((box["dir"] / "heavy-slot").iterdir()) == []


def test_a_ready_file_after_the_give_up_still_gets_a_stop_file(box) -> None:
    # r1 adversary A1: the give-up fires, then the holder writes ready before the finally; the host lives on.
    done = _library_driver(
        box,
        "function Write-Output { param([Parameter(ValueFromPipeline = $true)] $InputObject)\n"
        "    $d = (Get-Date).AddSeconds(30)\n"
        "    while ($lease -and -not (Test-Path -LiteralPath $lease.Ready) -and (Get-Date) -lt $d) { [Threading.Thread]::Sleep(50) }\n"
        "    Microsoft.PowerShell.Utility\\Write-Output $InputObject }\n"
        "$opts.HeavySlotWaitMinutes = 0; $script:HeavySlotGiveUpSlackMinutes = 0\n"
        f"Invoke-BuildGuard -Label 'build' -Options $opts -Action {{ param($Jobs) Set-Content -LiteralPath '{box['marker']}' -Value ran }}\n",
        str(box["lock"]),
        host_tail=(
            "$d = (Get-Date).AddSeconds(20)\n"
            f"while (-not (Test-Path -LiteralPath '{box['dir'] / 'stub.log'}') -and (Get-Date) -lt $d) {{ Start-Sleep -Milliseconds 200 }}\n"
            f"Write-Output \"released=$(Test-Path -LiteralPath '{box['dir'] / 'stub.log'}')\"\n"
        ),
    )
    assert "BUILD_HEAVY_SLOT_COULD_NOT_CHECK label=build code=1 reason=no admission" in done.stdout, done.stdout + done.stderr
    assert "driver-exit=1" in done.stdout
    assert "released=True" in done.stdout, "the holder must end while the host is still alive"
    assert not box["marker"].exists()


def test_a_shim_whose_interpreter_cannot_start_fails_open(box) -> None:
    # r1 adversary A2: the shim starts, but its bare interpreter does not resolve (cmd exit 9009).
    shim_dir = box["dir"] / "shim"
    shim_dir.mkdir()
    shutil.copyfile(HEAVY_STUB_DIR / "heavy-slot.ps1", shim_dir / "heavy-slot.ps1")
    shim = shim_dir / "heavy-slot.cmd"
    shim.write_text("@echo off\r\nno-such-pwsh-for-a2 -NoProfile -File \"%~dp0heavy-slot.ps1\" %*\r\nexit /b %ERRORLEVEL%\r\n", encoding="ascii")
    done = _heavy(box, "run", ["-Command", _marker_command(box)], shim=shim)
    assert done.returncode == 0, done.stdout + done.stderr
    warns = [line for line in done.stderr.splitlines() if "HEAVY_SLOT_WARN" in line]
    assert len(warns) == 1 and "not-startable" in warns[0] and "fail open" in warns[0], done.stderr
    assert "BUILD_HEAVY_SLOT_COULD_NOT_CHECK" not in done.stdout
    assert box["marker"].exists(), "fail open: the build still runs"


def test_a_percent_in_the_lock_dir_fails_open_instead_of_being_expanded(box) -> None:
    # r1 adversary A3: cmd expands %OS% inside quotes, so the path heavy-slot would see is not the one given.
    lock = box["dir"] / "pct-%OS%" / "build-slot.lock"
    done = _heavy(box, "run", ["-Command", _marker_command(box)], lock=lock)
    assert done.returncode == 0, done.stdout + done.stderr
    warns = [line for line in done.stderr.splitlines() if "HEAVY_SLOT_WARN" in line]
    assert len(warns) == 1 and "path-has-percent" in warns[0] and "fail open" in warns[0], done.stderr
    assert box["marker"].exists()
    assert _stub_calls(box) == []


def test_heavy_slots_own_pin_mismatch_refuses_before_the_build(box) -> None:
    # r1 adversary A4: the script heavy-slot runs may differ from the one hashed; its own PIN MISMATCH line refuses.
    done = _heavy(box, "pinwarn", ["-Command", _marker_command(box)])
    assert done.returncode == 3, done.stdout + done.stderr
    assert "BUILD_HEAVY_SLOT_REFUSED label=build reason=pin-mismatch-at-run" in done.stdout
    assert not box["marker"].exists() and not box["slot1"].exists() and not box["lock"].exists()
    [call] = _stub_calls(box)
    assert call["childEnd"], "the slot was given back before the refusal"


def test_a_ready_file_from_an_ended_holder_is_a_requeue_while_heavy_slot_still_runs(box) -> None:
    # r2 adversary A1: the cmd wrapper outlives the release (heavy-slot's own work after its child), so liveness is the
    # holder's, named in the ready file, not the wrapper's.
    # CI-FLAKE-BUILD-GUARD-HOLDER-EXIT-REASON-RACE-1: the ready file is published only after the holder child has ended, so the
    # guard's first read always finds the holder gone. Without that, a holder still shutting down at the 250 ms poll was an
    # admission and the typed reason came out as holder-exited-before-action (hosted runs 40979348494 and 41000767969).
    done = _heavy(box, "readyorphan", ["-Command", _marker_command(box)],
                  extra={"STUB_HEAVY_SLOT_HOLD_S": "4", "STUB_HEAVY_SLOT_PUBLISH_AFTER_EXIT": "1"})
    assert done.returncode == 3, done.stdout + done.stderr
    assert "BUILD_HEAVY_SLOT_REQUEUE label=build code=0 ticket=stub-" in done.stdout
    assert "reason=holder-exited-after-ready" in done.stdout
    assert not box["marker"].exists() and not box["slot1"].exists() and not box["lock"].exists()


def test_a_string_wait_is_numeric_in_the_hung_tool_bound(box) -> None:
    # r2 adversary A2: '0.01' + 15 must be 15.01 minutes, not the string '0.0115' (0.69 s).
    done = _library_driver(
        box,
        "$opts.HeavySlotWaitMinutes = '0.01'\n"
        "Invoke-BuildGuard -Label 'build' -Options $opts -Action { param($Jobs) Write-Output \"built=$Jobs\" }\n",
        str(box["lock"]),
        extra={"STUB_HEAVY_SLOT_DELAY_S": "3"},
    )
    assert done.returncode == 0, done.stdout + done.stderr
    assert "built=4" in done.stdout
    assert "BUILD_HEAVY_SLOT_COULD_NOT_CHECK" not in done.stdout


def test_an_unreadable_heavy_slot_log_at_admission_fails_closed(box) -> None:
    # r2 adversary A3: a log nobody can read hides a PIN MISMATCH; the slot is given back and nothing is built.
    done = _heavy(box, "locklog", ["-Command", _marker_command(box)])
    assert done.returncode == 1, done.stdout + done.stderr
    assert "BUILD_HEAVY_SLOT_COULD_NOT_CHECK label=build code=1 reason=heavy-slot log unreadable at admission" in done.stdout
    assert not box["marker"].exists() and not box["slot1"].exists() and not box["lock"].exists()
    [call] = _stub_calls(box)
    assert call["childEnd"], "the slot was given back"


def test_a_holder_lost_after_its_ready_file_vanished_is_still_classified(box) -> None:
    # r2 adversary pass 2 A2: the holder ends and its ready file is gone while the wrapper still runs; the identity read
    # at admission is kept, so the release still reports the loss.
    hs = box["dir"] / "heavy-slot"
    fragment = (
        f"$r = @(Get-ChildItem -LiteralPath '{hs}' -Filter *.ready)[0].FullName; "
        "$h = [int]([regex]::Match((Get-Content -LiteralPath $r -Raw), 'holder=(\\d+)').Groups[1].Value); "
        "$d = (Get-Date).AddSeconds(30); while ((Get-Process -Id $h -ErrorAction Ignore) -and (Get-Date) -lt $d) "
        "{ Start-Sleep -Milliseconds 100 }; Remove-Item -LiteralPath $r -Force; "
        f"Set-Content -LiteralPath '{box['marker']}' -Value ran; exit 7"
    )
    done = _heavy(box, "readyorphan", ["-Command", fragment],
                  extra={"STUB_HEAVY_SLOT_CHILD_S": "3", "STUB_HEAVY_SLOT_HOLD_S": "10"})
    assert done.returncode == 7, done.stdout + done.stderr
    assert "heavy-slot: admitted" in done.stderr
    assert "HEAVY_SLOT_LOST_DURING_ACTION label=build code=0 utc=" in done.stdout, done.stdout + done.stderr
    assert "heavy-slot: released" not in done.stderr
    assert box["marker"].exists()


def test_a_parent_stub_opt_in_does_not_reach_the_readyorphan_sibling(box, monkeypatch) -> None:
    # CI-FLAKE-BUILD-GUARD-HOLDER-EXIT-REASON-RACE-1 r2 (sol r1b B1): a parent STUB_HEAVY_SLOT_PUBLISH_AFTER_EXIT=1 was inherited by
    # the sibling above, which then requeued with exit 3 instead of running its action; only a test that asks for it gets it.
    monkeypatch.setenv("STUB_HEAVY_SLOT_PUBLISH_AFTER_EXIT", "1")
    test_a_holder_lost_after_its_ready_file_vanished_is_still_classified(box)


def test_env_scrubs_every_inherited_stub_option_and_keeps_explicit_ones(monkeypatch) -> None:
    for name in ("PUBLISH_AFTER_EXIT", "HOLD_S", "CHILD_S", "DELAY_S", "CODE", "FINAL", "MODE", "LOG", "HELD_START"):
        monkeypatch.setenv(f"STUB_HEAVY_SLOT_{name}", "1")
    assert not [name for name in _env() if name.startswith("STUB_HEAVY_SLOT_")]
    assert _env(extra={"STUB_HEAVY_SLOT_PUBLISH_AFTER_EXIT": "1"})["STUB_HEAVY_SLOT_PUBLISH_AFTER_EXIT"] == "1"


def test_a_stop_file_that_cannot_be_written_still_ends_the_holder(box) -> None:
    # r2 adversary pass 2 A1: the heavy-slot dir denies file creation at release, in a host that lives on.
    hs = box["dir"] / "heavy-slot"
    pid_file = box["dir"] / "holder-pid.txt"
    deny = ("[System.Security.AccessControl.FileSystemAccessRule]::new("
            "[Security.Principal.WindowsIdentity]::GetCurrent().User, 'CreateFiles', 'Deny')")
    done = _library_driver(
        box,
        "Invoke-BuildGuard -Label 'build' -Options $opts -Action { param($Jobs)\n"
        f"    $r = @(Get-ChildItem -LiteralPath '{hs}' -Filter *.ready)[0].FullName\n"
        f"    Set-Content -LiteralPath '{pid_file}' -Value ([regex]::Match((Get-Content -LiteralPath $r -Raw), 'holder=(\\d+)').Groups[1].Value)\n"
        f"    $acl = Get-Acl -LiteralPath '{hs}'; $acl.AddAccessRule({deny}); Set-Acl -LiteralPath '{hs}' -AclObject $acl }}\n",
        str(box["lock"]),
        host_tail=(
            f"$acl = Get-Acl -LiteralPath '{hs}'; [void]$acl.RemoveAccessRule({deny}); Set-Acl -LiteralPath '{hs}' -AclObject $acl\n"
            f"$h = [int](Get-Content -LiteralPath '{pid_file}' -Raw)\n"
            "$d = (Get-Date).AddSeconds(20)\n"
            "while ((Get-Process -Id $h -ErrorAction Ignore) -and (Get-Date) -lt $d) { Start-Sleep -Milliseconds 200 }\n"
            "Write-Output \"holder-ended=$(-not (Get-Process -Id $h -ErrorAction Ignore))\"\n"
        ),
    )
    assert "holder-ended=True" in done.stdout, done.stdout + done.stderr
    assert "stop file not written" in done.stderr, done.stderr
    # The informational BUILD_HEAVY_SLOT_CLASS and BUILD_HEAVY_SLOT_TICKET lines (VENUE-STAGE-HEAVY-SLOT-RESERVE-FOR-VENUE-CHAINS-1) are printed
    # on every admission; any OTHER BUILD_HEAVY_SLOT_ line is a refusal or a requeue.
    typed = [l for l in done.stdout.splitlines() if l.startswith("BUILD_HEAVY_SLOT_")
             and not l.startswith(("BUILD_HEAVY_SLOT_CLASS ", "BUILD_HEAVY_SLOT_TICKET "))]
    assert typed == [], "admitted and built, never refused: " + repr(typed)


def test_a_heavy_slot_lost_while_waiting_for_memory_is_a_requeue_before_the_action(box) -> None:
    # r2 adversary 090d9006-A1: the holder is alive at admission, ends during a 5 s memory poll, and the next poll passes;
    # the action must not start on a slot that is already gone.
    done = _heavy(box, "readyexit", ["-PollSeconds", "5", "-DeadlineMinutes", "1", "-Command", _marker_command(box)],
                  extra={"STUB_HEAVY_SLOT_HOLD_S": "3"}, memory=[LOW_PHYS, OK_MEMORY[0]])
    assert done.returncode == 3, done.stdout + done.stderr
    assert "heavy-slot: admitted" in done.stderr
    assert "BUILD_HEAVY_SLOT_REQUEUE label=build code=0 ticket=stub-" in done.stdout, done.stdout + done.stderr
    assert "reason=holder-exited-before-action" in done.stdout
    assert "HEAVY_SLOT_LOST_DURING_ACTION" not in done.stdout + done.stderr
    assert not box["marker"].exists() and not box["slot1"].exists() and not box["lock"].exists(), "nothing is built without a live heavy slot"
    assert list((box["dir"] / "heavy-slot").iterdir()) == []


def test_a_ready_file_whose_slot_owner_died_is_no_admission(box) -> None:
    # r2 adversary 090d9006-A2: only the heavy-slot process named on the ready file's first line (it owns the slot mutex)
    # is killed, after the ready file and before the guard's next look; the holder child and the guard live on. The host
    # outlives the guard, so the holder ending proves the stop file, not the guard's death.
    holder_file = box["dir"] / "holder-pid.txt"
    kill_owner = (
        "function Start-Sleep { param([int]$Milliseconds, [int]$Seconds)\n"
        "    if (-not $lease -or $script:ownerKilled) { return }\n"
        "    $d = (Get-Date).AddSeconds(30)\n"
        "    while (-not ((Get-Content -LiteralPath $lease.Ready -Raw -ErrorAction Ignore) -match 'holder=') -and (Get-Date) -lt $d) { [Threading.Thread]::Sleep(50) }\n"
        "    $text = Get-Content -LiteralPath $lease.Ready -Raw\n"
        "    $owner = [int]([regex]::Match($text, '\\A[^\\r\\n]*:(\\d+)').Groups[1].Value)\n"
        f"    Set-Content -LiteralPath '{holder_file}' -Value ([regex]::Match($text, 'holder=(\\d+)').Groups[1].Value)\n"
        "    Stop-Process -Id $owner -Force; Wait-Process -Id $owner -Timeout 20 -ErrorAction Ignore\n"
        "    $script:ownerKilled = $true }\n"
    )
    done = _library_driver(
        box,
        kill_owner
        + f"Invoke-BuildGuard -Label 'build' -Options $opts -Action {{ param($Jobs) Set-Content -LiteralPath '{box['marker']}' -Value ran }}\n",
        str(box["lock"]),
        extra={"STUB_HEAVY_SLOT_DELAY_S": "1"},
        host_tail=(
            f"$h = [int](Get-Content -LiteralPath '{holder_file}' -Raw)\n"
            "$d = (Get-Date).AddSeconds(15)\n"
            "while ((Get-Process -Id $h -ErrorAction Ignore) -and (Get-Date) -lt $d) { [Threading.Thread]::Sleep(100) }\n"
            "Write-Output \"holder-ended=$(-not (Get-Process -Id $h -ErrorAction Ignore))\"\n"
        ),
    )
    assert "driver-exit=3" in done.stdout, done.stdout + done.stderr
    # Either the guard sees the owner gone first, or the holder (which watches its owner since r3b) has already ended.
    assert "BUILD_HEAVY_SLOT_REQUEUE label=build " in done.stdout, done.stdout + done.stderr
    assert re.search(r"reason=(slot-owner|holder)-exited-after-ready", done.stdout), done.stdout
    assert "heavy-slot: admitted" not in done.stderr
    assert not box["marker"].exists() and not box["slot1"].exists() and not box["lock"].exists(), "nothing is built on a slot whose owner is gone"
    assert "holder-ended=True" in done.stdout, "the orphaned holder is stopped while the host lives on"


def test_a_heavy_slot_lost_during_the_process_census_is_a_requeue_before_the_action(box) -> None:
    # r3b adversary b16f1589-A1: the holder is alive after the build slot is taken and ends during the process census
    # (Get-BuildGuardJobs is wrapped to end it); the check before the action must come after the census.
    done = _library_driver(
        box,
        "$script:origJobs = ${function:Get-BuildGuardJobs}\n"
        "function Get-BuildGuardJobs([hashtable]$Options, [int]$SelfPid) {\n"
        "    if ($heavy -and $heavy.Holder) { Stop-Process -Id $heavy.Holder.Pid -Force; Wait-Process -Id $heavy.Holder.Pid -Timeout 20 -ErrorAction Ignore }\n"
        "    & $script:origJobs -Options $Options -SelfPid $SelfPid }\n"
        f"Invoke-BuildGuard -Label 'build' -Options $opts -Action {{ param($Jobs) Set-Content -LiteralPath '{box['marker']}' -Value ran }}\n",
        str(box["lock"]),
    )
    assert done.returncode == 3, done.stdout + done.stderr
    assert "heavy-slot: admitted" in done.stderr
    assert "BUILD_HEAVY_SLOT_REQUEUE label=build " in done.stdout and "reason=holder-exited-before-action" in done.stdout, done.stdout + done.stderr
    assert "HEAVY_SLOT_LOST_DURING_ACTION" not in done.stdout + done.stderr
    assert not box["marker"].exists() and not box["slot1"].exists() and not box["lock"].exists(), "nothing is built without a live heavy slot"


def test_a_holder_that_outlived_its_slot_owner_still_sees_the_release(box) -> None:
    # r3b adversary b16f1589-A2: the slot owner (and so heavy-slot's wrapper) ends during the action; the holder lives on
    # in its 500 ms poll. The release must keep the stop file until that holder has seen it, while the host lives on.
    hs = box["dir"] / "heavy-slot"
    holder_file = box["dir"] / "holder-pid.txt"
    done = _library_driver(
        box,
        "Invoke-BuildGuard -Label 'build' -Options $opts -Action { param($Jobs)\n"
        f"    $t = Get-Content -LiteralPath @(Get-ChildItem -LiteralPath '{hs}' -Filter *.ready)[0].FullName -Raw\n"
        f"    Set-Content -LiteralPath '{holder_file}' -Value ([regex]::Match($t, 'holder=(\\d+)').Groups[1].Value)\n"
        "    $o = [int]([regex]::Match($t, '\\A[^\\r\\n]*:(\\d+)').Groups[1].Value)\n"
        "    Stop-Process -Id $o -Force; Wait-Process -Id $o -Timeout 20 -ErrorAction Ignore }\n",
        str(box["lock"]),
        host_tail=(
            f"$h = [int](Get-Content -LiteralPath '{holder_file}' -Raw)\n"
            "$d = (Get-Date).AddSeconds(15)\n"
            "while ((Get-Process -Id $h -ErrorAction Ignore) -and (Get-Date) -lt $d) { [Threading.Thread]::Sleep(100) }\n"
            "Write-Output \"holder-ended=$(-not (Get-Process -Id $h -ErrorAction Ignore))\"\n"
        ),
    )
    assert "HEAVY_SLOT_LOST_DURING_ACTION label=build " in done.stdout, done.stdout + done.stderr
    assert "holder-ended=True" in done.stdout, "the holder missed the stop file and outlived the release"
    assert list(hs.iterdir()) == [], "the stop file goes once the holder has ended"


def test_the_slot_owner_identity_is_the_holders_never_a_reused_pid(box) -> None:
    # r3b adversary 78c7d246-A1: the owner pid is reused before the guard's first read. The identity the holder wrote
    # (owner=<pid>@<ticks>) is what counts, so a live process with another start time under that pid is not the owner.
    ready = box["dir"] / "x.ready"
    done = _ps(["-Command",
                f". '{GUARD}' -Library\n"
                "$t = (Get-Process -Id $PID).StartTime.ToUniversalTime().Ticks\n"
                f"Set-Content -LiteralPath '{ready}' -Value @(\"stub-1:$PID\", \"holder=$PID@$t\", \"owner=$PID@$($t + 1)\", 'end') -Encoding ascii\n"
                f"$lease = @{{ Ready = '{ready}'; Holder = $null; Owner = $null; Gone = ''; Process = (Get-Process -Id $PID) }}\n"
                "Write-Output \"state=$(Get-HeavySlotHolderState $lease) gone=$($lease.Gone)\"\n"
                f"Set-Content -LiteralPath '{ready}' -Value @(\"stub-1:$PID\", \"holder=$PID@$t\", \"owner=$PID@$t\", 'end') -Encoding ascii\n"
                f"$lease = @{{ Ready = '{ready}'; Holder = $null; Owner = $null; Gone = ''; Process = (Get-Process -Id $PID) }}\n"
                "Write-Output \"control=$(Get-HeavySlotHolderState $lease)\"\n"])
    assert "state=gone gone=slot-owner-exited" in done.stdout, done.stdout + done.stderr
    assert "control=alive" in done.stdout, "the owner the holder named, still running, is alive"


def test_a_holder_whose_owner_died_ends_even_when_the_stop_file_cannot_be_written(box) -> None:
    # r3b adversary 78c7d246-A2: the slot owner (and so heavy-slot's wrapper) ends during the action and the heavy-slot dir
    # denies file creation at release, in a host that lives on. The holder must still end.
    hs = box["dir"] / "heavy-slot"
    holder_file = box["dir"] / "holder-pid.txt"
    deny = ("[System.Security.AccessControl.FileSystemAccessRule]::new("
            "[Security.Principal.WindowsIdentity]::GetCurrent().User, 'CreateFiles', 'Deny')")
    done = _library_driver(
        box,
        "Invoke-BuildGuard -Label 'build' -Options $opts -Action { param($Jobs)\n"
        f"    $t = Get-Content -LiteralPath @(Get-ChildItem -LiteralPath '{hs}' -Filter *.ready)[0].FullName -Raw\n"
        f"    Set-Content -LiteralPath '{holder_file}' -Value ([regex]::Match($t, 'holder=(\\d+)').Groups[1].Value)\n"
        f"    $acl = Get-Acl -LiteralPath '{hs}'; $acl.AddAccessRule({deny}); Set-Acl -LiteralPath '{hs}' -AclObject $acl\n"
        "    $o = [int]([regex]::Match($t, '\\A[^\\r\\n]*:(\\d+)').Groups[1].Value)\n"
        "    Stop-Process -Id $o -Force; Wait-Process -Id $o -Timeout 20 -ErrorAction Ignore }\n",
        str(box["lock"]),
        host_tail=(
            f"$acl = Get-Acl -LiteralPath '{hs}'; [void]$acl.RemoveAccessRule({deny}); Set-Acl -LiteralPath '{hs}' -AclObject $acl\n"
            f"$h = [int](Get-Content -LiteralPath '{holder_file}' -Raw)\n"
            "$d = (Get-Date).AddSeconds(15)\n"
            "while ((Get-Process -Id $h -ErrorAction Ignore) -and (Get-Date) -lt $d) { [Threading.Thread]::Sleep(100) }\n"
            "Write-Output \"holder-ended=$(-not (Get-Process -Id $h -ErrorAction Ignore))\"\n"
        ),
    )
    assert "HEAVY_SLOT_LOST_DURING_ACTION label=build " in done.stdout, done.stdout + done.stderr
    assert "holder-ended=True" in done.stdout, "a holder that outlived its slot owner kept running while the host lived"


def test_a_partly_written_ready_file_never_skips_the_owner_check(box) -> None:
    # r4 sol B1: the guard reads the ready file after its ticket and holder lines and before its owner line. That read must
    # not be kept: the complete record names a slot owner that is not running, so nothing is admitted or built.
    done = _heavy(box, "readypartial", ["-Command", _marker_command(box)],
                  extra={"STUB_HEAVY_SLOT_CHILD_S": "2", "STUB_HEAVY_SLOT_HOLD_S": "1"})
    assert done.returncode == 3, done.stdout + done.stderr
    assert "BUILD_HEAVY_SLOT_REQUEUE label=build " in done.stdout, done.stdout + done.stderr
    assert "reason=slot-owner-exited-after-ready" in done.stdout, done.stdout
    assert "heavy-slot: admitted" not in done.stderr
    assert not box["marker"].exists() and not box["slot1"].exists() and not box["lock"].exists(), "nothing is built before the owner line is read"


def test_a_complete_ready_file_that_does_not_parse_is_could_not_check(box) -> None:
    # r4 sol B1: a ready file with its 'end' line whose holder line does not parse is a typed COULD-NOT-CHECK, never an
    # admission and never a wait that ends as a REQUEUE.
    done = _heavy(box, "readypartial", ["-Command", _marker_command(box)],
                  extra={"STUB_HEAVY_SLOT_CHILD_S": "0", "STUB_HEAVY_SLOT_FINAL": "malformed", "STUB_HEAVY_SLOT_HOLD_S": "1"})
    assert done.returncode == 1, done.stdout + done.stderr
    assert "BUILD_HEAVY_SLOT_COULD_NOT_CHECK label=build code=1 reason=ready file unreadable" in done.stdout, done.stdout + done.stderr
    assert "BUILD_HEAVY_SLOT_REQUEUE" not in done.stdout and "heavy-slot: admitted" not in done.stderr
    assert not box["marker"].exists() and not box["slot1"].exists() and not box["lock"].exists()


@pytest.mark.parametrize("final", ["none", "empty"])
def test_an_incomplete_ready_file_left_by_an_ended_heavy_slot_is_could_not_check(box, final) -> None:
    # sol r4 B1 (r5): the ready file was never completed (a failed Set-Content, then the holder's trap: 'none'), or is empty,
    # and heavy-slot has ended with 1. No complete record was ever read, so it is no identity-based REQUEUE.
    done = _heavy(box, "readypartial", ["-Command", _marker_command(box)],
                  extra={"STUB_HEAVY_SLOT_CHILD_S": "0", "STUB_HEAVY_SLOT_FINAL": final, "STUB_HEAVY_SLOT_CODE": "1"})
    assert done.returncode == 1, done.stdout + done.stderr
    assert "BUILD_HEAVY_SLOT_COULD_NOT_CHECK label=build code=1 reason=ready file incomplete (heavy-slot exit 1)" in done.stdout, \
        done.stdout + done.stderr
    assert "BUILD_HEAVY_SLOT_REQUEUE" not in done.stdout and "heavy-slot: admitted" not in done.stderr
    assert not box["marker"].exists() and not box["slot1"].exists() and not box["lock"].exists()
    # r8 (3e68ca85-A1): the partial record's written holder line names a holder that has ended, so everything goes; an empty
    # one names nobody, so nothing proves its holder gone and the stop file stays.
    left = sorted(p.suffix for p in (box["dir"] / "heavy-slot").iterdir())
    assert left == ([] if final == "none" else [".stop"]), left


@pytest.mark.parametrize("text, verdict", [
    ("t:8420\nholder=8420@638971000020000000\n", "BUILD_HEAVY_SLOT_COULD_NOT_CHECK label=build code=1 reason=ready file incomplete (heavy-slot exit 1)"),
    ("", "BUILD_HEAVY_SLOT_COULD_NOT_CHECK label=build code=1 reason=ready file incomplete (heavy-slot exit 1)"),
    # Control: a complete record whose holder is not running is the REQUEUE r4 designed.
    ("t:8420\nholder=8420@638971000020000000\nowner=none\nend\n", "BUILD_HEAVY_SLOT_REQUEUE label=build code=1 ticket= reason=holder-exited-after-ready"),
])
def test_a_slot_gone_exit_without_a_holder_identity_never_requeues(box, text, verdict) -> None:
    # sol r4 B1 (r5), sol's literal record: every holder-exited classification (the loop's ready-file branch, its
    # wrapper-exited branch and the re-check after admission) goes through Exit-HeavySlotHolderGone. With an exited wrapper
    # and no complete ready record, it is COULD_NOT_CHECK; it never names a holder it has not read.
    ready = box["dir"] / "x.ready"
    ready.write_bytes(text.encode("ascii"))
    done = _ps(["-Command",
                f". '{GUARD}' -Library\n"
                "$p = [pscustomobject]@{ Id = 1; HasExited = $true; ExitCode = 1 }\n"
                "$p | Add-Member -MemberType ScriptMethod -Name WaitForExit -Value { param($ms) $true }\n"
                f"$lease = @{{ Label = 'mlv:t:build'; BuildLabel = 'build'; Ready = '{ready}'; Stop = '{box['dir'] / 'x.stop'}'; "
                f"ExitFile = '{box['dir'] / 'x.exit.json'}'; Log = '{box['dir'] / 'x.log'}'; Lines = [System.Collections.Generic.List[string]]::new(); "
                "Process = $p; Ticket = ''; Holder = $null; Owner = $null; Gone = ''; Tail = ''; LogUnread = $false }\n"
                "Exit-HeavySlotHolderGone $lease\n"])
    assert verdict in done.stdout, done.stdout + done.stderr
    assert done.returncode == (3 if "REQUEUE" in verdict else 1), done.stdout + done.stderr
    if "REQUEUE" not in verdict:
        assert "BUILD_HEAVY_SLOT_REQUEUE" not in done.stdout


# r8 (adversary 3e68ca85-A1): a partial ready file (the holder was descheduled before its owner and end lines) with heavy-slot's
# cmd wrapper already ended. Cleanup used to delete the stop file at once, so the holder, resuming later, held the machine slot
# for as long as the host lived. The stop file now goes only once the holder is PROVEN gone (pid + start ticks); a holder line
# not on disk yet, or a holder still running after the 10 s wait, keeps it. The holder here sleeps through the cleanup.
_STOP_HOLDER_LEASE = (
    "$p = [pscustomobject]@{{ Id = 1; HasExited = $true; ExitCode = 1 }}\n"
    "$p | Add-Member -MemberType ScriptMethod -Name WaitForExit -Value {{ param($ms) $true }}\n"
    "$lease = @{{ Label = 'mlv:t:build'; BuildLabel = 'build'; Ready = '{ready}'; Stop = '{stop}'; "
    "ExitFile = '{d}\\x.exit.json'; Log = '{d}\\x.log'; Lines = [System.Collections.Generic.List[string]]::new(); "
    "Process = $p; Ticket = ''; Holder = $null; Owner = $null; Gone = ''; Tail = ''; LogUnread = $false; ReadySeen = $true }}\n"
)


def _sleeping_holder(stop: Path, result: Path, delay: int) -> subprocess.Popen:
    # Sleeps $delay s, then polls for the stop file for at most 20 s: 'stopped' when it saw it, else 'held'.
    script = (f"Start-Sleep -Seconds {delay}; $t = [Diagnostics.Stopwatch]::StartNew(); "
              f"while (-not (Test-Path -LiteralPath '{stop}')) {{ if ($t.Elapsed.TotalSeconds -gt 20) "
              f"{{ Set-Content -LiteralPath '{result}' -Value held; exit 2 }}; Start-Sleep -Milliseconds 200 }}; "
              f"Set-Content -LiteralPath '{result}' -Value stopped")
    return subprocess.Popen([PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-Command", script], env=_env())


@pytest.mark.parametrize("partial, delay, kept", [
    ("holder", 2, False),    # the holder line is on disk: the 10 s wait sees the holder take the stop and end
    ("holder", 13, True),    # still asleep after the wait: not proven gone, so the stop file stays for it
    ("ticket", 2, True),     # no holder line yet: nothing can prove it gone, so the stop file stays
])
def test_a_partial_ready_file_keeps_the_stop_file_while_its_holder_may_still_run(box, partial, delay, kept) -> None:
    d = box["dir"]
    ready, stop, result = d / "x.ready", d / "x.stop", d / "holder-result.txt"
    holder = _sleeping_holder(stop, result, delay)
    try:
        line = "\"holder={0}@{1}`n\" -f $h.Id, $h.StartTime.ToUniversalTime().Ticks" if partial == "holder" else "''"
        done = _ps(["-Command",
                    f". '{GUARD}' -Library\n"
                    f"$h = Get-Process -Id {holder.pid}\n"
                    f"[IO.File]::WriteAllText('{ready}', \"t-1:1`n\" + ({line}))\n"
                    + _STOP_HOLDER_LEASE.format(ready=ready, stop=stop, d=d) +
                    "Exit-HeavySlotHolderGone $lease\n"])
        holder.wait(timeout=60)
    finally:
        if holder.poll() is None:
            holder.kill()
            holder.wait()
    out = done.stdout + done.stderr
    assert done.returncode == 1, out
    assert "BUILD_HEAVY_SLOT_COULD_NOT_CHECK label=build code=1 reason=ready file incomplete" in done.stdout, out
    assert result.read_text(encoding="ascii").strip() == "stopped", f"the holder never saw a stop file: {out}"
    assert stop.exists() == kept, out


def test_the_stop_file_is_needed_until_its_holder_is_proven_gone(box) -> None:
    # The one predicate behind every stop-file write and delete (r8, 3e68ca85-A1 and its siblings): needed while heavy-slot's
    # wrapper runs, and after it ended until the holder named by a written holder line, complete record or not, is gone.
    d = box["dir"]
    cases = {
        "running-no-ready": (None, False),
        "ended-no-ready": (None, True),
        "ended-ticket-only": ("t-1:1`n", True),
        "ended-partial-live": ("t-1:1`nholder={live}`n", True),
        "ended-partial-dead": ("t-1:1`nholder=2147483646@1`n", True),
        "ended-complete-dead": ("t-1:1`nholder=2147483646@1`nowner=none`nend`n", True),
        # A holder line with no newline yet may be cut short ('8420@1' of '8420@1234...'), so it proves nothing.
        "ended-unfinished-line": ("t-1:1`nholder=2147483646@1", True),
    }
    body = f". '{GUARD}' -Library\n$me = Get-Process -Id $PID; $live = '{{0}}@{{1}}' -f $PID, $me.StartTime.ToUniversalTime().Ticks\n"
    for name, (text, exited) in cases.items():
        ready = d / f"{name}.ready"
        if text is not None:
            body += f"[IO.File]::WriteAllText('{ready}', (\"{text}\" -replace '\\{{live\\}}', $live))\n"
        body += (f"$p = [pscustomobject]@{{ Id = 1; HasExited = ${str(exited).lower()} }}\n"
                 f"$lease = @{{ Ready = '{ready}'; Process = $p; Holder = $null; ReadySeen = ${str(text is not None).lower()} }}\n"
                 f"Write-Output ('{name}=' + (Test-HeavySlotStopNeeded $lease))\n")
    done = _ps(["-Command", body])
    out = done.stdout + done.stderr
    want = {"running-no-ready": True, "ended-no-ready": True, "ended-ticket-only": True, "ended-partial-live": True,
            "ended-partial-dead": False, "ended-complete-dead": False, "ended-unfinished-line": True}
    for name, needed in want.items():
        assert f"{name}={needed}" in done.stdout, out


def test_the_holder_binds_the_slot_owner_to_its_exported_start_time(box) -> None:
    # r4 sol B2: the holder names the owner only when the process under the HEAVY_SLOT_HELD pid started at the exported
    # HEAVY_SLOT_HELD_START. Another start time (the pid was reused) or no readable value is written as @-1, which no
    # process matches. The owner here is this pwsh; the stop file exists, so each holder writes its ready file and ends.
    done = _ps(["-Command",
                f". '{GUARD}' -Library\n"
                f"$stop = '{box['dir'] / 'x.stop'}'; Set-Content -LiteralPath $stop -Value stop\n"
                "$me = (Get-Process -Id $PID).StartTime.ToUniversalTime()\n"
                "$exe = (Get-Process -Id $PID).Path\n"
                "foreach ($case in @(@('match', $me.ToString('o')), @('reused', '2025-10-26T18:26:40.0000000Z'), @('missing', ''), @('garbage', 'not-a-time'))) {\n"
                f"    $ready = '{box['dir']}' + '\\' + $case[0] + '.ready'\n"
                "    $env:HEAVY_SLOT_HELD = \"t-1:$PID\"; $env:HEAVY_SLOT_HELD_START = $case[1]\n"
                "    $null = & $exe -NoProfile -NonInteractive -EncodedCommand (New-HeavySlotHolder $ready $stop)\n"
                "    $owner = [regex]::Match((Get-Content -LiteralPath $ready -Raw), '(?m)^owner=(.*)$').Groups[1].Value.Trim()\n"
                "    Write-Output (\"{0}={1}\" -f $case[0], ($owner -replace \"^$PID@\", 'me@'))\n"
                "}\n"
                "Write-Output \"ticks=$($me.Ticks)\"\n"])
    out = done.stdout
    ticks = re.search(r"ticks=(\d+)", out)
    assert ticks, out + done.stderr
    assert f"match=me@{ticks.group(1)}" in out, out + done.stderr
    for case in ("reused", "missing", "garbage"):
        assert f"{case}=me@-1" in out, out + done.stderr


def test_a_slot_owner_whose_start_time_is_not_the_exported_one_is_no_admission(box) -> None:
    # r4 sol B2 end to end: heavy-slot exports a start time its pid no longer has; the build is never admitted.
    done = _heavy(box, "run", ["-Command", _marker_command(box)],
                  extra={"STUB_HEAVY_SLOT_HELD_START": "2025-10-26T18:26:40.0000000Z"})
    assert done.returncode == 3, done.stdout + done.stderr
    assert "BUILD_HEAVY_SLOT_REQUEUE label=build " in done.stdout, done.stdout + done.stderr
    assert re.search(r"reason=(slot-owner|holder)-exited-after-ready", done.stdout), done.stdout
    assert "heavy-slot: admitted" not in done.stderr
    assert not box["marker"].exists() and not box["slot1"].exists() and not box["lock"].exists()


def test_a_slot_lost_while_the_admitted_line_is_written_is_a_requeue_before_the_action(box) -> None:
    # r4 sol B3: the admitted line can block on an undrained stderr; the holder ends while it does (the log call is wrapped
    # to end it). The slot is checked again after the line, so the action never starts and the loss is not "during".
    done = _library_driver(
        box,
        "$script:origLog = ${function:Write-BuildGuardLog}\n"
        "function Write-BuildGuardLog([string]$Message) {\n"
        "    if ($Message -like 'admitted label=*' -and $heavy -and $heavy.Holder) {\n"
        "        Stop-Process -Id $heavy.Holder.Pid -Force; Wait-Process -Id $heavy.Holder.Pid -Timeout 20 -ErrorAction Ignore }\n"
        "    & $script:origLog $Message }\n"
        f"Invoke-BuildGuard -Label 'build' -Options $opts -Action {{ param($Jobs) Set-Content -LiteralPath '{box['marker']}' -Value ran }}\n",
        str(box["lock"]),
    )
    assert done.returncode == 3, done.stdout + done.stderr
    assert "BUILD_HEAVY_SLOT_REQUEUE label=build " in done.stdout and "reason=holder-exited-before-action" in done.stdout, done.stdout + done.stderr
    assert "HEAVY_SLOT_LOST_DURING_ACTION" not in done.stdout + done.stderr
    assert not box["marker"].exists() and not box["slot1"].exists() and not box["lock"].exists(), "nothing is built without a live heavy slot"


# r10 (sol r9 B1, row 8): the loss label follows whether the action started. Every release reached before the action (the
# memory deadline, a path refusal, a pin mismatch at run, a throw unwinding before the action) reports a lost holder as the
# before-action REQUEUE shape, never HEAVY_SLOT_LOST_DURING_ACTION; the refusal's own typed line and exit code are unchanged.
# The holder is ended from a shadowed guard function, so "lost before the decision" is deterministic, not a race.
_KILL_HOLDER = (
    "function Stop-TestHolder {\n"
    "    if ($heavy -and $heavy.Holder -and -not $script:holderKilled) {\n"
    "        $script:holderKilled = $true\n"
    "        Stop-Process -Id $heavy.Holder.Pid -Force; Wait-Process -Id $heavy.Holder.Pid -Timeout 20 -ErrorAction Ignore } }\n"
)


def _assert_lost_before_the_action(box: dict, done: subprocess.CompletedProcess) -> None:
    assert "heavy-slot: admitted" in done.stderr, done.stdout + done.stderr
    assert "BUILD_HEAVY_SLOT_REQUEUE label=build " in done.stdout, done.stdout + done.stderr
    assert "reason=holder-exited-before-action" in done.stdout, done.stdout
    assert "HEAVY_SLOT_LOST_DURING_ACTION" not in done.stdout + done.stderr, "zero actions ran: nothing was lost during one"
    assert not box["marker"].exists(), "the action never ran"


def test_a_holder_lost_before_the_memory_deadline_refusal_is_not_lost_during_the_action(box) -> None:
    # Sol r9 row 8, its literal input: DeadlineMinutes=0, memory {"freePhysGB":0,"freeCommitGB":0}, a live lease admitted,
    # and the holder exits before the memory decision.
    zero = _write_json(box["dir"] / "memory-zero.json", [{"freePhysGB": 0, "freeCommitGB": 0}])
    done = _library_driver(
        box,
        _KILL_HOLDER
        + "$script:origMem = ${function:Get-BuildGuardMemory}\n"
        "function Get-BuildGuardMemory([hashtable]$Options) { Stop-TestHolder; & $script:origMem $Options }\n"
        f"$opts.DeadlineMinutes = 0; $opts.MemoryProbeFile = '{zero}'\n"
        f"Invoke-BuildGuard -Label 'build' -Options $opts -Action {{ param($Jobs) Set-Content -LiteralPath '{box['marker']}' -Value ran }}\n",
        str(box["lock"]),
    )
    assert done.returncode == 3, done.stdout + done.stderr
    _assert_lost_before_the_action(box, done)
    assert "BUILD_MEM_REFUSED label=build freePhysGB=0 freeCommitGB=0" in done.stdout, done.stdout
    assert done.stdout.index("BUILD_HEAVY_SLOT_REQUEUE") < done.stdout.index("BUILD_MEM_REFUSED"), "the slot goes back first"
    assert not box["slot1"].exists() and not box["lock"].exists()
    assert list((box["dir"] / "heavy-slot").iterdir()) == []


def test_a_holder_lost_while_memory_stays_low_is_a_before_action_loss_in_command_mode(box) -> None:
    # The same class through command mode: the holder is alive at admission and ends during a 5 s memory poll; memory never
    # passes, so the deadline refusal is the release.
    done = _heavy(box, "readyexit", ["-PollSeconds", "5", "-DeadlineMinutes", "0.07", "-Command", _marker_command(box)],
                  extra={"STUB_HEAVY_SLOT_HOLD_S": "3"}, memory=[{"freePhysGB": 0, "freeCommitGB": 0}])
    assert done.returncode == 3, done.stdout + done.stderr
    _assert_lost_before_the_action(box, done)
    assert "BUILD_HEAVY_SLOT_REQUEUE label=build code=0 ticket=stub-" in done.stdout, done.stdout
    assert "BUILD_MEM_REFUSED label=build freePhysGB=0 freeCommitGB=0" in done.stdout, done.stdout
    assert list((box["dir"] / "heavy-slot").iterdir()) == []


def test_a_throw_before_the_action_with_the_holder_gone_is_not_lost_during_the_action(box) -> None:
    # Sibling (sol's sweep, G:1281): the process census throws after the holder ended; the outer finally releases a slot
    # whose action never started. The throw still reaches the Library caller.
    done = _library_driver(
        box,
        _KILL_HOLDER
        + "function Get-BuildGuardJobs([hashtable]$Options, [int]$SelfPid) { Stop-TestHolder; throw 'census exploded' }\n"
        "try { Invoke-BuildGuard -Label 'build' -Options $opts -Action { param($Jobs)\n"
        f"    Set-Content -LiteralPath '{box['marker']}' -Value ran }} }} catch {{ Write-Output \"caught=$($_.Exception.Message)\" }}\n",
        str(box["lock"]),
    )
    assert "caught=census exploded" in done.stdout, done.stdout + done.stderr
    _assert_lost_before_the_action(box, done)
    assert not box["slot1"].exists() and not box["lock"].exists()


def test_a_holder_lost_before_a_path_refusal_is_not_lost_during_the_action(box) -> None:
    # Sibling (sol's sweep, G:1227): the build slot refuses its path after the holder ended. The refusal keeps exit 2.
    done = _library_driver(
        box,
        _KILL_HOLDER
        + "function Invoke-BuildSlotAcquire([hashtable]$Options, [string]$Label) {\n"
        "    Stop-TestHolder; return @{ Acquired = $false; Held = ''; Refused = 'test refusal' } }\n"
        f"Invoke-BuildGuard -Label 'build' -Options $opts -Action {{ param($Jobs) Set-Content -LiteralPath '{box['marker']}' -Value ran }}\n",
        str(box["lock"]),
    )
    assert done.returncode == 2, done.stdout + done.stderr
    _assert_lost_before_the_action(box, done)
    assert "BUILD_GUARD_PATH_REFUSED label=build option=LockPath " in done.stdout, done.stdout


def test_a_holder_lost_before_a_pin_mismatch_at_run_is_not_lost_during_the_action(box) -> None:
    # Sibling inside Enter-HeavySlot (G:1117): heavy-slot's own PIN MISMATCH refuses after admission's liveness check; the
    # holder ends in between (the marker scan is the step between them). The refusal keeps exit 3.
    done = _library_driver(
        box,
        "function Where-Object { param([scriptblock]$FilterScript, [Parameter(ValueFromPipeline = $true)] $InputObject)\n"
        "    begin { if ($lease -and $lease.Holder -and -not $script:holderKilled) { $script:holderKilled = $true\n"
        "        Stop-Process -Id $lease.Holder.Pid -Force; Wait-Process -Id $lease.Holder.Pid -Timeout 20 -ErrorAction Ignore } }\n"
        "    process { if ($FilterScript.InvokeWithContext($null, [psvariable]::new('_', $InputObject))) { $InputObject } } }\n"
        f"Invoke-BuildGuard -Label 'build' -Options $opts -Action {{ param($Jobs) Set-Content -LiteralPath '{box['marker']}' -Value ran }}\n",
        str(box["lock"]),
        extra={"STUB_HEAVY_SLOT_MODE": "pinwarn"},
    )
    assert done.returncode == 3, done.stdout + done.stderr
    assert "BUILD_HEAVY_SLOT_REFUSED label=build reason=pin-mismatch-at-run" in done.stdout, done.stdout + done.stderr
    assert "BUILD_HEAVY_SLOT_REQUEUE label=build " in done.stdout and "reason=holder-exited-before-action" in done.stdout, done.stdout
    assert "HEAVY_SLOT_LOST_DURING_ACTION" not in done.stdout + done.stderr
    assert not box["marker"].exists()


def test_control_a_live_holder_with_low_memory_gives_only_the_memory_refusal(box) -> None:
    # Sol's control 1: nothing is lost, so no loss line of either shape.
    done = _heavy(box, "run", ["-DeadlineMinutes", "0", "-Command", _marker_command(box)],
                  memory=[{"freePhysGB": 0, "freeCommitGB": 0}])
    assert done.returncode == 3, done.stdout + done.stderr
    assert "BUILD_MEM_REFUSED label=build freePhysGB=0 freeCommitGB=0" in done.stdout, done.stdout
    assert "BUILD_HEAVY_SLOT_REQUEUE" not in done.stdout
    assert "HEAVY_SLOT_LOST_DURING_ACTION" not in done.stdout + done.stderr
    assert not box["marker"].exists()


def test_control_a_dead_holder_with_enough_memory_is_a_before_action_requeue(box) -> None:
    # Sol's control 2: memory passes, the holder is gone at the last check: the existing before-action REQUEUE, exit 3.
    done = _library_driver(
        box,
        _KILL_HOLDER
        + "$script:origMem = ${function:Get-BuildGuardMemory}\n"
        "function Get-BuildGuardMemory([hashtable]$Options) { Stop-TestHolder; & $script:origMem $Options }\n"
        f"Invoke-BuildGuard -Label 'build' -Options $opts -Action {{ param($Jobs) Set-Content -LiteralPath '{box['marker']}' -Value ran }}\n",
        str(box["lock"]),
    )
    assert done.returncode == 3, done.stdout + done.stderr
    _assert_lost_before_the_action(box, done)
    assert done.stdout.count("BUILD_HEAVY_SLOT_REQUEUE") == 1, done.stdout
    assert "BUILD_MEM_REFUSED" not in done.stdout


@pytest.mark.parametrize("code", [0, 7])
def test_control_a_holder_lost_during_the_action_is_still_lost_during_the_action(box, code) -> None:
    # Sol's row 10: the holder exits DURING the action; the loss stays LOST_DURING_ACTION and the action keeps its code.
    done = _library_driver(
        box,
        _KILL_HOLDER
        + "Invoke-BuildGuard -Label 'build' -Options $opts -Action { param($Jobs)\n"
        f"    Stop-TestHolder; Set-Content -LiteralPath '{box['marker']}' -Value ran; $global:LASTEXITCODE = {code} }}\n"
        "exit $LASTEXITCODE\n",
        str(box["lock"]),
    )
    assert done.returncode == code, done.stdout + done.stderr
    assert "HEAVY_SLOT_LOST_DURING_ACTION label=build " in done.stdout, done.stdout + done.stderr
    assert "BUILD_HEAVY_SLOT_REQUEUE" not in done.stdout
    assert box["marker"].exists(), "the action ran to its end"


# r4 sol B4/B5 seams: Get-Process is shadowed so the pid's process can change between calls (a reused pid) or lose its start
# time after the lookup (it ended). Stop-Process is shadowed too, so nothing real is ever stopped.
_PROCESS_SEAM = (
    "$script:calls = [System.Collections.Generic.List[string]]::new()\n"
    "function New-FakeProcess([long]$Ticks, [string]$Name, [switch]$Throws) {\n"
    "    $p = [pscustomobject]@{ Id = 8420; HasExited = $false; Handle = [IntPtr]1; Name = $Name }\n"
    "    if ($Throws) { $p | Add-Member -MemberType ScriptProperty -Name StartTime -Value { throw 'the process has exited' } }\n"
    "    else { $p | Add-Member -MemberType ScriptProperty -Name StartTime -Value ([scriptblock]::Create(\"[DateTime]::new($Ticks, 'Utc')\")) }\n"
    "    $p | Add-Member -MemberType ScriptMethod -Name Kill -Value { $script:calls.Add('KILL ' + $this.Name) }\n"
    "    return $p }\n"
    "function Stop-Process { param([int]$Id, [switch]$Force, $ErrorAction) $script:calls.Add(\"STOP-PID $Id\") }\n"
    "$script:seq = @()\n"
    "function Get-Process { param([int]$Id, $ErrorAction) $next = $script:seq[0]; if ($script:seq.Count -gt 1) { $script:seq = @($script:seq | Select-Object -Skip 1) }; $next }\n"
)


def test_a_holder_stop_never_reaches_a_process_that_took_its_pid(box) -> None:
    # r4 sol B4: the stop file cannot be written and the wrapper has ended, so the holder is stopped directly. Only the
    # process whose identity was checked may be stopped (through that same handle), never a pid resolved again later.
    lease = ("$lease = @{{ Label = 'mlv:t:build'; Stop = '{stop}'; Process = [pscustomobject]@{{ Id = 1; HasExited = $true }}; "
             "Holder = @{{ Pid = 8420; Ticks = 638971000020000000 }} }}\n").format(stop=box["dir"] / "no-such-dir" / "x.stop")
    done = _ps(["-Command",
                f". '{GUARD}' -Library\n" + _PROCESS_SEAM + lease
                + "$orig = New-FakeProcess 638971000020000000 'original'; $repl = New-FakeProcess 638971000030000000 'replacement'\n"
                # Reused after the identity check: the first lookup is the holder, every later one the replacement.
                "$script:seq = @($orig, $repl); Send-HeavySlotStop $lease\n"
                "Write-Output \"after=[$($script:calls -join ',')]\"; $script:calls.Clear()\n"
                # Reused before the check: no lookup ever returns the holder.
                "$script:seq = @($repl); Send-HeavySlotStop $lease\n"
                "Write-Output \"before=[$($script:calls -join ',')]\"\n"])
    assert "after=[KILL original]" in done.stdout, done.stdout + done.stderr
    assert "before=[]" in done.stdout, done.stdout + done.stderr
    assert "reason=identity-unverified" in done.stderr, done.stderr


def test_a_start_time_that_cannot_be_read_after_the_lookup_is_gone_never_alive(box) -> None:
    # r4 sol B5: the holder is found, then ends before its start time is read, so the read throws. That is no proof of
    # life: the identity check is false and the holder state is gone, never alive.
    ready = box["dir"] / "x.ready"
    done = _ps(["-Command",
                f". '{GUARD}' -Library\n" + _PROCESS_SEAM
                + f"Set-Content -LiteralPath '{ready}' -Value @('stub-1:8420', 'holder=8420@638971000020000000', 'owner=none', 'end') -Encoding ascii\n"
                "$script:seq = @((New-FakeProcess 0 'ended' -Throws))\n"
                "Write-Output \"identity=$(Test-HeavySlotIdentity @{ Pid = 8420; Ticks = 638971000020000000 })\"\n"
                f"$lease = @{{ Ready = '{ready}'; Holder = $null; Owner = $null; Gone = ''; Process = [pscustomobject]@{{ HasExited = $false }} }}\n"
                "Write-Output \"state=$(Get-HeavySlotHolderState $lease) gone=$($lease.Gone)\"\n"])
    assert "identity=False" in done.stdout, done.stdout + done.stderr
    assert "state=gone gone=holder-exited" in done.stdout, done.stdout + done.stderr


def test_a_half_written_log_line_is_never_kept_in_place_of_the_whole_one(box) -> None:
    # r4 adversary A2: the log is read while heavy-slot is still writing its PIN MISMATCH warning. The half line must not be
    # kept, or the finished line (same line count) is never read and the pin refusal is missed. Once heavy-slot has ended,
    # a last line without a newline is complete and is kept.
    log = box["dir"] / "x.log"
    done = _ps(["-Command",
                f". '{GUARD}' -Library\n"
                f"$lease = @{{ Log = '{log}'; Lines = [System.Collections.Generic.List[string]]::new(); LogUnread = $false; Tail = ''; "
                "Process = [pscustomobject]@{ HasExited = $false } }\n"
                f"[IO.File]::WriteAllText('{log}', \"HEAVY-SLOT TICKET t1 11111111111111111111111111111111`nHEAVY-SLOT WARN: PIN MIS\")\n"
                "Send-HeavySlotLines $lease 2>$null\n"
                f"[IO.File]::AppendAllText('{log}', \"MATCH: running changed script`n\")\n"
                "Send-HeavySlotLines $lease 2>$null\n"
                "Write-Output \"pin=$(@($lease.Lines | Where-Object { $_ -match 'PIN MISMATCH' }).Count) n=$($lease.Lines.Count)\"\n"
                f"[IO.File]::AppendAllText('{log}', 'HEAVY-SLOT last words')\n"
                "Send-HeavySlotLines $lease 2>$null\n"
                "Write-Output \"running=$($lease.Lines.Count) tail=[$($lease.Tail)]\"\n"
                "$lease.Process = [pscustomobject]@{ HasExited = $true }\n"
                "Send-HeavySlotLines $lease 2>$null\n"
                "Write-Output \"ended=$($lease.Lines.Count) last=[$($lease.Lines[-1])]\"\n"])
    assert "pin=1 n=2" in done.stdout, done.stdout + done.stderr
    assert "running=2 tail=[HEAVY-SLOT last words]" in done.stdout, done.stdout + done.stderr
    assert "ended=3 last=[HEAVY-SLOT last words]" in done.stdout, done.stdout + done.stderr


def test_no_slot_is_a_typed_line_never_a_silent_bypass(box) -> None:
    # r4 adversary A1: -NoSlot takes neither slot (it is for callers that build nothing, like -PrintJobs). The bypass is
    # written as a typed line, so it can never pass for a build under the machine heavy slot.
    done = _library_driver(
        box,
        "Invoke-BuildGuard -Label 'nslot' -NoSlot -Options $opts -Action { param($Jobs) Write-Output \"ACTION_RAN jobs=$Jobs\" }\n",
        str(box["lock"]),
    )
    assert done.returncode == 0, done.stdout + done.stderr
    assert "ACTION_RAN jobs=4" in done.stdout
    assert "BUILD_GUARD_NO_SLOT label=nslot reason=-NoSlot" in done.stderr, done.stderr
    assert _stub_calls(box) == []
    printed = _heavy(box, "run", ["-PrintJobs"])
    assert printed.stdout.strip() == "-j4" and "BUILD_GUARD_NO_SLOT label=build" in printed.stderr


@pytest.mark.parametrize("holder, owner", [
    ("holder=2147483648@638971000020000000", "owner=none"),
    ("holder=1@9223372036854775808", "owner=none"),
    ("holder=1@638971000020000000", "owner=2147483648@1"),
    ("holder=1@638971000020000000", "owner=1@9223372036854775808"),
])
def test_an_out_of_range_identity_in_the_ready_file_is_unreadable_not_a_throw(box, holder, owner) -> None:
    # r4 adversary A3 (advisory): a pid or tick count too large for its type is a typed unreadable, never a throw that skips
    # the COULD-NOT-CHECK path.
    ready = box["dir"] / "x.ready"
    done = _ps(["-Command",
                f". '{GUARD}' -Library\n"
                f"Set-Content -LiteralPath '{ready}' -Value @('t:1', '{holder}', '{owner}', 'end') -Encoding ascii\n"
                f"$lease = @{{ Ready = '{ready}'; Holder = $null; Owner = $null; Gone = ''; Process = [pscustomobject]@{{ HasExited = $false }} }}\n"
                "try { Write-Output \"state=$(Get-HeavySlotHolderState $lease)\" } catch { Write-Output \"threw=$($_.Exception.GetType().Name)\" }\n"])
    assert "state=unreadable" in done.stdout, done.stdout + done.stderr


def test_fractional_minutes_reach_heavy_slot_as_plain_decimals_in_any_culture(box) -> None:
    # r4 adversary 326a0345-A1: a Library caller under de-DE passes 0.5 minutes. heavy-slot reads only ^\d+(\.\d+)?m$, so
    # '0,5m' would be a usage error (a marked 77, a REQUEUE with nothing built). Both --wait and --eta go out as '0.5m'.
    done = _library_driver(
        box,
        "[cultureinfo]::CurrentCulture = 'de-DE'\n"
        "$opts.HeavySlotWaitMinutes = 0.5; $opts.HeavySlotEtaMinutes = 0.5\n"
        "Invoke-BuildGuard -Label 'build' -Options $opts -Action { param($Jobs) Write-Output \"built=$Jobs\" }\n",
        str(box["lock"]),
    )
    assert done.returncode == 0 and "built=4" in done.stdout, done.stdout + done.stderr
    [call] = _stub_calls(box)
    argv = call["argv"]
    assert argv[argv.index("--wait") + 1] == "0.5m" and argv[argv.index("--eta") + 1] == "0.5m", argv
    assert all(re.match(r"^\d+(\.\d+)?m$", argv[argv.index(flag) + 1]) for flag in ("--wait", "--eta")), argv


@pytest.mark.parametrize("value", ["'soon'", "-5", "'NaN'"])
def test_an_eta_heavy_slot_cannot_read_is_refused_before_heavy_slot_starts(box, value) -> None:
    # r4 adversary 326a0345-A1 sibling: --eta gets the same pre-launch check as --wait, so a value heavy-slot would reject
    # is a typed refusal with nothing launched, never a usage exit turned into a REQUEUE.
    done = _library_driver(
        box,
        f"$opts.HeavySlotEtaMinutes = {value}\n"
        f"Invoke-BuildGuard -Label 'build' -Options $opts -Action {{ param($Jobs) Set-Content -LiteralPath '{box['marker']}' -Value ran }}\n",
        str(box["lock"]),
    )
    assert done.returncode == 2, done.stdout + done.stderr
    assert "BUILD_HEAVY_SLOT_REFUSED label=build reason=invalid-option HeavySlotWaitMinutes=60 HeavySlotEtaMinutes=" in done.stdout, done.stdout
    assert _stub_calls(box) == [] and not box["marker"].exists()


@pytest.mark.parametrize("option, value", [
    ("HeavySlotEtaMinutes", "15372286729L"), ("HeavySlotEtaMinutes", "10081"),
    ("HeavySlotWaitMinutes", "-1"), ("HeavySlotWaitMinutes", "10081"),
])
def test_a_duration_heavy_slots_parser_cannot_hold_is_refused_before_heavy_slot_starts(box, option, value) -> None:
    # r5b adversary 7cea1a1d-A2: heavy-slot reads ^\d+(\.\d+)?m$ into TimeSpan.FromMinutes, so a finite eta past
    # TimeSpan's range overflows its parser and a negative wait is a usage error, both after the launch (a 77 that reads as
    # COULD_NOT_CHECK). Wait and eta must be 0..10080 minutes; anything else is a typed refusal with nothing launched.
    done = _library_driver(
        box,
        f"$opts.{option} = {value}\n"
        f"Invoke-BuildGuard -Label 'build' -Options $opts -Action {{ param($Jobs) Set-Content -LiteralPath '{box['marker']}' -Value ran }}\n",
        str(box["lock"]),
    )
    assert done.returncode == 2, done.stdout + done.stderr
    assert "BUILD_HEAVY_SLOT_REFUSED label=build reason=invalid-option" in done.stdout, done.stdout + done.stderr
    assert _stub_calls(box) == [] and not box["marker"].exists()


def test_inherited_slot_selection_variables_never_reach_heavy_slot(box) -> None:
    # r5b adversary 7cea1a1d-A1: HEAVY_SLOT_NAME picks other mutexes, HEAVY_SLOT_COUNT raises the capacity, HEAVY_SLOT_DIR
    # moves the queue and HEAVY_SLOT_KEEPER_OWNER relaxes the keeper check. A guarded build always takes the canonical
    # machine slot, so none of them is passed on, whichever caller (build-release, qscreen-probe, attr-3) set it.
    # BUILD-SLOT-SCALE-TO-HOST-1 r2: the count heavy-slot gets is the canonical registry count (absent in _env's seam, so 1), never
    # the inherited 2.
    done = _library_driver(
        box,
        "Invoke-BuildGuard -Label 'build' -Options $opts -Action { param($Jobs) Write-Output \"built=$Jobs\" }\n",
        str(box["lock"]),
        extra={"HEAVY_SLOT_NAME": "Global\\HeavySlotTest-sol", "HEAVY_SLOT_COUNT": "2",
               "HEAVY_SLOT_DIR": str(box["dir"] / "other-slots"), "HEAVY_SLOT_KEEPER_OWNER": "S-1-1-0"},
    )
    assert done.returncode == 0 and "built=4" in done.stdout, done.stdout + done.stderr
    [call] = _stub_calls(box)
    assert call["slotEnv"] == {"name": None, "count": "1", "dir": None, "keeperOwner": None,
                               "held": None, "heldStart": None, "heldName": None}, call["slotEnv"]


def test_an_inherited_holder_not_proven_canonical_never_reaches_heavy_slot(box) -> None:
    # r7b adversary 01aa4e7b-A2: an ancestor run with HEAVY_SLOT_COUNT=2 holds slot 1 and exports its genuine HEAVY_SLOT_HELD.
    # heavy-slot would pass it through (it checks the slot set and ancestry, not the slot), admitting this build beside the
    # canonical holder. The guard keeps an inherited holder only when its held record proves slot 0 of one; this one has none.
    held = "20261028T000000000Z-4242-abcdef:4242"
    done = _heavy(box, "run", ["-Command", "exit 0"],
                  extra={"HEAVY_SLOT_HELD": held, "HEAVY_SLOT_HELD_START": "2026-10-28T00:00:00.0000000Z",
                         "HEAVY_SLOT_HELD_NAME": "Global\\HeavySlot"})
    assert done.returncode == 0, done.stdout + done.stderr
    [call] = _stub_calls(box)
    assert call["slotEnv"]["held"] is None and call["slotEnv"]["heldStart"] is None and call["slotEnv"]["heldName"] is None, call
    assert f"[build-guard] heavy-slot: inherited HEAVY_SLOT_HELD={held} not passed through" in done.stderr, done.stderr


def test_only_a_held_record_for_slot_0_of_one_counts_as_the_canonical_slot(tmp_path) -> None:
    # r7b adversary 01aa4e7b-A2, the record check: slot 0 of the one-slot Global\HeavySlot set passes; slot 1 of two, another
    # slot set, a missing or unreadable record and a malformed value do not.
    records = {
        "canon": {"slotName": "Global\\HeavySlot", "slotCount": 1, "slots": [0]},
        "two": {"slotName": "Global\\HeavySlot", "slotCount": 2, "slots": [1]},
        "zeroOfTwo": {"slotName": "Global\\HeavySlot", "slotCount": 2, "slots": [0]},
        "other": {"slotName": "Global\\HeavySlotTest", "slotCount": 1, "slots": [0]},
        # r7b adversary df03e61e-A1: kernel object names are case-sensitive, so Global\HEAVYSLOT-0 is another mutex.
        "upper": {"slotName": "Global\\HEAVYSLOT", "slotCount": 1, "slots": [0]},
    }
    for ticket, rec in records.items():
        _write_json(tmp_path / f"{ticket}.json", {**rec, "ticket": ticket, "pid": 1})  # r6 sol B3: a record names its own ticket and pid
    (tmp_path / "junk.json").write_text("{", encoding="ascii")
    probes = ["canon:1", "two:1", "zeroOfTwo:1", "other:1", "upper:1", "missing:1", "junk:1", "no-pid"]
    done = _ps(["-Command",
                f". '{GUARD}' -Library\n$script:HeavySlotHeldDir = '{tmp_path}'\n"
                + "".join(f"Write-Output ('{p} -> ' + [string](Test-HeavySlotHeldCanonical '{p}'))\n" for p in probes)])
    out = done.stdout + done.stderr
    assert re.search(r"^canon:1 -> $", done.stdout, re.M), out
    for p in probes[1:]:
        assert re.search(rf"^{re.escape(p)} -> \S", done.stdout, re.M), out


def test_r15_pass16_a2_a_held_record_field_that_is_an_array_is_not_the_scalar_it_contains(tmp_path) -> None:
    # Adversary a83b407f A2 siblings :711/:712: [string]@('Global\HeavySlot') is 'Global\HeavySlot' and [string]@(1) is '1', so a record whose
    # slotName or slotCount was a one-element array passed as the canonical slot; a root ARRAY holding the record was unwrapped by ConvertFrom-Json.
    canon = {"slotName": "Global\\HeavySlot", "slotCount": 1, "slots": [0]}
    records = {
        "canon": canon,
        "nameArr": {**canon, "slotName": ["Global\\HeavySlot"]},
        "countArr": {**canon, "slotCount": [1]},
        "rootArr": [canon],
        "nameObj": {**canon, "slotName": {"n": "Global\\HeavySlot"}},
    }
    for ticket, rec in records.items():
        _write_json(tmp_path / f"{ticket}.json", rec if isinstance(rec, list) else {**rec, "ticket": ticket, "pid": 1})
    probes = list(records)
    done = _ps(["-Command",
                f". '{GUARD}' -Library\n$script:HeavySlotHeldDir = '{tmp_path}'\n"
                + "".join(f"Write-Output ('{p}:1 -> ' + [string](Test-HeavySlotHeldCanonical '{p}:1'))\n" for p in probes)])
    out = done.stdout + done.stderr
    assert re.search(r"^canon:1 -> $", done.stdout, re.M), out
    for p in probes[1:]:
        assert re.search(rf"^{re.escape(p)}:1 -> \S", done.stdout, re.M), out


def test_a_heavy_slot_wrapper_that_ends_before_admission_still_leaves_the_stop_file(box) -> None:
    # r7b adversary 01aa4e7b-A1: heavy-slot's cmd wrapper ends (exit 1, no marker, no ready file) while the heavy-slot child it
    # started may still be queued. That child could admit a holder later, which a persistent host would never stop; the stop
    # file is written on every way out before admission, so the holder ends as soon as it starts.
    done = _heavy(box, "bare", ["-Command", "exit 0"], extra={"STUB_HEAVY_SLOT_CODE": "1"})
    assert done.returncode == 1, done.stdout + done.stderr
    assert "BUILD_HEAVY_SLOT_COULD_NOT_CHECK label=build code=1" in done.stdout, done.stdout
    stops = list((box["dir"] / "heavy-slot").glob("*.stop"))
    assert len(stops) == 1, f"no stop file was left for a surviving heavy-slot child: {list((box['dir'] / 'heavy-slot').iterdir())}"


def test_a_heavy_slot_tree_kill_at_release_keeps_the_callers_exit_code(box) -> None:
    # r5b adversary 7cea1a1d-A3: the action ends with native exit 9 and the stop file cannot be written, so the release
    # ends heavy-slot with taskkill. taskkill must not overwrite the $LASTEXITCODE a Library caller exits with.
    done = _library_driver(
        box,
        "Invoke-BuildGuard -Label 'build' -Options $opts -Action { param($Jobs)\n"
        "    New-Item -ItemType Directory -Path $heavy.Stop | Out-Null\n"
        "    cmd /c exit 9 }\n"
        "exit $LASTEXITCODE\n",
        str(box["lock"]),
    )
    assert "stop file not written" in done.stderr, done.stdout + done.stderr
    assert done.returncode == 9, done.stdout + done.stderr


@pytest.mark.parametrize("option", ["HeavySlotWaitMinutes", "HeavySlotEtaMinutes"])
def test_negative_zero_minutes_reach_heavy_slot_as_a_readable_duration(box, option) -> None:
    # r5b adversary eef65194-A1: -0.0 is in range but formats as '-0m', which heavy-slot's parser refuses after the launch.
    # It is zero, so it goes out as '0m' and the build runs.
    done = _library_driver(
        box,
        f"$opts.{option} = -0.0\n"
        "Invoke-BuildGuard -Label 'build' -Options $opts -Action { param($Jobs) Write-Output \"built=$Jobs\" }\n",
        str(box["lock"]),
    )
    assert done.returncode == 0 and "built=4" in done.stdout, done.stdout + done.stderr
    [call] = _stub_calls(box)
    argv = call["argv"]
    flag = "--wait" if option == "HeavySlotWaitMinutes" else "--eta"
    assert argv[argv.index(flag) + 1] == "0m", argv


@pytest.mark.parametrize("host", [
    # eef65194-A2: strict mode and no $LASTEXITCODE yet (no native command ran in this host).
    "Set-StrictMode -Version Latest\n",
    # eef65194-A3: taskkill fails (the wrapper ended after the HasExited check) under a host that makes a failing native
    # command throw.
    "$global:LASTEXITCODE = 9; $ErrorActionPreference = 'Stop'; $PSNativeCommandUseErrorActionPreference = $true\n",
])
def test_a_failed_stop_file_falls_back_to_taskkill_without_a_throw_or_a_changed_exit_code(box, host) -> None:
    # r5b adversary eef65194-A2/A3: the stop file cannot be written, so heavy-slot is ended by taskkill. Neither reading
    # the caller's $LASTEXITCODE nor taskkill's own failure may throw out of the release; the caller's code is kept (and
    # stays unset when it was unset).
    stop = box["dir"] / "x.stop"
    stop.mkdir()
    done = _ps(["-Command",
                f". '{GUARD}' -Library\n" + host +
                "$p = [pscustomobject]@{ Id = 2147483646; HasExited = $false }\n"
                f"$lease = @{{ Label = 'mlv:t:build'; Stop = '{stop}'; Process = $p; Holder = $null }}\n"
                "$had = [bool](Get-Variable -Name LASTEXITCODE -Scope Global -ErrorAction Ignore)\n"
                "try { Send-HeavySlotStop $lease; Write-Output \"returned had=$had now=$([bool](Get-Variable -Name LASTEXITCODE -Scope Global -ErrorAction Ignore)) code=$(if ($had) { $global:LASTEXITCODE })\" }\n"
                "catch { Write-Output \"threw=$($_.Exception.GetType().Name): $($_.Exception.Message)\" }\n"])
    assert "stop file not written" in done.stderr, done.stdout + done.stderr
    assert "threw=" not in done.stdout, done.stdout + done.stderr
    expected = "returned had=True now=True code=9" if "= 9" in host else "returned had=False now=False code="
    assert expected in done.stdout, done.stdout + done.stderr


def test_explicit_empty_inputs_reach_the_guard_as_given(box) -> None:
    # sol hardening (r3b review): _heavy(memory=[]) and sha='' are test inputs, not requests for the defaults.
    done = _heavy(box, "run", ["-Command", _marker_command(box)], sha="", memory=[])
    assert json.loads((box["dir"] / "memory.json").read_text(encoding="ascii")) == []
    assert done.returncode == 3, done.stdout + done.stderr
    assert f"BUILD_HEAVY_SLOT_REFUSED label=build reason=pin-mismatch expected= actual={_stub_sha()}" in done.stdout
    assert _stub_calls(box) == [] and not box["marker"].exists()


@pytest.mark.parametrize("value", ["15372286720L", "'NaN'", "'sixty'"])
def test_a_wait_the_hung_tool_bound_cannot_hold_is_refused_before_heavy_slot_starts(box, value) -> None:
    # r2 adversary 090d9006-A3: a Library host that catches throws passes a wait that overflows TimeSpan (or is not a
    # number). It is a typed refusal with nothing launched, not a throw after heavy-slot started.
    done = _library_driver(
        box,
        f"$opts.HeavySlotWaitMinutes = {value}\n"
        "try { Invoke-BuildGuard -Label 'build' -Options $opts -Action { param($Jobs)\n"
        f"    Set-Content -LiteralPath '{box['marker']}' -Value ran }} }} catch {{ Write-Output \"caught=$($_.Exception.GetType().Name)\" }}\n",
        str(box["lock"]),
        host_tail="Start-Sleep -Seconds 2\nWrite-Output host-alive\n",
    )
    assert "BUILD_HEAVY_SLOT_REFUSED label=build reason=invalid-option HeavySlotWaitMinutes=" in done.stdout, done.stdout + done.stderr
    assert "driver-exit=2" in done.stdout and "caught=" not in done.stdout
    assert "host-alive" in done.stdout
    assert _stub_calls(box) == [], "heavy-slot is never started"
    hs = box["dir"] / "heavy-slot"
    assert not hs.exists() or list(hs.iterdir()) == []
    assert not box["marker"].exists() and not box["slot1"].exists() and not box["lock"].exists()


def test_the_hung_tool_bound_is_monotonic() -> None:
    # r2 adversary A4: a wall-clock step must not move the bound. A clock step needs admin, so this pins the source.
    text = GUARD.read_text(encoding="ascii")
    body = text[text.index("function Enter-HeavySlot"):text.index("function Exit-HeavySlot(")]
    assert "[System.Diagnostics.Stopwatch]::StartNew()" in body and "$waitClock.Elapsed -ge $giveUp" in body
    assert "[DateTime]::UtcNow.AddMinutes" not in body and "[DateTime]::UtcNow -ge" not in body


def test_the_guard_pins_the_installed_heavy_slot_sha() -> None:
    text = GUARD.read_text(encoding="ascii")
    assert text.count(f"'{PINNED_HEAVY_SLOT_SHA}'") == 2, "the param default and the library default"
    assert "'--', $exe" in text and "heavy-slot.cmd" in text, "the shim with a quoted '--', never a bare -- to '&'"


# r6 sol r5b B2: the --exit-file marker is judged by the real admission-loop tail (stub mode 'marked': a matching marker,
# then the heavy-slot code) in a Library host, strict or not. Get-Content is shadowed for the marker file only, so the guard
# reads the shape under test; every other read reaches the disk.
_MARKER_SHAPES = {
    "as-written": "$text",
    "empty-object": "'{}'",
    "array": "'[]'",
    "null": "'null'",
    "scalar": "'75'",
    "no-reason": "($text | ConvertFrom-Json -AsHashtable | ForEach-Object { $_.Remove('reason'); $_ } | ConvertTo-Json -Compress)",
    "one-element-array": "('[' + $text.Trim() + ']')",
    # r15 pass 16 A2 (sibling :845): a field that holds a one-element ARRAY is not the scalar it contains.
    "source-array": "($text | ConvertFrom-Json -AsHashtable | ForEach-Object { $_['source'] = @($_['source']); $_ } | ConvertTo-Json -Compress)",
    "ticket-array": "($text | ConvertFrom-Json -AsHashtable | ForEach-Object { $_['ticket'] = @($_['ticket']); $_ } | ConvertTo-Json -Compress)",
    "nonce-array": "($text | ConvertFrom-Json -AsHashtable | ForEach-Object { $_['nonce'] = @($_['nonce']); $_ } | ConvertTo-Json -Compress)",
    "code-array": "($text | ConvertFrom-Json -AsHashtable | ForEach-Object { $_['code'] = @($_['code']); $_ } | ConvertTo-Json -Compress)",
}


def _marker_shape_seam(shape: str) -> str:
    return (
        "function Get-Content { param([string]$LiteralPath, [switch]$Raw, $ErrorAction = 'Continue')\n"
        "    $text = Microsoft.PowerShell.Management\\Get-Content -LiteralPath $LiteralPath -Raw:$Raw -ErrorAction $ErrorAction\n"
        "    if ($LiteralPath -notlike '*.exit.json') { return $text }\n"
        f"    return {_MARKER_SHAPES[shape]} }}\n"
    )


@pytest.mark.parametrize("strict", [True, False], ids=["strict", "non-strict"])
@pytest.mark.parametrize("shape, code, verdict", [
    ("empty-object", 75, "could-not-check"),
    ("array", 75, "could-not-check"),
    ("null", 75, "could-not-check"),
    ("scalar", 75, "could-not-check"),
    ("one-element-array", 75, "could-not-check"),
    ("source-array", 75, "could-not-check"),
    ("ticket-array", 75, "could-not-check"),
    ("nonce-array", 75, "could-not-check"),
    ("code-array", 75, "could-not-check"),
    ("no-reason", 75, "requeue"),
    ("as-written", 75, "requeue"),
    ("as-written", 76, "requeue"),
])
def test_a_marker_of_any_shape_is_a_typed_verdict_in_a_strict_mode_host(box, shape, code, verdict, strict) -> None:
    # {}, [], null and a scalar parse, then threw PropertyNotFoundException in a strict-mode host before the typed
    # classification; a matching marker without 'reason' threw on that optional field. Every shape is now a typed verdict,
    # and the optional reason never changes the identity verdict. Only one JSON object counts ('[{...}]' is not one).
    done = _library_driver(
        box,
        ("Set-StrictMode -Version Latest\n" if strict else "") + _marker_shape_seam(shape)
        + f"Invoke-BuildGuard -Label 'build' -Options $opts -Action {{ param($Jobs) Set-Content -LiteralPath '{box['marker']}' -Value ran }}\n",
        str(box["lock"]),
        extra={"STUB_HEAVY_SLOT_MODE": "marked", "STUB_HEAVY_SLOT_CODE": str(code)},
    )
    out = done.stdout + done.stderr
    assert "PropertyNotFound" not in out and "cannot be found on this object" not in out, out
    if verdict == "requeue":
        assert done.returncode == 3, out
        assert f"BUILD_HEAVY_SLOT_REQUEUE label=build code={code} ticket=stub-" in done.stdout, out
        reason = "reason= utc=" if shape == "no-reason" else "reason=timed out after 3600s waiting for the slot utc="
        assert reason in done.stdout, out
    else:
        assert done.returncode == code, out
        assert f"BUILD_HEAVY_SLOT_COULD_NOT_CHECK label=build code={code} reason=" in done.stdout, out
        assert "BUILD_HEAVY_SLOT_REQUEUE" not in done.stdout, out
    assert not box["marker"].exists() and not box["slot1"].exists() and not box["lock"].exists(), "nothing is built on a marker verdict"


def test_a_foreign_marker_in_a_strict_mode_host_is_refused_as_foreign(box) -> None:
    done = _library_driver(
        box,
        "Set-StrictMode -Version Latest\n"
        f"Invoke-BuildGuard -Label 'build' -Options $opts -Action {{ param($Jobs) Set-Content -LiteralPath '{box['marker']}' -Value ran }}\n",
        str(box["lock"]),
        extra={"STUB_HEAVY_SLOT_MODE": "forged75"},
    )
    assert done.returncode == 75, done.stdout + done.stderr
    assert "BUILD_HEAVY_SLOT_COULD_NOT_CHECK label=build code=75 reason=the exit marker does not name this run" in done.stdout
    assert not box["marker"].exists()


@pytest.mark.parametrize("text", ["{}", "[]", "5", "null", '{"ownerPid":"x"}'])
def test_the_other_json_records_read_in_a_strict_mode_host_never_throw(box, text) -> None:
    # r6 B2 class sweep: the build-slot lock record (any process can write it), the memory probe and the process table are read
    # field by field. A malformed lock is unreadable (held while fresh, reclaimed once old), a field-less memory sample reads
    # 0 (fail closed) and a field-less process row is no peer, in a strict-mode host too.
    lock = box["lock"]
    lock.write_text(text, encoding="ascii")
    mem = _write_json(box["dir"] / "memory.json", [{}])
    table = _write_json(box["dir"] / "table.json", [{"ProcessId": 5}])
    done = _ps(["-Command",
                f". '{GUARD}' -Library\nSet-StrictMode -Version Latest\n"
                f"$o = @{{ LockPath = '{lock}'; MutexName = 'Local\\MLV-BuildGuardTest-{os.getpid()}-{abs(hash(text))}'; LockExpiryMinutes = 90; "
                f"MemoryProbeFile = '{mem}'; ProcessTableFile = '{table}'; HostLogicalProcessors = 32 }}\n"
                "try { $r = Invoke-BuildSlotAcquire -Options $o -Label t; Write-Output \"fresh acquired=$($r.Acquired) held=$($r.Held)\" }"
                " catch { Write-Output \"threw=$($_.Exception.GetType().Name)\" }\n"
                f"(Get-Item -LiteralPath '{lock}').LastWriteTimeUtc = [DateTime]::UtcNow.AddMinutes(-5)\n"
                "try { $r = Invoke-BuildSlotAcquire -Options $o -Label t; Write-Output \"old acquired=$($r.Acquired)\" }"
                " catch { Write-Output \"threw=$($_.Exception.GetType().Name)\" }\n"
                "try { $m = Get-BuildGuardMemory -Options $o; Write-Output \"mem=$($m.PhysGB)/$($m.CommitGB)\" } catch { Write-Output \"threw=$($_.Exception.GetType().Name)\" }\n"
                "try { $j = Get-BuildGuardJobs -Options $o -SelfPid $PID; Write-Output \"jobs=$($j.Jobs)\" } catch { Write-Output \"threw=$($_.Exception.GetType().Name)\" }\n"])
    out = done.stdout + done.stderr
    assert "threw=" not in done.stdout, out
    if text != "null":
        # BUILD-SLOT-SCALE-TO-HOST-1: -LockPath is the legacy lock, counted as one slot in use while it is being written.
        assert "fresh acquired=False held=1 of 1 slots in use: legacy lock-being-written" in done.stdout, out
    assert "old acquired=True" in done.stdout, out
    assert "mem=0/0" in done.stdout and "jobs=4" in done.stdout, out


# r6 sol r5b B1 (card BUILD-GUARD-UNDRAINED-PIPE-SLOT-RELEASE-1): an inherited stdout or stderr that is open, full and never
# read. The guard's diagnostics must not block admission polling, the hung-tool bound or a release, and every typed refusal
# is printed only after the machine heavy slot was given back.
def _full_pipe():
    """A pipe whose buffer is full and which nobody reads: a thread stays blocked writing 128 KiB into it (nothing reaches
    disk). _release_pipe drains it afterwards."""
    read_fd, write_fd = os.pipe()

    def fill():
        try:
            os.write(write_fd, b"#" * 131072)
        except OSError:
            pass

    filler = threading.Thread(target=fill, daemon=True)
    filler.start()
    time.sleep(0.5)
    assert filler.is_alive(), "the pipe never filled"
    return read_fd, write_fd, filler


def _release_pipe(pipe, guard) -> str:
    read_fd, write_fd, filler = pipe
    chunks = []

    def drain():
        while True:
            try:
                data = os.read(read_fd, 65536)
            except OSError:
                return
            if not data:
                return
            chunks.append(data)

    drainer = threading.Thread(target=drain, daemon=True)
    drainer.start()
    try:
        guard.wait(timeout=120)
    except subprocess.TimeoutExpired:
        guard.kill()
        guard.wait()
    filler.join(timeout=30)
    os.close(write_fd)
    drainer.join(timeout=60)
    if not drainer.is_alive():
        os.close(read_fd)
    return b"".join(chunks).decode("ascii", "replace")


def _heavy_popen(box: dict, mode_args: list, memory: list = None, sha: str = None, env_extra: dict = None,
                 shim: Path = HEAVY_STUB, lock: str = None, **streams) -> subprocess.Popen:
    memory_file = _write_json(box["dir"] / "memory.json", OK_MEMORY if memory is None else memory)
    table_file = _write_json(box["dir"] / "table.json", [])
    env = _env(heavy_slot=shim, extra={"STUB_HEAVY_SLOT_MODE": "run", "STUB_HEAVY_SLOT_LOG": str(box["dir"] / "stub.log"),
                                             **(env_extra or {})})
    return subprocess.Popen(
        [PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass", "-File", str(GUARD),
         *_default_host_procs(mode_args), "-MemoryProbeFile", memory_file, "-ProcessTableFile", table_file, "-LockPath", str(box["lock"] if lock is None else lock),
         "-ExemptLogPath", str(box["exempt_log"]), "-HeavySlotSha256", _stub_sha() if sha is None else sha, *mode_args],
        stdout=streams.get("stdout", subprocess.DEVNULL), stderr=streams.get("stderr", subprocess.DEVNULL), env=env,
    )


def _released_within(box: dict, seconds: float) -> bool:
    # The stub logs its call (with the holder's end time) once heavy-slot ends, so the slot is given back.
    deadline = time.monotonic() + seconds
    while True:
        try:
            calls = _stub_calls(box)
        except ValueError:
            calls = []   # read while the stub was still writing its line
        if calls and calls[0]["childEnd"]:
            return True
        if time.monotonic() >= deadline:
            return False
        time.sleep(0.2)


_RELEASE_BOUND_S = 60


def test_an_undrained_full_stderr_never_keeps_the_heavy_slot(box) -> None:
    # sol r5b B1 repro 1: -HeavySlotWaitMinutes 0 -Command 'exit 0' with stderr open, full and never read. The waiting line
    # used to block before the hung-tool clock started, so the admitted holder was never stopped. Now the guard admits, builds,
    # releases within the bound and exits 0, all while the pipe stays full.
    pipe = _full_pipe()
    started = time.monotonic()
    guard = _heavy_popen(box, ["-HeavySlotWaitMinutes", "0", "-Command", "exit 0"], stderr=pipe[1])
    try:
        released = _released_within(box, _RELEASE_BOUND_S)
        took = time.monotonic() - started
        try:
            code = guard.wait(timeout=30)
        except subprocess.TimeoutExpired:
            code = None
    finally:
        _release_pipe(pipe, guard)
    assert released, f"the heavy slot was still held {_RELEASE_BOUND_S} s after launch behind an undrained stderr"
    assert took < _RELEASE_BOUND_S
    assert code == 0, "the guard stayed blocked on its own diagnostics after the release"
    assert not box["slot1"].exists() and not box["lock"].exists()


def test_an_undrained_full_stdout_gives_the_heavy_slot_back_before_the_refusal(box) -> None:
    # sol r5b B1 repro 2 (same class, G:791-795): the memory refusal goes to a stdout open, full and never read. The slot is
    # given back first, so it is free within the bound even while that line is still blocked; once read, the line is there.
    pipe = _full_pipe()
    guard = _heavy_popen(box, ["-DeadlineMinutes", "0", "-Command", _marker_command(box)],
                         memory=[{"freePhysGB": 0, "freeCommitGB": 0}], stdout=pipe[1])
    try:
        released = _released_within(box, _RELEASE_BOUND_S)
    finally:
        out = _release_pipe(pipe, guard)
    assert released, "the heavy slot was still held while the refusal line waited on an undrained stdout"
    assert guard.returncode == 3, out
    assert "BUILD_MEM_REFUSED label=build freePhysGB=0 freeCommitGB=0" in out, out
    assert not box["marker"].exists() and not box["slot1"].exists() and not box["lock"].exists()


# r8 (adversary 3e68ca85-A2): an ancestor that holds a heavy slot (it exported HEAVY_SLOT_HELD) keeps it until this guard
# ends, so no typed line may wait on an undrained stdout there: the pin-mismatch refusal (nothing taken) and a refusal after
# the guard's own slot was given back both end the guard within the bound. The pipe is drained afterwards (no real hang).
_ANCESTOR_REFUSALS = {
    "pin-mismatch": (["-Command", "exit 0"], None, "0" * 64, 3),
    "memory": (["-DeadlineMinutes", "0", "-Command", "exit 0"], [{"freePhysGB": 0, "freeCommitGB": 0}], None, 3),
}


@pytest.mark.parametrize("refusal", sorted(_ANCESTOR_REFUSALS))
def test_a_refusal_under_an_ancestor_slot_never_waits_on_an_undrained_stdout(box, refusal) -> None:
    args, memory, sha, want = _ANCESTOR_REFUSALS[refusal]
    pipe = _full_pipe()
    guard = _heavy_popen(box, args, memory=memory, sha=sha, env_extra={"HEAVY_SLOT_HELD": f"anc-1:{os.getpid()}"}, stdout=pipe[1])
    try:
        try:
            code = guard.wait(timeout=30)
        except subprocess.TimeoutExpired:
            code = None
    finally:
        _release_pipe(pipe, guard)
    assert code == want, f"the {refusal} refusal waited on an undrained stdout while an ancestor held the machine heavy slot"
    assert not box["slot1"].exists() and not box["lock"].exists()


def _open_exclusive(path: Path):
    """Opens path for read with no sharing (FileShare.None), so another process can neither read nor hash it."""
    import ctypes
    from ctypes import wintypes
    k32 = ctypes.WinDLL("kernel32", use_last_error=True)
    k32.CreateFileW.restype = wintypes.HANDLE
    k32.CreateFileW.argtypes = [wintypes.LPCWSTR, wintypes.DWORD, wintypes.DWORD, wintypes.LPVOID, wintypes.DWORD,
                                wintypes.DWORD, wintypes.HANDLE]
    handle = k32.CreateFileW(str(path), 0x80000000, 0, None, 3, 0x80, None)
    assert handle and handle != ctypes.c_void_p(-1).value, f"could not lock {path}: {ctypes.get_last_error()}"
    return lambda: k32.CloseHandle(wintypes.HANDLE(handle))


def test_a_cli_that_cannot_be_hashed_is_a_bounded_pin_refusal_under_an_ancestor_slot(box) -> None:
    # r8 adversary f99852cb-A1: heavy-slot.ps1 beside the shim is held open with no sharing, so Get-FileHash fails. That used
    # to be a non-terminating error record, which the host wrote synchronously to a full, undrained stderr while an ancestor
    # held the machine slot. Now it is a typed pin-mismatch refusal (actual=unreadable(...)), bounded, and the guard ends.
    shim_dir = box["dir"] / "shim"
    shutil.copytree(HEAVY_STUB_DIR, shim_dir)
    unlock = _open_exclusive(shim_dir / "heavy-slot.ps1")
    pipe = _full_pipe()
    guard = None
    try:
        guard = _heavy_popen(box, ["-Command", "exit 0"], shim=shim_dir / "heavy-slot.cmd",
                             env_extra={"HEAVY_SLOT_HELD": f"anc-1:{os.getpid()}"}, stderr=pipe[1])
        try:
            code = guard.wait(timeout=30)
        except subprocess.TimeoutExpired:
            code = None
    finally:
        if guard is not None:
            _release_pipe(pipe, guard)
        unlock()
    assert code == 3, "the guard blocked on an error record while an ancestor held the machine heavy slot"


def test_a_cli_that_cannot_be_hashed_is_a_typed_pin_refusal(box) -> None:
    # Control with drained streams: the refusal names why, and no error record reaches stderr.
    shim_dir = box["dir"] / "shim"
    shutil.copytree(HEAVY_STUB_DIR, shim_dir)
    unlock = _open_exclusive(shim_dir / "heavy-slot.ps1")
    try:
        done = _heavy(box, "run", ["-Command", _marker_command(box)], shim=shim_dir / "heavy-slot.cmd")
    finally:
        unlock()
    assert done.returncode == 3, done.stdout + done.stderr
    assert "BUILD_HEAVY_SLOT_REFUSED label=build reason=pin-mismatch expected=" in done.stdout and "actual=unreadable(" in done.stdout, done.stdout
    assert "Get-FileHash" not in done.stderr, done.stderr
    assert not box["marker"].exists()


def test_a_caller_path_with_a_nul_writes_no_error_record_under_continue(box) -> None:
    # r8 adversary d97e22c4-A1 (siblings: the lease-dir and exemption-dir probes): a path holding a NUL makes Test-Path write a
    # non-terminating error record, which the host renders to stderr synchronously, past the bounded writer, while an
    # ancestor's slot is held. Every guard probe of a caller path is Ignore-scoped or Stop-scoped and caught: no record.
    bad = "('C:\\bad' + [char]0 + '\\heavy-slot.cmd')"
    done = _ps(["-Command",
                f". '{GUARD}' -Library\n$ErrorActionPreference = 'Continue'\n"
                f"$r = @(Resolve-HeavySlotCmd @{{ HeavySlotCmd = {bad} }} 2>&1)\n"
                "Write-Output (\"resolve errors={0} value=[{1}]\" -f @($r | Where-Object { $_ -is [System.Management.Automation.ErrorRecord] }).Count, "
                "(@($r | Where-Object { $_ -isnot [System.Management.Automation.ErrorRecord] }) -join ','))\n"
                f"$o = @{{ HeavySlotCmd = '{NO_HEAVY_SLOT}'; MemoryProbeFile = '{_write_json(box['dir'] / 'memory.json', OK_MEMORY)}'; "
                f"ProcessTableFile = '{_write_json(box['dir'] / 'table.json', [])}'; LockPath = '{box['lock']}'; "
                f"MutexName = 'Local\\MLV-R8-NUL-{os.getpid()}'; ExemptLogPath = ('C:\\bad' + [char]0 + '\\exempt.log') }}\n"
                "$b = @(Invoke-BuildGuard -Label t -ExemptReason 'r8 test' -Options $o -Action { param($Jobs) 'built' } 2>&1)\n"
                "Write-Output (\"guard errors={0} built={1}\" -f @($b | Where-Object { $_ -is [System.Management.Automation.ErrorRecord] }).Count, "
                "(@($b | Where-Object { $_ -eq 'built' }).Count))\n"])
    out = done.stdout + done.stderr
    assert "resolve errors=0 value=[]" in done.stdout, out
    assert "guard errors=0 built=1" in done.stdout, out


def _host_error_lines(stderr: str) -> list:
    # Every line the guard writes to stderr is a '[build-guard]' line or a relayed 'HEAVY-SLOT ' line from heavy-slot's log;
    # anything else is an error the host rendered.
    return [line for line in stderr.splitlines() if line.strip() and not line.startswith(("[build-guard]", "HEAVY-SLOT "))]


def test_a_lock_path_on_a_missing_drive_is_a_bounded_refusal_under_an_ancestor_slot(box) -> None:
    # r9 adversary 2ab4b1b6-A1 (= r7b 5334fd83-A2): -LockPath on a drive that does not exist made the lock-path resolver throw
    # out of Invoke-BuildGuard. The host rendered that error to stderr synchronously, so with a full, undrained stderr under an
    # ancestor's heavy slot neither the guard nor the ancestor could end. Now every caller path goes through one resolver: a
    # typed refusal (exit 2) with nothing taken, and no host error record.
    pipe = _full_pipe()
    started = time.monotonic()
    guard = _heavy_popen(box, ["-Command", _marker_command(box)], lock="NoSuchBuildDrive:\\slot.lock",
                         env_extra={"HEAVY_SLOT_HELD": f"anc-1:{os.getpid()}"}, stderr=pipe[1])
    try:
        try:
            code = guard.wait(timeout=30)
        except subprocess.TimeoutExpired:
            code = None
        took = time.monotonic() - started
    finally:
        err = _release_pipe(pipe, guard)
    assert code == 2, f"the guard did not end within the bound behind an undrained stderr (code={code}): {err[-2000:]}"
    assert took < 30
    assert not _host_error_lines(err.replace("#", "")), err[-2000:]
    assert not box["marker"].exists()
    assert not _stub_calls(box), "nothing may be taken for a lock path that does not resolve"


def test_a_held_dir_on_a_missing_drive_returns_its_reason_with_no_error_record(tmp_path) -> None:
    # r9 adversary 2ab4b1b6-A1 sibling :541: the held-record lookup under a HeavySlotHeldDir on a missing drive wrote one error
    # record (Join-Path) before returning its reason. It now returns the reason only.
    done = _ps(["-Command",
                f". '{GUARD}' -Library\n$ErrorActionPreference = 'Continue'\n$script:HeavySlotHeldDir = 'NoSuchBuildDrive:\\held'\n"
                "$r = @(Test-HeavySlotHeldCanonical 'ticket-1:123' 2>&1)\n"
                "Write-Output (\"held errors={0} value=[{1}]\" -f @($r | Where-Object { $_ -is [System.Management.Automation.ErrorRecord] }).Count, "
                "(@($r | Where-Object { $_ -isnot [System.Management.Automation.ErrorRecord] }) -join ','))\n"])
    out = done.stdout + done.stderr
    assert re.search(r"^held errors=0 value=\[.*NoSuchBuildDrive.+\]$", done.stdout, re.M), out


# r9 (2ab4b1b6-A1 siblings :853 :869 and the build-slot lock dir): each caller path that cannot be used is a typed outcome on
# stdout and no host error record. 'shim' is a heavy-slot shim on another provider (fails open: shim=missing, and builds);
# 'lock-root' has no parent directory and 'lock-env' is not a file-system path (both refused, exit 2); 'lock-dir' needs a
# directory under a file (refused, exit 2); 'mutex' is an option no path resolver sees, so it reaches the command-mode backstop
# (BUILD_GUARD_ERROR, exit 1).
_CALLER_PATH_CASES = {
    "shim": (["-HeavySlotCmd", "Env:\\ComSpec"], None, 0, "HEAVY_SLOT_WARN label=build shim=missing"),
    "lock-root": ([], "C:\\", 2, "BUILD_GUARD_PATH_REFUSED label=build option=LockPath"),
    "lock-env": ([], "Env:\\MLV_R9_SLOT_LOCK", 2, "BUILD_GUARD_PATH_REFUSED label=build option=LockPath"),
    "lock-dir": ([], "{file}\\sub\\slot.lock", 2, "BUILD_GUARD_PATH_REFUSED label=build option=LockPath"),
    # 353c9a42-A3: a leaf no Windows file can have was read as a lock another build holds (BUILD_SLOT_BUSY).
    "lock-name": ([], "{dir}\\bad?.lock", 2, "BUILD_GUARD_PATH_REFUSED label=build option=LockPath"),
    "mutex": (["-MutexName", "NoSuchNamespace\\slot"], None, 1, "BUILD_GUARD_ERROR label=build code=1"),
}


@pytest.mark.parametrize("case", sorted(_CALLER_PATH_CASES))
def test_a_caller_path_that_cannot_be_used_is_a_typed_outcome_with_no_host_error(box, case) -> None:
    args, lock, want, line = _CALLER_PATH_CASES[case]
    a_file = box["dir"] / "a-file"
    a_file.write_text("x", encoding="ascii")
    if lock:
        lock = lock.replace("{file}", str(a_file)).replace("{dir}", str(box["dir"]))
    done = _heavy(box, "run", [*args, "-DeadlineMinutes", "0", "-Command", _marker_command(box)], lock=lock,
                  extra={"HEAVY_SLOT_HELD": f"anc-1:{os.getpid()}"})
    out = done.stdout + done.stderr
    assert done.returncode == want, out
    # The fail-open warning is a log line (stderr); every refusal is a typed line (stdout).
    assert line in (done.stderr if line.startswith("HEAVY_SLOT_WARN") else done.stdout), out
    assert not _host_error_lines(done.stderr), out
    assert box["marker"].exists() == (want == 0), out


@pytest.mark.parametrize("leaf", ["heavy-slot", "HEAVY-SLOT"])
def test_a_lock_file_named_like_the_lease_dir_still_builds(box, leaf) -> None:
    # r9 adversary 353c9a42-A1: a lock file named heavy-slot was the lease directory itself, which the build-slot acquire read as
    # an unreadable lock, always busy (BUILD_SLOT_BUSY, exit 3, nothing built). The lease directory now takes another name.
    lock = box["dir"] / leaf
    done = _heavy(box, "run", ["-DeadlineMinutes", "0", "-Command", _marker_command(box)], lock=lock)
    out = done.stdout + done.stderr
    assert done.returncode == 0, out
    assert box["marker"].exists(), out
    assert not lock.exists(), "the build slot is released after the build"
    assert _stub_calls(box) and _stub_calls(box)[0]["childEnd"], out


def test_a_lease_dir_that_denies_new_files_fails_open_within_the_bound_under_an_ancestor_slot(box) -> None:
    # r9 adversary 353c9a42-A2: the lease directory exists but denies creating files, so cmd could not open its log and wrote
    # that diagnostic to the stderr it inherited: with a full undrained stderr under an ancestor's slot the wrapper blocked and
    # the guard waited out the hung-tool bound. The guard now makes the log itself first (fail open, nothing launched), and
    # cmd's own streams never are the guard's.
    lease_dir = box["dir"] / "heavy-slot"
    lease_dir.mkdir()
    user = f"{os.environ.get('USERDOMAIN', '')}\\{os.environ['USERNAME']}".lstrip("\\")
    subprocess.run(["icacls", str(lease_dir), "/deny", f"{user}:(WD)"], check=True, capture_output=True)
    pipe = _full_pipe()
    guard = None
    try:
        guard = _heavy_popen(box, ["-HeavySlotWaitMinutes", "0", "-Command", _marker_command(box)],
                             env_extra={"HEAVY_SLOT_HELD": f"anc-1:{os.getpid()}"}, stderr=pipe[1])
        try:
            code = guard.wait(timeout=30)
        except subprocess.TimeoutExpired:
            code = None
        err = _release_pipe(pipe, guard)
        # The same input with a drained stderr: the guard's own lines behind the full pipe above may be dropped.
        drained = _heavy(box, "run", ["-HeavySlotWaitMinutes", "0", "-Command", _marker_command(box)])
    finally:
        if guard is not None and guard.returncode is None:
            _release_pipe(pipe, guard)
        subprocess.run(["icacls", str(lease_dir), "/remove:d", user], check=False, capture_output=True)
    assert code == 0, f"the guard did not end within the bound behind an undrained stderr (code={code}): {err[-2000:]}"
    assert box["marker"].exists()
    assert drained.returncode == 0 and "lease-log-failed" in drained.stderr, drained.stdout + drained.stderr
    assert not _host_error_lines(err.replace("#", "")), err[-2000:]
    assert not _stub_calls(box), "nothing is launched when the guard cannot make its log"


def test_caller_parameter_defaults_never_make_a_guard_cmdlet_write_an_error_record(box) -> None:
    # r9 adversary 46f83a19-A1: a caller's $PSDefaultParameterValues 'Get-Content:ErrorAction'='Continue' outranked the memory
    # probe's Stop scope, so a missing probe file wrote an error record the host renders past the bounded writer. The guard's
    # own cmdlets now run with no caller defaults; the action still gets them back.
    done = _ps(["-Command",
                f". '{GUARD}' -Library\n$ErrorActionPreference = 'Continue'\n"
                "$PSDefaultParameterValues = @{ 'Get-Content:ErrorAction' = 'Continue'; 'Get-Item:ErrorAction' = 'Continue' }\n"
                f"$o = @{{ HeavySlotCmd = '{NO_HEAVY_SLOT}'; MemoryProbeFile = '{box['dir'] / 'no-such-memory.json'}'; "
                f"ProcessTableFile = '{box['dir'] / 'no-such-table.json'}'; LockPath = '{box['lock']}'; "
                f"MutexName = 'Local\\MLV-R9-DEFAULTS-{os.getpid()}'; ExemptLogPath = '{box['exempt_log']}' }}\n"
                "$b = @(Invoke-BuildGuard -Label t -ExemptReason 'r9 test' -Options $o -Action { param($Jobs) 'built'; "
                "'defaults=' + $PSDefaultParameterValues['Get-Content:ErrorAction'] } 2>&1)\n"
                "Write-Output (\"guard errors={0} built={1}\" -f @($b | Where-Object { $_ -is [System.Management.Automation.ErrorRecord] }).Count, "
                "(@($b | Where-Object { $_ -eq 'built' }).Count))\n"
                "Write-Output (@($b | Where-Object { \"$_\" -like 'defaults=*' }) -join ',')\n"])
    out = done.stdout + done.stderr
    assert "guard errors=0 built=1" in done.stdout, out
    assert "defaults=Continue" in done.stdout, "the action runs with the caller's own parameter defaults"


def test_verbose_on_the_command_line_writes_no_unbounded_records(box) -> None:
    # r9 adversary 46f83a19-A2: -Verbose reached Get-CimInstance (the real memory probe and process census), whose verbose
    # records the host renders synchronously, past the bounded writers, while a slot is held. The guard silences its own
    # cmdlets' informational streams.
    done = _ps(["-File", str(GUARD), "-Verbose", "-LockPath", str(box["lock"]), "-ExemptLogPath", str(box["exempt_log"]),
                "-ExemptReason", "r9 verbose test", "-DeadlineMinutes", "0", "-Command", _marker_command(box)])
    out = done.stdout + done.stderr
    assert done.returncode == 0, out
    assert box["marker"].exists(), out
    assert "VERBOSE:" not in out, out


def test_a_caller_whatif_preference_never_suppresses_the_release(box) -> None:
    # r10 adversary a2bdda36-A1: an inherited $WhatIfPreference=$true turned the stop file's Set-Content into a no-op that
    # returns, so the release skipped its fallback and the holder kept the slot after the guard returned (siblings: every
    # guard cmdlet that writes or removes). The guard runs its own cmdlets with WhatIf off and no confirm prompt; the action
    # gets the caller's preferences back.
    done = _library_driver(
        box,
        "$WhatIfPreference = $true\n"
        "Invoke-BuildGuard -Label 'build' -Options $opts -Action { param($Jobs) Write-Output \"built=$Jobs whatif=$WhatIfPreference\" }\n",
        str(box["lock"]),
        host_tail=(
            "$d = (Get-Date).AddSeconds(20)\n"
            f"while (-not (Test-Path -LiteralPath '{box['dir'] / 'stub.log'}') -and (Get-Date) -lt $d) {{ Start-Sleep -Milliseconds 200 }}\n"
            f"Write-Output \"released=$(Test-Path -LiteralPath '{box['dir'] / 'stub.log'}')\"\n"
        ),
    )
    out = done.stdout + done.stderr
    assert "built=4 whatif=True" in done.stdout, out
    assert "released=True" in done.stdout, out
    assert "did not end within 60 s of release" not in out, out
    assert "What if:" not in out, out
    assert _stub_calls(box)[0]["childEnd"]


def test_restoring_caller_defaults_adds_nothing_to_the_action_output(box) -> None:
    # r10 adversary a2bdda36-A2: with the caller's 'Set-Variable:PassThru'=$true restored, the guard's own Set-Variable calls
    # that hand the action the caller's preferences each wrote a PSVariable into the action's output (one action string
    # became five objects). The action still sees the caller's defaults.
    done = _library_driver(
        box,
        "$PSDefaultParameterValues = @{ 'Set-Variable:PassThru' = $true }\n"
        "$out = @(Invoke-BuildGuard -NoSlot -Label 'build' -Options $opts -Action { param($Jobs)\n"
        "    \"ACTION jobs=$Jobs pt=$($PSDefaultParameterValues['Set-Variable:PassThru'])\" })\n"
        "Write-Output (\"count={0} types={1} first={2}\" -f $out.Count, (($out | ForEach-Object { $_.GetType().Name }) -join ','), $out[0])\n",
        str(box["lock"]),
    )
    assert "count=1 types=String first=ACTION jobs=4 pt=True" in done.stdout, done.stdout + done.stderr


# r11 (sol r10 B1): an AllScope variable is one variable in every scope, so the action's restore of the caller's preference or
# defaults was also the value every release after the action read: the stop file's Set-Content and the lock and lease-file
# deletes became successful WhatIf no-ops (StopSent=True, no stop on disk) and the holder kept the machine slot. The ordinary
# preference is the control. Each variant is the caller's own value, so the action sees it and the caller has it back after.
@pytest.mark.parametrize("setup, action_sees, after", [
    ("$WhatIfPreference = $true", "whatif=True", "whatif=True"),
    ("Set-Variable -Name WhatIfPreference -Option AllScope -Value $true", "whatif=True", "whatif=True"),
    ("Set-Variable -Name PSDefaultParameterValues -Option AllScope -Value @{ 'Set-Content:WhatIf' = $true }",
     "defaults=Set-Content:WhatIf", "defaults=Set-Content:WhatIf"),
    ("Set-Variable -Name PSDefaultParameterValues -Option AllScope -Value @{ '*:WhatIf' = $true }",
     "defaults=*:WhatIf", "defaults=*:WhatIf"),
    ("Set-Variable -Name ConfirmPreference -Option AllScope -Value 'Low'", "confirm=Low", "confirm=Low"),
], ids=["ordinary-whatif", "allscope-whatif", "allscope-default-set-content", "allscope-default-all-whatif", "allscope-confirm"])
def test_an_allscope_caller_preference_never_suppresses_the_release(box, setup, action_sees, after) -> None:
    show = ("whatif=$WhatIfPreference confirm=$ConfirmPreference "
            "defaults=$(@($PSDefaultParameterValues.Keys) -join ',')")
    done = _library_driver(
        box,
        setup + "\n"
        f"$r = Invoke-BuildGuard -Label 'build' -Options $opts -Action {{ param($Jobs) Write-Output \"built=$Jobs {show}\" }}\n"
        "Write-Output $r\n"
        f"Write-Output \"after {show}\"\n",
        str(box["lock"]),
        host_tail=(
            "$d = (Get-Date).AddSeconds(20)\n"
            f"while (-not (Test-Path -LiteralPath '{box['dir'] / 'stub.log'}') -and (Get-Date) -lt $d) {{ Start-Sleep -Milliseconds 200 }}\n"
            f"Write-Output \"released=$(Test-Path -LiteralPath '{box['dir'] / 'stub.log'}')\"\n"
        ),
    )
    out = done.stdout + done.stderr
    built = next((line for line in done.stdout.splitlines() if line.startswith("built=4 ")), "")
    assert built and action_sees in built, out
    after_line = next((line for line in done.stdout.splitlines() if line.startswith("after ")), "")
    assert after in after_line, f"the caller's own value is back after the guard: {after_line!r}\n{out}"
    assert "released=True" in done.stdout, out
    assert "did not end within 60 s of release" not in out, out
    assert "stop file not written" not in out, out
    assert "What if:" not in out, out
    assert not box["slot1"].exists() and not box["lock"].exists(), "the build slot's lock is deleted on release"
    assert list((box["dir"] / "heavy-slot").iterdir()) == [], "every lease file is deleted on release"
    assert _stub_calls(box)[0]["childEnd"]


# r11 adversary 08736d55-A1: the guard's values were set before the try whose finally gives the caller's back, so a throw in
# between (strict mode reading -Options $null) left an AllScope caller value overwritten. The throw still reaches the caller.
@pytest.mark.parametrize("setup, after", [
    ("Set-Variable -Name WhatIfPreference -Option AllScope -Value $true", "whatif=True"),
    ("Set-Variable -Name PSDefaultParameterValues -Option AllScope -Value @{ 'Set-Content:WhatIf' = $true }",
     "defaults=Set-Content:WhatIf"),
], ids=["allscope-whatif", "allscope-defaults"])
def test_a_throw_before_the_slots_gives_an_allscope_caller_value_back(box, setup, after) -> None:
    done = _library_driver(
        box,
        "Set-StrictMode -Version Latest\n" + setup + "\n"
        "try { Invoke-BuildGuard -NoSlot -Label 'build' -Options $null -Action { 'ACTION' } } "
        "catch { Write-Output \"caught=$($_.FullyQualifiedErrorId)\" }\n"
        "Write-Output \"after whatif=$WhatIfPreference defaults=$(@($PSDefaultParameterValues.Keys) -join ',')\"\n",
        str(box["lock"]),
    )
    out = done.stdout + done.stderr
    assert "caught=" in done.stdout, out
    assert "ACTION" not in done.stdout, out
    after_line = next((line for line in done.stdout.splitlines() if line.startswith("after ")), "")
    assert after in after_line, f"the caller's own value is back after the throw: {after_line!r}\n{out}"


# r11 adversary 08736d55-A2: an action that makes an AllScope preference ReadOnly made the guard's own values throw when they
# were set again after the action, before the build-slot release and before the heavy-slot release: neither ran. A value that
# cannot be written is now skipped, and a ReadOnly WhatIf left at $true cannot stop a release either (every release write
# passes -WhatIf:$false itself).
@pytest.mark.parametrize("locked", ["$false", "$true"], ids=["readonly-false", "readonly-true"])
def test_an_action_that_locks_an_allscope_preference_never_skips_a_release(box, locked) -> None:
    done = _library_driver(
        box,
        "$ErrorActionPreference = 'Stop'\n"
        "Set-Variable -Name WhatIfPreference -Option AllScope -Value $false\n"
        "try { $r = Invoke-BuildGuard -Label 'build' -Options $opts -Action { param($Jobs)\n"
        f"    Set-Variable -Name WhatIfPreference -Option AllScope,ReadOnly -Value {locked} -Force; Write-Output \"built=$Jobs\" }}\n"
        "    Write-Output $r } catch { Write-Output \"caught=$($_.FullyQualifiedErrorId)\" }\n",
        str(box["lock"]),
        host_tail=(
            "$d = (Get-Date).AddSeconds(20)\n"
            f"while (-not (Test-Path -LiteralPath '{box['dir'] / 'stub.log'}') -and (Get-Date) -lt $d) {{ Start-Sleep -Milliseconds 200 }}\n"
            f"Write-Output \"released=$(Test-Path -LiteralPath '{box['dir'] / 'stub.log'}')\"\n"
        ),
    )
    out = done.stdout + done.stderr
    assert "built=4" in done.stdout, out
    assert "caught=" not in done.stdout, out
    assert "released=True" in done.stdout, out
    assert "did not end within 60 s of release" not in out, out
    assert "What if:" not in out, out
    assert not box["slot1"].exists() and not box["lock"].exists(), "the build slot's lock is deleted on release"
    assert list((box["dir"] / "heavy-slot").iterdir()) == [], "every lease file is deleted on release"
    assert _stub_calls(box)[0]["childEnd"]


# r11 adversary 6b8295aa-A1: caller defaults locked ReadOnly before the call ('Get-Content:ErrorAction'='Continue') survived
# the guard's own values, so a missing memory probe wrote a host error record. The guard now refuses before anything is taken.
def test_a_read_only_caller_default_is_a_throw_before_anything_is_taken(box) -> None:
    done = _library_driver(
        box,
        "Set-Variable -Name PSDefaultParameterValues -Option AllScope,ReadOnly -Force "
        "-Value @{ 'Get-Content:ErrorAction' = 'Continue' }\n"
        f"$opts.MemoryProbeFile = '{box['dir'] / 'no-such-memory.json'}'; $opts.DeadlineMinutes = 0\n"
        "try { Invoke-BuildGuard -NoSlot -Label 'build' -Options $opts -Action { 'ACTION' } } "
        "catch { Write-Output \"caught=$($_.Exception.Message)\" }\n",
        str(box["lock"]),
    )
    out = done.stdout + done.stderr
    assert "caught=build-guard: a caller preference or $PSDefaultParameterValues is read-only" in done.stdout, out
    assert "ACTION" not in done.stdout and "BUILD_MEM_REFUSED" not in done.stdout, out
    assert not _host_error_lines(done.stderr), out


# r11 adversary 6b8295aa-A2 and A3: the guard's helpers set $ErrorActionPreference to Stop. For an AllScope one that was the
# caller's own variable: the action ran under Stop and the caller kept it (A3); and one the action locked ReadOnly made the
# build-slot release throw before it deleted the lock (A2).
def test_an_allscope_error_action_preference_reaches_the_action_and_comes_back(box) -> None:
    done = _library_driver(
        box,
        "Set-Variable -Name ErrorActionPreference -Option AllScope -Value 'Continue'\n"
        f"$opts.MemoryProbeFile = '{box['dir'] / 'no-such-memory.json'}'; $opts.ProcessTableFile = '{box['dir'] / 'no-such-table.json'}'\n"
        "$opts.MinFreePhysGB = 0; $opts.MinFreeCommitGB = 0\n"
        "$r = Invoke-BuildGuard -NoSlot -Label 'build' -Options $opts -Action { 'ACTION_PREF=' + $ErrorActionPreference; "
        "Write-Error 'recoverable action error'; 'ACTION_TAIL' }\n"
        "Write-Output $r\nWrite-Output \"CALLER_AFTER=$ErrorActionPreference\"\n",
        str(box["lock"]),
    )
    out = done.stdout + done.stderr
    assert "ACTION_PREF=Continue" in done.stdout, out
    assert "ACTION_TAIL" in done.stdout, out
    assert "CALLER_AFTER=Continue" in done.stdout, out


def test_an_action_that_locks_error_action_preference_never_skips_the_build_slot_release(box) -> None:
    done = _library_driver(
        box,
        "Set-Variable -Name ErrorActionPreference -Option AllScope -Value 'Stop'\n"
        "try { $r = Invoke-BuildGuard -Label 'build' -Options $opts -Action { param($Jobs)\n"
        "    Set-Variable -Name ErrorActionPreference -Option AllScope,ReadOnly -Value Stop -Force; Write-Output \"built=$Jobs\" }\n"
        "    Write-Output $r } catch { Write-Output \"caught=$($_.FullyQualifiedErrorId)\" }\n",
        str(box["lock"]),
        host_tail=(
            "$d = (Get-Date).AddSeconds(20)\n"
            f"while (-not (Test-Path -LiteralPath '{box['dir'] / 'stub.log'}') -and (Get-Date) -lt $d) {{ Start-Sleep -Milliseconds 200 }}\n"
            f"Write-Output \"released=$(Test-Path -LiteralPath '{box['dir'] / 'stub.log'}')\"\n"
        ),
    )
    out = done.stdout + done.stderr
    assert "built=4" in done.stdout, out
    assert "caught=" not in done.stdout, out
    assert "released=True" in done.stdout, out
    assert not box["slot1"].exists() and not box["lock"].exists(), "the build slot's lock is deleted on release"
    assert list((box["dir"] / "heavy-slot").iterdir()) == [], "every lease file is deleted on release"


# r13 (sol r12 B2, adversary fd39a45c-A1): an action that locks the restored AllScope defaults ReadOnly left them on for every
# release cmdlet: 'Set-Content:PassThru' wrote 'stop' into the action's output and 'Remove-Item:Exclude'='*' kept the lock and
# lease files. The release now switches the defaults off through the dictionary's own 'Disabled' key, and gives that key back.
@pytest.mark.parametrize("lock_it", [True, False], ids=["action-locks-defaults", "control-unlocked"])
def test_an_action_that_locks_allscope_defaults_never_changes_the_release(box, lock_it) -> None:
    lock = "Set-Variable PSDefaultParameterValues -Option AllScope,ReadOnly -Value $PSDefaultParameterValues -Force; " if lock_it else ""
    done = _library_driver(
        box,
        "Set-Variable -Name PSDefaultParameterValues -Option AllScope "
        "-Value @{ 'Remove-Item:Exclude' = '*'; 'Set-Content:PassThru' = $true }\n"
        "try { $r = @(Invoke-BuildGuard -Label 'build' -Options $opts -Action { param($Jobs)\n"
        f"    {lock}'ACTION' }})\n"
        "    Write-Output (\"count={0} values={1}\" -f $r.Count, ($r -join ',')) } catch { Write-Output \"caught=$($_.FullyQualifiedErrorId)\" }\n"
        "Write-Output \"after defaults=$(@($PSDefaultParameterValues.Keys | Sort-Object) -join ',')\"\n",
        str(box["lock"]),
        host_tail=(
            "$d = (Get-Date).AddSeconds(20)\n"
            f"while (-not (Test-Path -LiteralPath '{box['dir'] / 'stub.log'}') -and (Get-Date) -lt $d) {{ Start-Sleep -Milliseconds 200 }}\n"
            f"Write-Output \"released=$(Test-Path -LiteralPath '{box['dir'] / 'stub.log'}')\"\n"
        ),
    )
    out = done.stdout + done.stderr
    assert "caught=" not in done.stdout, out
    assert "count=1 values=ACTION" in done.stdout, f"the action's output is exactly the action's\n{out}"
    assert "after defaults=Remove-Item:Exclude,Set-Content:PassThru" in done.stdout, f"the caller's defaults come back unchanged\n{out}"
    assert "released=True" in done.stdout, out
    assert "did not end within 60 s of release" not in out, out
    assert not box["slot1"].exists() and not box["lock"].exists(), "the build slot's lock is deleted on release"
    assert list((box["dir"] / "heavy-slot").iterdir()) == [], "every lease file is deleted on release"


# r13 adversary 16ea1ebb-A1: the action puts its own defaults in a READ-ONLY dictionary (OrderedDictionary.AsReadOnly()), so
# neither the re-pin nor the 'Disabled' switch can change them. The release writes and deletes are .NET calls, so the
# defaults cannot reach them: the action's output stays the action's and the lock and lease files still go.
def test_an_action_that_installs_read_only_defaults_never_changes_the_release(box) -> None:
    done = _library_driver(
        box,
        "Set-Variable -Name PSDefaultParameterValues -Option AllScope -Value @{}\n"
        "try { $r = @(Invoke-BuildGuard -Label 'build' -Options $opts -Action { param($Jobs)\n"
        "    $ro = ([ordered]@{ 'Remove-Item:Exclude' = '*'; 'Set-Content:PassThru' = $true }).AsReadOnly()\n"
        "    Set-Variable PSDefaultParameterValues -Option AllScope,ReadOnly -Value $ro -Force; 'ACTION' })\n"
        "    Write-Output (\"count={0} values={1}\" -f $r.Count, ($r -join ',')) } catch { Write-Output \"caught=$($_.FullyQualifiedErrorId)\" }\n",
        str(box["lock"]),
        host_tail=(
            "$d = (Get-Date).AddSeconds(20)\n"
            f"while (-not (Test-Path -LiteralPath '{box['dir'] / 'stub.log'}') -and (Get-Date) -lt $d) {{ Start-Sleep -Milliseconds 200 }}\n"
            f"Write-Output \"released=$(Test-Path -LiteralPath '{box['dir'] / 'stub.log'}')\"\n"
        ),
    )
    out = done.stdout + done.stderr
    assert "caught=" not in done.stdout, out
    assert "count=1 values=ACTION" in done.stdout, f"the action's output is exactly the action's\n{out}"
    assert "released=True" in done.stdout, out
    assert "did not end within 60 s of release" not in out, out
    assert not box["slot1"].exists() and not box["lock"].exists(), "the build slot's lock is deleted on release"
    assert list((box["dir"] / "heavy-slot").iterdir()) == [], "every lease file is deleted on release"


# r13 adversary 92fc4bb2-A1 (and advisory A2): read-only defaults an action installs reached the release's READS too.
# 'Get-Variable:ValueOnly' made the stop fallback save $null for the caller's $LASTEXITCODE (exit 0 instead of 7; a throw before
# taskkill under strict mode), and 'Get-Content:Tail'=1 made the lock read throw, so the build slot's lock stayed. Those reads
# are now session-state and .NET calls.
@pytest.mark.parametrize("strict", [False, True], ids=["non-strict", "strict"])
def test_read_only_get_variable_defaults_never_lose_the_callers_exit_code(box, strict) -> None:
    done = _library_driver(
        box,
        ("Set-StrictMode -Version Latest\n" if strict else "") +
        "Set-Variable -Name PSDefaultParameterValues -Option AllScope -Value @{}\n"
        "try { $r = Invoke-BuildGuard -Label 'build' -Options $opts -Action { param($Jobs)\n"
        "    New-Item -ItemType Directory -Path $heavy.Stop | Out-Null; $global:LASTEXITCODE = 7\n"
        "    $ro = ([ordered]@{ 'Get-Variable:ValueOnly' = $true }).AsReadOnly()\n"
        "    Set-Variable PSDefaultParameterValues -Option AllScope,ReadOnly -Value $ro -Force; 'ACTION' }\n"
        "    Write-Output \"returned=$r code=$global:LASTEXITCODE\" } catch { Write-Output \"caught=$($_.Exception.Message)\" }\n",
        str(box["lock"]),
    )
    out = done.stdout + done.stderr
    assert "caught=" not in done.stdout, out
    assert "returned=ACTION code=7" in done.stdout, out
    assert "stop file not written" in done.stderr, out
    assert not box["slot1"].exists() and not box["lock"].exists(), "the build slot's lock is deleted on release"


@pytest.mark.parametrize("strict", [False, True], ids=["non-strict", "strict"])
def test_the_stop_fallback_reads_lastexitcode_past_read_only_get_variable_defaults(box, strict) -> None:
    # The same input on the stop fallback itself: the defaults are live when it runs, the stop file cannot be written.
    stop = box["dir"] / "x.stop"
    stop.mkdir()
    done = _ps(["-Command",
                f". '{GUARD}' -Library\n" + ("Set-StrictMode -Version Latest\n" if strict else "") +
                "$global:LASTEXITCODE = 7\n"
                "$ro = ([ordered]@{ 'Get-Variable:ValueOnly' = $true }).AsReadOnly()\n"
                "Set-Variable PSDefaultParameterValues -Option AllScope,ReadOnly -Value $ro -Force\n"
                "$p = [pscustomobject]@{ Id = 2147483646; HasExited = $false }\n"
                f"$lease = @{{ Label = 'mlv:t:build'; Stop = '{stop}'; Process = $p; Holder = $null }}\n"
                "try { Send-HeavySlotStop $lease; Write-Output \"returned code=$global:LASTEXITCODE\" }\n"
                "catch { Write-Output \"threw=$($_.Exception.GetType().Name): $($_.Exception.Message)\" }\n"])
    out = done.stdout + done.stderr
    assert "threw=" not in done.stdout, out
    assert "returned code=7" in done.stdout, out
    assert "stop file not written" in done.stderr, out


def test_read_only_get_content_defaults_never_keep_the_build_slot_lock(box) -> None:
    done = _library_driver(
        box,
        "Set-Variable -Name PSDefaultParameterValues -Option AllScope -Value @{}\n"
        "try { $r = Invoke-BuildGuard -Label 'build' -Options $opts -Action { param($Jobs)\n"
        "    $ro = ([ordered]@{ 'Get-Content:Tail' = 1 }).AsReadOnly()\n"
        "    Set-Variable PSDefaultParameterValues -Option AllScope,ReadOnly -Value $ro -Force; 'ACTION' }\n"
        "    Write-Output \"returned=$r\" } catch { Write-Output \"caught=$($_.Exception.Message)\" }\n",
        str(box["lock"]),
        host_tail=(
            "$d = (Get-Date).AddSeconds(20)\n"
            f"while (-not (Test-Path -LiteralPath '{box['dir'] / 'stub.log'}') -and (Get-Date) -lt $d) {{ Start-Sleep -Milliseconds 200 }}\n"
            f"Write-Output \"released=$(Test-Path -LiteralPath '{box['dir'] / 'stub.log'}')\"\n"
        ),
    )
    out = done.stdout + done.stderr
    assert "caught=" not in done.stdout, out
    assert "returned=ACTION" in done.stdout, out
    assert "build slot not released" not in out, out
    assert "released=True" in done.stdout, out
    assert not box["slot1"].exists() and not box["lock"].exists(), "the build slot's lock is deleted on release"
    assert list((box["dir"] / "heavy-slot").iterdir()) == [], "every lease file is deleted on release"


# r13 (sol r12 B3, adversary fd39a45c-A7): the stop file cannot be written and the action locked the global $LASTEXITCODE
# ReadOnly at 7, so the taskkill fallback's restore threw outside its catch, past the warning-only release, and the
# verified-holder fallback never ran. The restore is now a warning; the holder is still ended and the 7 is kept.
def test_a_locked_lastexitcode_never_skips_the_holder_fallback(box) -> None:
    stop = box["dir"] / "x.stop"
    stop.mkdir()
    holder = subprocess.Popen([PWSH, "-NoLogo", "-NoProfile", "-Command", "Start-Sleep -Seconds 120"])
    try:
        done = _ps(["-Command",
                    f". '{GUARD}' -Library\n"
                    f"$h = Get-Process -Id {holder.pid}\n"
                    "$p = [pscustomobject]@{ Id = 2147483646; HasExited = $false }\n"
                    f"$lease = @{{ Label = 'mlv:t:build'; Stop = '{stop}'; Process = $p; Holder = @{{ Pid = $h.Id; Ticks = $h.StartTime.ToUniversalTime().Ticks }} }}\n"
                    "Set-Variable -Name LASTEXITCODE -Scope Global -Option ReadOnly -Value 7 -Force\n"
                    "try { Send-HeavySlotStop $lease; Write-Output \"returned code=$global:LASTEXITCODE\" }\n"
                    "catch { Write-Output \"threw=$($_.Exception.GetType().Name): $($_.Exception.Message)\" }\n"])
        out = done.stdout + done.stderr
        assert "threw=" not in done.stdout, out
        assert "returned code=7" in done.stdout, out
        assert "stop file not written" in done.stderr, out
        assert "$LASTEXITCODE not restored after taskkill" in done.stderr, out
        holder.wait(timeout=20)
    finally:
        if holder.poll() is None:
            holder.kill()


def test_a_locked_lastexitcode_in_a_library_action_keeps_the_release_warning_only(box) -> None:
    # The same input end to end (sol's repro): the release stays warning-only and the action's own 7 is what the caller sees.
    done = _library_driver(
        box,
        "try { $r = Invoke-BuildGuard -Label 'build' -Options $opts -Action { param($Jobs)\n"
        "    New-Item -ItemType Directory -Path $heavy.Stop | Out-Null\n"
        "    Set-Variable -Name LASTEXITCODE -Scope Global -Option ReadOnly -Value 7 -Force; 'ACTION' }\n"
        "    Write-Output \"returned=$r code=$global:LASTEXITCODE\" } catch { Write-Output \"caught=$($_.Exception.Message)\" }\n",
        str(box["lock"]),
    )
    out = done.stdout + done.stderr
    assert "caught=" not in done.stdout, out
    assert "returned=ACTION code=7" in done.stdout, out
    assert "stop file not written" in done.stderr, out
    assert not box["slot1"].exists() and not box["lock"].exists(), "the build slot's lock is deleted on release"


# r11 (sol r10 B2): the admission wait slept a whole -PollSeconds while it held the machine heavy slot, so PollSeconds=3600 with
# DeadlineMinutes=0.01 asked for a one-hour sleep past a 0.6 s deadline. Every sleep is now at most what is left of the
# deadline, on the memory wait and the local-slot-busy path alike, and the expired deadline gives the slot back and refuses.
# Start-Sleep is shadowed: each request of the admission wait (the caller whose $deadline is set; heavy-slot's own ready-file
# poll has none) is recorded beside the time left, and the shadow sleeps at most 50 ms of any request.
_RECORD_SLEEPS = (
    "function Start-Sleep { param([int]$Milliseconds, [double]$Seconds)\n"
    "    if ($deadline -is [DateTime]) {\n"
    "        $left = [int][math]::Ceiling(($deadline - [DateTime]::UtcNow).TotalMilliseconds)\n"
    "        [IO.File]::AppendAllText($SleepLog, ('{0} {1}' -f $Milliseconds, $left) + [Environment]::NewLine) }\n"
    "    [Threading.Thread]::Sleep([math]::Max(0, [math]::Min($Milliseconds, 50))) }\n"
)


def _recorded_sleeps(path: Path) -> list:
    return [tuple(int(v) for v in line.split()) for line in path.read_text(encoding="ascii").splitlines()] if path.exists() else []


@pytest.mark.parametrize("path", ["memory-wait", "local-slot-busy"])
def test_a_poll_longer_than_the_deadline_is_clamped_and_the_slot_goes_back(box, path) -> None:
    sleeps = box["dir"] / "sleeps.txt"
    zero = _write_json(box["dir"] / "memory-zero.json", [{"freePhysGB": 0, "freeCommitGB": 0}])
    setup = f"$SleepLog = '{sleeps}'\n" + _RECORD_SLEEPS + "$opts.PollSeconds = 3600; $opts.DeadlineMinutes = 0.01\n"
    if path == "memory-wait":
        setup += f"$opts.MemoryProbeFile = '{zero}'\n"
        refusal = "BUILD_MEM_REFUSED label=build freePhysGB=0 freeCommitGB=0"
    else:
        setup += "function Invoke-BuildSlotAcquire([hashtable]$Options, [string]$Label) { @{ Acquired = $false; Held = 'pid=1 label=peer' } }\n"
        refusal = "BUILD_SLOT_BUSY label=build heldBy=[pid=1 label=peer]"
    started = time.monotonic()
    done = _library_driver(
        box,
        setup + f"Invoke-BuildGuard -Label 'build' -Options $opts -Action {{ param($Jobs) Set-Content -LiteralPath '{box['marker']}' -Value ran }}\n",
        str(box["lock"]),
    )
    out = done.stdout + done.stderr
    recorded = _recorded_sleeps(sleeps)
    assert recorded, out
    # The shadow reads the time left a little after the guard did (the call itself, cold on its first run), so a request may
    # pass the shadow's figure by that lag, never by more: 100 ms against the 3,600,000 ms the unclamped wait asked for.
    assert all(ms <= max(0, left) + 100 for ms, left in recorded), f"a sleep outlived the deadline: {recorded[:5]}"
    assert max(ms for ms, _ in recorded) <= 600, recorded[:5]
    assert done.returncode == 3, out
    assert refusal in done.stdout, out
    assert "heavy-slot: released label=" in done.stderr, out
    assert "HEAVY_SLOT_LOST_DURING_ACTION" not in out, "no action ran, and the holder lived until the release"
    assert not box["marker"].exists(), "nothing is built after a refusal"
    assert _stub_calls(box)[0]["childEnd"], "the machine slot went back"
    assert list((box["dir"] / "heavy-slot").iterdir()) == []
    assert time.monotonic() - started < 60, out


def test_sols_poll_override_repro_in_command_mode_refuses_within_the_deadline(box) -> None:
    # Sol r10 B2, its literal input, unshadowed: PollSeconds=3600, DeadlineMinutes=0.01, memory 0/0, Command 'exit 0'. Before
    # the clamp this slept an hour with the machine slot held (the test's 120 s subprocess bound fired first).
    started = time.monotonic()
    done = _heavy(box, "run", ["-PollSeconds", "3600", "-DeadlineMinutes", "0.01", "-Command", "exit 0"],
                  memory=[{"freePhysGB": 0, "freeCommitGB": 0}])
    elapsed = time.monotonic() - started
    out = done.stdout + done.stderr
    assert done.returncode == 3, out
    assert "BUILD_MEM_REFUSED label=build freePhysGB=0 freeCommitGB=0" in done.stdout, out
    assert "heavy-slot: released label=" in done.stderr, out
    assert _stub_calls(box)[0]["childEnd"]
    assert elapsed < 60, f"the refusal took {elapsed:.1f} s"


# r12 (sol r11 B2): the clamped sleep woke at the deadline, but a look that passed after it still admitted: a successful
# acquisition broke out of the wait before the deadline check, so the action started after expiry (sol: 72.87 ms past with
# memory that recovered, 14.89 ms with a busy-then-free build slot, and after an 800 ms acquisition). A positive deadline is
# checked once more after every acquisition, before the action: past it, the build slot and the machine slot go back and the
# guard refuses. Every acquisition wait is clamped to what is left (the slot mutex asked for 15 s against a 600 ms budget).
_LATE = "BUILD_SLOT_BUSY label=build heldBy=[deadline-expired-before-admission]"


def _assert_refused_after_the_deadline(box: dict, done: subprocess.CompletedProcess, slots: bool = True) -> None:
    out = done.stdout + done.stderr
    assert done.returncode == 3, out
    assert _LATE in done.stdout, out
    assert not box["marker"].exists(), "no action starts after the admission deadline"
    assert "[build-guard] admitted label=" not in done.stderr, out
    assert not box["slot1"].exists() and not box["lock"].exists(), "the build slot taken after the deadline is given back"
    if not slots:
        assert _stub_calls(box) == [], "-NoSlot takes no machine slot"
        return
    assert "heavy-slot: released label=" in done.stderr, out
    assert _stub_calls(box)[0]["childEnd"], "the machine slot went back"
    assert list((box["dir"] / "heavy-slot").iterdir()) == []


def test_sols_r11_repro_memory_that_recovers_after_the_deadline_never_starts_the_action(box) -> None:
    # Sol r11 B2, its literal input, unshadowed: DeadlineMinutes=0.01, PollSeconds=3600, memory 0/0 then 10/20, the local
    # slot free. The clamped sleep ends at the deadline; the next sample passes and the slot is free, after expiry.
    started = time.monotonic()
    done = _heavy(box, "run", ["-PollSeconds", "3600", "-DeadlineMinutes", "0.01", "-Command", _marker_command(box)],
                  memory=[{"freePhysGB": 0, "freeCommitGB": 0}, {"freePhysGB": 10, "freeCommitGB": 20}])
    _assert_refused_after_the_deadline(box, done)
    assert time.monotonic() - started < 60


# A Start-Sleep that wakes a little after what it was asked for (a loaded host), so the next look is past the deadline.
_SLEEP_PAST = (
    "function Start-Sleep { param([int]$Milliseconds, [double]$Seconds)\n"
    "    [Threading.Thread]::Sleep([math]::Max(0, [math]::Min($Milliseconds, 5000)) + 50) }\n"
)
def _shadow_acquire(first_line: str) -> str:
    # The real acquire runs after first_line, so a slot taken late is a real lock the release must delete.
    return (
        "$script:realAcquire = ${function:Invoke-BuildSlotAcquire}; $script:acquires = 0\n"
        "function Invoke-BuildSlotAcquire { param([hashtable]$Options, [string]$Label, [int]$MutexWaitMs)\n"
        f"    $script:acquires++; {first_line}\n"
        "    & $script:realAcquire @PSBoundParameters }\n"
    )


@pytest.mark.parametrize("path", ["busy-then-free", "slow-acquisition", "no-slot-memory"])
def test_an_admission_that_succeeds_after_the_deadline_gives_both_slots_back_and_refuses(box, path) -> None:
    setup = _SLEEP_PAST + "$opts.PollSeconds = 3600; $opts.DeadlineMinutes = 0.01\n"
    call = "Invoke-BuildGuard -Label 'build' -Options $opts"
    if path == "busy-then-free":
        setup += _shadow_acquire("if ($script:acquires -eq 1) { return @{ Acquired = $false; Held = 'pid=1 label=peer' } }")
    elif path == "slow-acquisition":
        setup += _shadow_acquire("[Threading.Thread]::Sleep(800)")
    else:
        mem = _write_json(box["dir"] / "memory-late.json", [{"freePhysGB": 0, "freeCommitGB": 0}, {"freePhysGB": 10, "freeCommitGB": 20}])
        setup += f"$opts.MemoryProbeFile = '{mem}'\n"
        call += " -NoSlot"
    done = _library_driver(
        box,
        setup + call + f" -Action {{ param($Jobs) Set-Content -LiteralPath '{box['marker']}' -Value ran }}\n",
        str(box["lock"]),
    )
    _assert_refused_after_the_deadline(box, done, slots=path != "no-slot-memory")


def test_the_slot_mutex_wait_is_clamped_to_the_admission_deadline(box) -> None:
    # Sol r11 B2 sibling (G:491): the acquire helper waited WaitOne(15000) on the slot mutex with 600 ms left, so a held mutex
    # kept the machine slot 15 s past the deadline. The mutex is held here by this test process for the whole run.
    import ctypes
    import uuid
    name = f"Local\\mlv-build-guard-r12-{uuid.uuid4().hex}"
    kernel32 = ctypes.WinDLL("kernel32", use_last_error=True)
    kernel32.CreateMutexW.restype = ctypes.c_void_p
    handle = kernel32.CreateMutexW(None, True, name)
    assert handle, ctypes.get_last_error()
    try:
        done = _library_driver(
            box,
            f"$opts.PollSeconds = 3600; $opts.DeadlineMinutes = 0.01; $opts.MutexName = '{name}'\n"
            f"Invoke-BuildGuard -Label 'build' -Options $opts -Action {{ param($Jobs) Set-Content -LiteralPath '{box['marker']}' -Value ran }}\n",
            str(box["lock"]),
        )
    finally:
        kernel32.ReleaseMutex(ctypes.c_void_p(handle))
        kernel32.CloseHandle(ctypes.c_void_p(handle))
    out = done.stdout + done.stderr
    assert done.returncode == 3, out
    waited = re.search(r"BUILD_SLOT_BUSY label=build heldBy=\[acquire-mutex-busy\] waitedSec=(\d+) ", done.stdout)
    assert waited, out
    assert int(waited.group(1)) <= 2, f"the mutex wait outlived a 0.6 s deadline: {waited.group(0)}"
    assert not box["marker"].exists()
    assert _stub_calls(box)[0]["childEnd"], "the machine slot went back"


@pytest.mark.parametrize("slots", [True, False])
def test_a_census_that_ends_after_the_deadline_never_starts_the_action(box, slots) -> None:
    # r12 adversary d4a586f2-A1, its input: memory 10/20, DeadlineMinutes=0.01, a census that takes 800 ms. The deadline check
    # sat before the census, so the action ran at 898 ms against 600 ms. It is now checked at the gate, after the census.
    setup = ("$opts.PollSeconds = 3600; $opts.DeadlineMinutes = 0.01\n"
             "function Get-BuildGuardJobs { param([hashtable]$Options, [int]$SelfPid)\n"
             "    [Threading.Thread]::Sleep(800); @{ Jobs = 4; Reason = 'default'; Peers = @() } }\n")
    call = "Invoke-BuildGuard -Label 'build' -Options $opts" + ("" if slots else " -NoSlot")
    done = _library_driver(
        box,
        setup + call + f" -Action {{ param($Jobs) Set-Content -LiteralPath '{box['marker']}' -Value ran }}\n",
        str(box["lock"]),
    )
    _assert_refused_after_the_deadline(box, done, slots=slots)


def test_a_lock_path_that_is_a_directory_is_refused_and_kept(box) -> None:
    # r12 adversary d4a586f2-A2, its input: LockPath an existing empty directory two minutes old, DeadlineMinutes=0. It read as
    # an unreadable stale lock, was deleted and replaced by the lock file, and the release deleted that.
    lock_dir = box["dir"] / "existing-empty-directory"
    lock_dir.mkdir()
    old = time.time() - 120
    os.utime(lock_dir, (old, old))
    done = _heavy(box, "run", ["-DeadlineMinutes", "0", "-Command", _marker_command(box)], lock=lock_dir)
    out = done.stdout + done.stderr
    assert done.returncode == 2, out
    assert "BUILD_GUARD_PATH_REFUSED label=build option=LockPath value=" in done.stdout and "is a directory" in done.stdout, out
    assert lock_dir.is_dir() and not box["marker"].exists(), out
    assert _stub_calls(box) == [], "refused before the machine slot is taken"


def test_a_directory_made_at_the_lock_path_after_the_check_is_refused_at_acquire(box) -> None:
    # The same class at the acquire (G:514/526): a directory that appears after the path was checked is never reclaimed.
    lock_dir = box["dir"] / "late-directory"
    lock_dir.mkdir()
    old = time.time() - 120
    os.utime(lock_dir, (old, old))
    done = _ps(["-Command",
                f". '{GUARD}' -Library\n"
                f"$r = Invoke-BuildSlotAcquire -Options @{{ LockPath = '{lock_dir}'; MutexName = 'Local\\mlv-r12-dir-{os.getpid()}'; "
                "LockExpiryMinutes = 90 } -Label 'build'\n"
                "Write-Output ('acquired=' + $r.Acquired + ' refused=' + $r['Refused'])\n"])
    out = done.stdout + done.stderr
    assert "acquired=False refused=" in done.stdout and "is a directory" in done.stdout, out
    assert lock_dir.is_dir(), out


def test_the_hung_tool_bound_compares_the_exact_give_up_bound() -> None:
    # Sol r11 BUILD-GUARD-HUNG-BOUND-EXACT-TOKEN-1: the substring check above stays green on '$giveUpBROKEN'.
    text = GUARD.read_text(encoding="ascii")
    body = text[text.index("function Enter-HeavySlot"):text.index("function Exit-HeavySlot(")]
    assert re.search(r"\$waitClock\.Elapsed -ge \$giveUp(?![\w:])", body)


def test_an_allscope_error_action_preference_comes_back_on_the_build_slot_path(box) -> None:
    # Sol r11 hardening (adversary 6b8295aa-A3 had no reproduced RED): the build-slot sibling of the -NoSlot test above. A
    # helper's plain '$ErrorActionPreference = Stop' stays in its own scope even for an AllScope variable; only a dot-sourced
    # block reaches the caller's. So the falsifying input is a guard block that pins Stop without the restore: both tests go
    # RED on it and stay GREEN with the restore (r12 run dir, mutations\mutation-results.txt).
    done = _library_driver(
        box,
        "Set-Variable -Name ErrorActionPreference -Option AllScope -Value 'Continue'\n"
        "$r = Invoke-BuildGuard -Label 'build' -Options $opts -Action { param($Jobs) 'ACTION_PREF=' + $ErrorActionPreference; "
        "Write-Error 'recoverable action error'; 'ACTION_TAIL' }\n"
        "Write-Output $r\nWrite-Output \"CALLER_AFTER=$ErrorActionPreference\"\n",
        str(box["lock"]),
    )
    out = done.stdout + done.stderr
    assert "ACTION_PREF=Continue" in done.stdout, out
    assert "ACTION_TAIL" in done.stdout, out
    assert "CALLER_AFTER=Continue" in done.stdout, out
    assert not box["slot1"].exists() and not box["lock"].exists()


# r9 class guard (2ab4b1b6-A1 siblings :887 :888, which no input reaches once :868/:869 resolve): no function the guard runs
# composes or resolves a path with a cmdlet that can write an error record or throw on a missing drive or another provider.
# Paths are resolved by Resolve-BuildGuardPath only and composed with [IO.Path].
@pytest.mark.parametrize("function", ["Enter-HeavySlot", "Test-HeavySlotHeldCanonical", "Resolve-HeavySlotCmd", "Get-HeavySlotLane",
                                      "Invoke-BuildSlotAcquire", "Send-HeavySlotStop", "Invoke-BuildGuard"])
def test_guard_paths_are_composed_without_path_cmdlets(function) -> None:
    text = GUARD.read_text(encoding="utf-8")
    start = text.index(f"function {function}")
    body = text[start:text.index("\nfunction ", start + 1)]
    code = "\n".join(line.split("#", 1)[0] for line in body.splitlines())
    for cmdlet in ("Join-Path", "Split-Path", "Resolve-Path", "GetUnresolvedProviderPathFromPSPath"):
        assert cmdlet not in code, f"{function} still calls {cmdlet}"


def test_a_holder_that_cannot_be_inspected_keeps_its_stop_file(box) -> None:
    # r8 adversary f99852cb-A2: the wrapper has ended and the verified holder still runs, but its handle cannot be opened
    # (access denied). That is not proof it is gone, so the stop file is still needed and cleanup keeps it.
    stop = box["dir"] / "x.stop"
    stop.write_text("stop", encoding="ascii")
    done = _ps(["-Command",
                f". '{GUARD}' -Library\n"
                "function Get-Process { param([int]$Id, $ErrorAction)\n"
                "    $p = [pscustomobject]@{ Id = $Id }\n"
                "    $p | Add-Member -MemberType ScriptProperty -Name StartTime -Value { [DateTime]::new(638971000020000000, 'Utc') }\n"
                "    foreach ($n in 'Handle', 'HasExited') { $p | Add-Member -MemberType ScriptProperty -Name $n -Value { throw [ComponentModel.Win32Exception]::new(5) } }\n"
                "    $p }\n"
                "$w = [pscustomobject]@{ Id = 1; HasExited = $true }\n"
                f"$lease = @{{ Ready = '{box['dir'] / 'none.ready'}'; Stop = '{stop}'; ExitFile = '{box['dir'] / 'x.exit.json'}'; "
                f"Log = '{box['dir'] / 'x.log'}'; Process = $w; Holder = @{{ Pid = 8420; Ticks = 638971000020000000 }} }}\n"
                "Write-Output ('needed=' + (Test-HeavySlotStopNeeded $lease))\n"
                "Remove-HeavySlotLeaseFiles $lease\n"
                f"Write-Output ('kept=' + (Test-Path -LiteralPath '{stop}'))\n"])
    out = done.stdout + done.stderr
    assert "needed=True" in done.stdout, out
    assert "kept=True" in done.stdout, out


def test_a_pin_refusal_without_an_ancestor_slot_still_reaches_a_late_stdout_reader(box) -> None:
    # Control: no slot is held anywhere, so the typed line waits for its reader and is there once the pipe is drained.
    pipe = _full_pipe()
    guard = _heavy_popen(box, ["-Command", "exit 0"], sha="0" * 64, stdout=pipe[1])
    out = _release_pipe(pipe, guard)
    assert guard.returncode == 3, out
    assert "BUILD_HEAVY_SLOT_REFUSED label=build reason=pin-mismatch expected=" + "0" * 64 in out, out


@pytest.mark.parametrize("stream", ["stderr", "stdout"])
def test_a_closed_output_reader_still_gives_the_typed_verdict(box, stream) -> None:
    # Control: a reader that has already closed its end is a different failure (the write fails at once). The guard still
    # releases the slot and exits with its typed code.
    read_fd, write_fd = os.pipe()
    os.close(read_fd)
    if stream == "stderr":
        args, memory, code = ["-Command", "exit 0"], None, 0
    else:
        args, memory, code = ["-DeadlineMinutes", "0", "-Command", _marker_command(box)], [{"freePhysGB": 0, "freeCommitGB": 0}], 3
    try:
        guard = _heavy_popen(box, args, memory=memory, **{stream: write_fd})
    finally:
        os.close(write_fd)
    assert guard.wait(timeout=90) == code
    assert _released_within(box, 5)
    assert not box["marker"].exists() and not box["slot1"].exists() and not box["lock"].exists()


def test_a_drained_stderr_keeps_every_guard_line_in_order(box) -> None:
    # Control: with a reader, each guard line is written before the guard goes on, so the order is the order of events.
    done = _heavy(box, "run", ["-Command", "exit 0"])
    assert done.returncode == 0, done.stdout + done.stderr
    marks = ["heavy-slot: waiting label=", "HEAVY-SLOT TICKET stub-", "heavy-slot: admitted label=", "[build-guard] admitted label=build",
             "heavy-slot: released label="]
    at = [done.stderr.index(m) for m in marks]
    assert at == sorted(at), done.stderr


# r6b adversary A1/A2: the bounded stderr writer, driven in memory. A stream whose writes never complete, and an open that
# completes after a delay, stand in for an inherited stderr nobody drains (no pipe, nothing on disk).
_STDERR_SEAMS = (
    "Add-Type -TypeDefinition @'\n"
    "using System; using System.IO; using System.Threading; using System.Threading.Tasks;\n"
    "public class BuildGuardStuckStream : Stream {\n"
    "    public int Writes;\n"
    "    public override bool CanRead { get { return false; } } public override bool CanSeek { get { return false; } }\n"
    "    public override bool CanWrite { get { return true; } } public override long Length { get { return 0; } }\n"
    "    public override long Position { get { return 0; } set { } } public override void Flush() { }\n"
    "    public override int Read(byte[] b, int o, int c) { throw new NotSupportedException(); }\n"
    "    public override long Seek(long o, SeekOrigin s) { throw new NotSupportedException(); }\n"
    "    public override void SetLength(long v) { } public override void Write(byte[] b, int o, int c) { Thread.Sleep(-1); }\n"
    "    public override Task WriteAsync(byte[] b, int o, int c, CancellationToken t) {\n"
    "        Interlocked.Increment(ref Writes); return new TaskCompletionSource<object>().Task; }\n"
    "}\n"
    "public static class BuildGuardSlowOpen {\n"
    "    public static Task<Stream> After(int ms, Stream s) { return Task.Delay(ms).ContinueWith(t => s); }\n"
    "}\n"
    "'@\n"
)


def test_a_stderr_that_recovers_after_a_full_queue_gets_every_line() -> None:
    # r6b adversary A1: 256 lines queued behind a pending open, then the open completes with a writable stream. The next line
    # (here the missing-shim fail-open warning) flushes the queue and is written itself; nothing is dropped.
    done = _ps(["-Command",
                f". '{GUARD}' -Library\n"
                "$tcs = [System.Threading.Tasks.TaskCompletionSource[System.IO.Stream]]::new()\n"
                "$script:BuildGuardStderr.Open = $tcs.Task\n"
                "for ($i = 0; $i -lt 256; $i++) { Write-BuildGuardStderr ('queued-{0}' -f $i) }\n"
                "$ms = [System.IO.MemoryStream]::new()\n"
                "[void]$tcs.TrySetResult($ms)\n"
                "$lease = Enter-HeavySlot -Options @{ HeavySlotCmd = 'C:\\no-such-heavy-slot-for-review\\heavy-slot.cmd' } -Label t\n"
                "Write-Output (\"lease-null={0} dropped={1}\" -f ($null -eq $lease), $script:BuildGuardStderr.Dropped)\n"
                "Write-Output ([Text.Encoding]::ASCII.GetString($ms.ToArray()))\n"])
    out = done.stdout + done.stderr
    assert "lease-null=True dropped=0" in done.stdout, out
    lines = [ln for ln in done.stdout.splitlines() if ln.startswith(("queued-", "[build-guard]"))]
    assert lines[:256] == [f"queued-{i}" for i in range(256)], out
    assert lines[256].startswith("[build-guard] HEAVY_SLOT_WARN label=t shim=missing"), out


def test_one_stderr_line_waits_at_most_the_bound_for_open_and_write_together() -> None:
    # r6b adversary A2: the first line, the open completes after 1500 ms and the write never does. The line waits at most
    # BuildGuardLogWaitMs (2000 ms) in total, not 1500 + 2000; the next line, behind the stuck write, does not wait at all.
    done = _ps(["-Command",
                f". '{GUARD}' -Library\n" + _STDERR_SEAMS +
                "$stuck = [BuildGuardStuckStream]::new()\n"
                "function New-BuildGuardStderrOpen { return [BuildGuardSlowOpen]::After(1500, $stuck) }\n"
                "$sw = [System.Diagnostics.Stopwatch]::StartNew()\n"
                "Write-BuildGuardLog 'first'\n"
                "$first = $sw.ElapsedMilliseconds\n"
                "$sw.Restart(); Write-BuildGuardLog 'second'; $second = $sw.ElapsedMilliseconds\n"
                "Write-Output (\"first={0} second={1} writes={2}\" -f $first, $second, $stuck.Writes)\n"])
    out = done.stdout + done.stderr
    m = re.search(r"first=(\d+) second=(\d+) writes=(\d+)", done.stdout)
    assert m, out
    first, second, writes = (int(g) for g in m.groups())
    assert writes >= 1, f"the slow open was never used: {out}"
    assert 1400 <= first <= 2600, f"one line waited {first} ms for the open and the write together (bound 2000 ms): {out}"
    assert second < 500, out


@pytest.mark.parametrize("ending", ["return", "exit 7"])
def test_a_line_queued_behind_a_late_open_is_written_when_the_guard_ends(box, ending) -> None:
    # r7b (adversary 8d0c73bd-A1): the shim is missing, so the fail-open HEAVY_SLOT_WARN is the first line; the stderr open
    # completes only during the action, after the admitted line, and the action logs nothing. Every queued line still reaches
    # stderr when the guard ends, by return or by exit. The stream is an unbuffered file, so a line written before an exit
    # is on disk afterwards.
    out_file = box["dir"] / "stderr.bin"
    memory = _write_json(box["dir"] / "memory.json", OK_MEMORY)
    table = _write_json(box["dir"] / "table.json", [])
    done = _ps(["-Command",
                f". '{GUARD}' -Library\n"
                "$tcs = [System.Threading.Tasks.TaskCompletionSource[System.IO.Stream]]::new()\n"
                "function New-BuildGuardStderrOpen { return $tcs.Task }\n"
                "$script:BuildGuardLogWaitMs = 300\n"
                f"$fs = [System.IO.FileStream]::new('{out_file}', 'Create', 'Write', 'Read', 1)\n"
                f"$o = @{{ HeavySlotCmd = '{NO_HEAVY_SLOT}'; MemoryProbeFile = '{memory}'; ProcessTableFile = '{table}'; "
                f"LockPath = '{box['lock']}'; MutexName = 'Local\\MLV-R7B-A1-{os.getpid()}'; ExemptLogPath = '{box['exempt_log']}' }}\n"
                "Invoke-BuildGuard -Label t -Options $o -Action { param($Jobs) [void]$tcs.TrySetResult($fs); "
                + ("" if ending == "return" else ending) + " }\n"
                "Write-Output (\"queued={0} dropped={1}\" -f $script:BuildGuardStderr.Bytes.Count, $script:BuildGuardStderr.Dropped)\n"])
    out = done.stdout + done.stderr
    written = out_file.read_bytes().decode("ascii", "replace") if out_file.exists() else ""
    if ending == "return":
        assert done.returncode == 0, out
        assert "queued=0 dropped=0" in done.stdout, out
    else:
        assert done.returncode == 7, out
    warn = written.find("[build-guard] HEAVY_SLOT_WARN label=t shim=missing")
    admitted = written.find("[build-guard] admitted label=t ")
    assert warn >= 0 and admitted > warn, f"queued guard lines were never written: stderr={written!r} {out}"


def test_a_stderr_that_cannot_be_opened_or_written_counts_every_line_it_drops() -> None:
    # r7b (fable r6b note on :189-195): an open that faults takes no line, and a write that fails loses its line. Each one
    # is counted in the stderr channel's Dropped, never left queued until the cap and lost silently.
    done = _ps(["-Command",
                f". '{GUARD}' -Library\n"
                "$tcs = [System.Threading.Tasks.TaskCompletionSource[System.IO.Stream]]::new()\n"
                "[void]$tcs.TrySetException([System.IO.IOException]::new('no stderr'))\n"
                "function New-BuildGuardStderrOpen { return $tcs.Task }\n"
                "Write-BuildGuardLog 'one'; Write-BuildGuardLog 'two'; Write-BuildGuardLog 'three'\n"
                "Complete-BuildGuardStderr\n"
                "Write-Output (\"faulted-open queued={0} dropped={1}\" -f $script:BuildGuardStderr.Bytes.Count, $script:BuildGuardStderr.Dropped)\n"
                "$ms = [System.IO.MemoryStream]::new(); $ms.Dispose()\n"
                "$script:BuildGuardStderr.Open = [System.Threading.Tasks.Task]::FromResult([System.IO.Stream]$ms)\n"
                "$script:BuildGuardStderr.Dropped = 0\n"
                "Write-BuildGuardLog 'four'; Write-BuildGuardLog 'five'\n"
                "Complete-BuildGuardStderr\n"
                "Write-Output (\"failed-write pending={0} dropped={1}\" -f $script:BuildGuardStderr.Pending.Count, $script:BuildGuardStderr.Dropped)\n"])
    out = done.stdout + done.stderr
    assert "faulted-open queued=0 dropped=3" in done.stdout, out
    assert "failed-write pending=0 dropped=2" in done.stdout, out


def test_a_build_slot_release_never_throws_past_the_heavy_slot_stop(tmp_path) -> None:
    # r6b adversary A1 (pass 2): the build-slot mutex name is taken by another kernel object, so opening it throws. The release
    # stays inside its catch (a Library host with ErrorActionPreference=Stop sees no throw), and the before-action loss path
    # sends the heavy-slot stop in a finally, whatever the release does.
    name = f"Local\\MLV-R6B-A1-{os.getpid()}"
    done = _ps(["-Command",
                f". '{GUARD}' -Library\n$ErrorActionPreference = 'Stop'\n"
                f"$ev = [System.Threading.EventWaitHandle]::new($false, 'AutoReset', '{name}')\n"
                f"try {{ Remove-BuildSlot @{{ MutexName = '{name}'; Path = '{tmp_path / 'lock.json'}'; OwnerPid = $PID; StartTicks = 1 }}; "
                "Write-Output 'release=returned' } catch { Write-Output (\"release=threw {0}\" -f $_.Exception.GetType().Name) }\n"])
    assert "release=returned" in done.stdout, done.stdout + done.stderr
    text = GUARD.read_text(encoding="ascii")
    assert "try { Remove-BuildSlot $ticket } finally { $ticket = $null; Exit-HeavySlotHolderGone $lost 'before-action' }" in text


@pytest.mark.parametrize("started, line", [("-ActionStarted", "HEAVY_SLOT_LOST_DURING_ACTION label=t"),
                                           ("", "BUILD_HEAVY_SLOT_REQUEUE label=t code=0 ticket= reason=holder-exited-before-action")],
                         ids=["during", "before"])
def test_a_closed_stdout_never_turns_a_lost_slot_release_into_a_throw(tmp_path, started, line) -> None:
    # r6b adversary A2 (pass 2): the slot ended during the action and Console.Out is a writer the host has closed. The
    # HEAVY_SLOT_LOST_DURING_ACTION line is warning-only: Exit-HeavySlot returns instead of throwing. r10: the before-action
    # shape a release without -ActionStarted prints is bounded the same way.
    stop = tmp_path / "stop"
    done = _ps(["-Command",
                f". '{GUARD}' -Library\n$ErrorActionPreference = 'Stop'\n"
                "$p = [System.Diagnostics.Process]::Start('cmd.exe', '/c exit 0'); $p.WaitForExit()\n"
                f"$lease = @{{ Label = 't'; BuildLabel = 't'; Process = $p; Holder = $null; Ready = '{tmp_path / 'ready'}'; "
                f"Stop = '{stop}'; ExitFile = '{tmp_path / 'exit.json'}'; Log = '{tmp_path / 'log.txt'}'; "
                "Lines = [System.Collections.Generic.List[string]]::new() }\n"
                "$keep = [Console]::Out\n"
                "$w = [System.IO.StreamWriter]::new([System.IO.MemoryStream]::new()); $w.Dispose(); [Console]::SetOut($w)\n"
                f"try {{ Exit-HeavySlot $lease {started}; $r = 'release=returned' }} catch {{ $r = \"release=threw $($_.Exception.Message)\" }}\n"
                "[Console]::SetOut($keep)\nWrite-Output $r\n"])
    assert "release=returned" in done.stdout, done.stdout + done.stderr
    # The during line is logged to stderr too; the REQUEUE shape is typed only, like Exit-HeavySlotHolderGone's.
    assert line in (done.stderr if started else done.stdout), done.stdout + done.stderr
    other ="BUILD_HEAVY_SLOT_REQUEUE" if started else "HEAVY_SLOT_LOST_DURING_ACTION"
    assert other not in done.stdout + done.stderr
    assert "Cannot write to a closed TextWriter" not in done.stdout, done.stdout


def test_the_hung_tool_clock_starts_before_any_diagnostic_line() -> None:
    # r6 B1: the clock starts before the launch, and no guard stderr line bypasses the bounded writer while a slot can be held.
    text = GUARD.read_text(encoding="ascii")
    body = text[text.index("function Enter-HeavySlot"):text.index("function Exit-HeavySlot(")]
    clock = body.index("$waitClock = [System.Diagnostics.Stopwatch]::StartNew()")
    assert clock < body.index("[System.Diagnostics.Process]::Start($psi)") < body.index("heavy-slot: waiting label=")
    # r8 (3e68ca85-A2): the two usage errors are bounded too, and no typed line is written to stdout unbounded.
    assert text.count("[Console]::Error.WriteLine(") == 0, "a guard stderr line must go through Write-BuildGuardStderr"
    assert text.count("[Console]::Out.WriteLine(") == 0, "a typed line must go through Write-BuildGuardTyped"
    assert len(re.findall(r"Write-Output \('BUILD_|Write-Output \(\"BUILD_", text)) == 0, "a typed line must go through Write-BuildGuardTyped"


# r7 (a34e2098-A1, sol + fable r6b; folds BUILD-GUARD-NONTERMINATING-ERROR-STDERR-1): a non-terminating error the guard's own
# cmdlets write while a slot is held is rendered by the host, synchronously, to stderr, past the bounded writer. Command mode
# runs Invoke-BuildGuard under the default Continue, so a full undrained stderr blocked the release before the heavy-slot stop.
def _hold_lock_fragment(box: dict) -> str:
    # The action leaves build-slot-1.lock (its own slot) open with FileShare.Read (no Delete share), so the release cannot delete it.
    return f"$global:BuildGuardR7Hold = [IO.File]::Open('{box['slot1']}', 'Open', 'Read', 'Read'); exit 0"


def test_a_build_slot_that_cannot_be_deleted_never_keeps_the_heavy_slot_behind_an_undrained_stderr(box) -> None:
    pipe = _full_pipe()
    guard = _heavy_popen(box, ["-Command", _hold_lock_fragment(box)], stderr=pipe[1])
    try:
        released = _released_within(box, _RELEASE_BOUND_S)
        try:
            code = guard.wait(timeout=30)
        except subprocess.TimeoutExpired:
            code = None
    finally:
        _release_pipe(pipe, guard)
    assert released, f"the heavy slot was still held {_RELEASE_BOUND_S} s after the action: the release blocked on stderr"
    assert code == 0, "the guard stayed blocked on a rendered error after the release"


def test_a_build_slot_that_cannot_be_deleted_is_reported_through_the_guard_log(box) -> None:
    # Control with a drained stderr: the failed delete is one [build-guard] line, never a host-rendered error record.
    done = _heavy(box, "run", ["-Command", _hold_lock_fragment(box)])
    assert done.returncode == 0, done.stdout + done.stderr
    assert "[build-guard] build slot not released" in done.stderr, done.stderr
    assert "Remove-Item" not in done.stderr, done.stderr
    assert "heavy-slot: released label=" in done.stderr, done.stderr


def test_the_slot_functions_write_no_error_record_under_continue(box) -> None:
    # The class (sol r6b sites :258 :277 :338 :350 :387 :392): every cmdlet the guard runs while a slot can be held either
    # stops and is caught, or is silenced with its outcome checked and logged. Under the default Continue, none of them
    # writes an error record to the PowerShell error stream (which the host renders to stderr, unbounded).
    lock = box["lock"]
    lock.write_text('{"ownerPid":1,"startTicks":1,"expiresTicks":1,"label":"stale"}', encoding="ascii")
    missing = box["dir"] / "no-such-probe.json"
    empty = box["dir"] / "empty.json"
    empty.write_bytes(b"")
    name =f"Local\\MLV-R7-{os.getpid()}"
    taken = f"Local\\MLV-R7-taken-{os.getpid()}"
    done = _ps(["-Command",
                f". '{GUARD}' -Library\n$ErrorActionPreference = 'Continue'\n"
                f"$o = @{{ LockPath = '{lock}'; MutexName = '{name}'; LockExpiryMinutes = 90; "
                f"MemoryProbeFile = '{missing}'; ProcessTableFile = '{missing}'; HostLogicalProcessors = 32 }}\n"
                f"$h = [IO.File]::Open('{lock}', 'Open', 'Read', 'Read')\n"
                "function Show($what, $out) {\n"
                "    $errs = @($out | Where-Object { $_ -is [System.Management.Automation.ErrorRecord] })\n"
                "    $val = @($out | Where-Object { $_ -isnot [System.Management.Automation.ErrorRecord] })\n"
                "    Write-Output (\"{0} errors={1} value={2}\" -f $what, $errs.Count, (($val | ForEach-Object {\n"
                "        if ($_ -is [hashtable]) { ($_.Keys | Sort-Object | ForEach-Object { \"$_=$($val[0][$_])\" }) -join ';' } else { [string]$_ } }) -join '|'))\n"
                "}\n"
                "Show 'stale-held' (Invoke-BuildSlotAcquire -Options $o -Label t 2>&1)\n"
                "Show 'release-held' (Remove-BuildSlot @{ MutexName = '" + name + "'; Path = '" + str(lock) + "'; OwnerPid = 1; StartTicks = 1 } 2>&1)\n"
                "$h.Dispose()\n"
                "Show 'memory' (Get-BuildGuardMemory -Options $o 2>&1)\n"
                "Show 'jobs' (Get-BuildGuardJobs -Options $o -SelfPid $PID 2>&1)\n"
                f"$o.MemoryProbeFile = '{empty}'; $o.ProcessTableFile = '{empty}'\n"
                "Show 'memory-empty' (Get-BuildGuardMemory -Options $o 2>&1)\n"
                "Show 'jobs-empty' (Get-BuildGuardJobs -Options $o -SelfPid $PID 2>&1)\n"
                f"$ev =[System.Threading.EventWaitHandle]::new($false, 'AutoReset', '{taken}')\n"
                f"$o.MutexName = '{taken}'\n"
                "try { Show 'mutex-taken' (Invoke-BuildSlotAcquire -Options $o -Label t 2>&1) } catch { Write-Output \"mutex-taken threw\" }\n"])
    out = done.stdout + done.stderr
    for what in ("stale-held", "release-held", "memory", "jobs", "memory-empty", "jobs-empty"):
        assert re.search(rf"^{what} errors=0 ", done.stdout, re.M), out
    assert re.search(r"^memory-empty errors=0 value=CommitGB=0;PhysGB=0", done.stdout, re.M), out
    assert re.search(r"^jobs-empty errors=0 value=.*Jobs=4", done.stdout, re.M), out
    assert re.search(r"^stale-held errors=0 value=Acquired=False;Held=1 of 1 slots in use: legacy stale-lock-not-removed", done.stdout, re.M), out
    assert re.search(r"^memory errors=0 value=CommitGB=0;PhysGB=0", done.stdout, re.M), out
    assert re.search(r"^jobs errors=0 value=.*Jobs=4", done.stdout, re.M), out
    # A mutex name taken by another kernel object refuses admission: it throws past the acquire (the caller's finally
    # releases first), never an error record rendered while the slot is held.
    assert "mutex-taken threw" in done.stdout, out
    assert lock.exists(), "a lock that could not be deleted is left for reclaim"
    for what in ("stale build slot not removed", "build slot not released", "memory probe unreadable", "process table unreadable"):
        assert f"[build-guard] {what}" in done.stderr, out


# --- hygiene pin: no local launcher defaults to -j8 --------------------------------------------


class TestLocalLaunchersRouteThroughTheGuard:
    def test_the_guard_is_tracked_ascii_and_names_its_typed_lines(self) -> None:
        text = GUARD.read_bytes()
        text.decode("ascii")
        for token in (b"BUILD_MEM_REFUSED", b"BUILD_SLOT_BUSY", b"C:\\mlvtmp\\locks\\build-slot.lock"):
            assert token in text

    def test_claude_md_no_longer_instructs_a_literal_j8(self) -> None:
        text = CLAUDE_MD.read_text(encoding="utf-8")
        assert "-j8" not in text
        assert "tools/coordination/build-guard.ps1" in text
        assert "{JOBS}" in text

    @pytest.mark.parametrize("path", ROUTED_LAUNCHERS, ids=lambda p: p.name)
    def test_launcher_has_no_literal_j8_and_calls_the_guard(self, path: Path) -> None:
        text = path.read_text(encoding="utf-8")
        assert "-j8" not in text
        assert "build-guard.ps1" in text
        assert "Invoke-BuildGuard" in text

    def test_attr3_assembler_defaults_to_the_guards_choice_and_keeps_the_quoting_fix(self) -> None:
        text = ATTR3_ASSEMBLE.read_text(encoding="utf-8")
        assert "[int]$MakeJobs = 0," in text
        assert "[int]$MakeJobs = 4" not in text
        assert '"-j$MakeJobs"' in text

    def test_build_release_passes_the_guards_job_count_not_a_constant(self) -> None:
        text = BUILD_RELEASE.read_text(encoding="utf-8")
        assert "\"-j$Jobs\"" in text

    @pytest.mark.parametrize("path", [GUARD, *ROUTED_LAUNCHERS], ids=lambda p: p.name)
    def test_edited_script_still_parses(self, path: Path) -> None:
        literal = str(path).replace("'", "''")
        done = _ps(
            [
                "-Command",
                "$e = $null; $t = $null; "
                f"[void][System.Management.Automation.Language.Parser]::ParseFile('{literal}', [ref]$t, [ref]$e); "
                "if ($e.Count -gt 0) { $e | ForEach-Object { $_.Message }; exit 1 }",
            ]
        )
        assert done.returncode == 0, done.stdout + done.stderr


# --- VENUE-STAGE-HEAVY-SLOT-RESERVE-FOR-VENUE-CHAINS-1: Options.HeavySlotClass ---------------------------------------------
# A venue stage assemble asks heavy-slot for --class exclusive-short (promoted at the next job boundary ahead of shared tickets younger
# than 60 min; README.md:103-109). Everything else stays shared, byte for byte (the argv pin in
# test_heavy_slot_is_outermost_and_the_build_exit_passes_through is untouched). The class is an explicit option only.

CLASS_LANE_ENV = {"MLV_LANE_RUN_DIR": "lane-CARD-HS-1-r2-20261027T1420Z"}
CLASS_LINE = re.compile(r"^BUILD_HEAVY_SLOT_CLASS label=(\S+) class=(\S+) eta=(\S+) demoted=(?:true|false|unknown|na) utc=\d{4}-\d\d-\d\dT[\d:.]+Z$")
DEMOTED_STATE = re.compile(r"^BUILD_HEAVY_SLOT_CLASS .* demoted=(true|false|unknown|na) utc=")
DEMOTED_LINE = re.compile(r"^BUILD_HEAVY_SLOT_DEMOTED key=(\S+) label=(\S+) class=(\S+) record=names-key utc=\d{4}-\d\d-\d\dT[\d:.]+Z$")
NO_FILE = object()      # the state dir exists, heavy-slot has never demoted anything (no demoted.json yet)
NO_STATE_DIR = object()  # not even heavy-slot's state dir exists
ACL_DENIED = object()    # the file exists with a demoted key, but ACLs deny this user its data, its attributes and the listing of its dir (r4 adversary A1)


def _deny_read(path: Path) -> str:
    # Denying the file alone is not enough: Windows still answers File.Exists from the parent's listing. With the file's data/attributes AND the
    # parent's listing denied, [IO.File]::Exists and [IO.Directory]::Exists both read false for a file that is there, and a read throws
    # UnauthorizedAccessException (measured on this host); the parent itself still reads as a directory from the grandparent's listing.
    user = f"{os.environ.get('USERDOMAIN', '')}\\{os.environ['USERNAME']}".lstrip("\\")
    subprocess.run(["icacls", str(path), "/deny", f"{user}:(RD,REA,RA)"], capture_output=True, check=True)
    subprocess.run(["icacls", str(path.parent), "/deny", f"{user}:(RD)"], capture_output=True, check=True)
    return user


def _open_with_delete_access(path: Path):
    # What heavy-slot's own atomic replace of demoted.json holds while it moves a new copy over the old one: a handle with DELETE access (and
    # full sharing). A reader that does not share DELETE gets a sharing violation, and a replace that meets such a reader gives up (r4 adversary A1').
    import ctypes
    from ctypes import wintypes
    create = ctypes.windll.kernel32.CreateFileW
    create.restype = wintypes.HANDLE
    create.argtypes = [wintypes.LPCWSTR, wintypes.DWORD, wintypes.DWORD, wintypes.LPVOID, wintypes.DWORD, wintypes.DWORD, wintypes.HANDLE]
    handle = create(str(path), 0x00010000, 0x7, None, 3, 0x80, None)   # DELETE; share read|write|delete; OPEN_EXISTING; FILE_ATTRIBUTE_NORMAL
    assert handle not in (None, wintypes.HANDLE(-1).value), ctypes.GetLastError()
    return handle


def _class_attempt(box: dict, opts_line: str = "", extra: dict = None, demoted=NO_FILE, hold_delete_handle: bool = False) -> subprocess.CompletedProcess:
    # The demotion record the guard reads is a scratch one under the box (the seam $script:HeavySlotDemotedFile), never the machine's:
    # a str is the file's exact text, a Path is a path that is no file (a directory), NO_FILE leaves the state dir without the file,
    # NO_STATE_DIR points at a file under a dir that does not exist. Default: the state dir with no demotion recorded.
    state = box["dir"] / "hs-state"
    state.mkdir(exist_ok=True)
    target = state / "demoted.json"
    if demoted is NO_STATE_DIR:
        target = box["dir"] / "no-such-state-dir" / "demoted.json"
    elif isinstance(demoted, str):
        target.write_bytes(demoted.encode("utf-8"))
    elif isinstance(demoted, Path):
        target.mkdir()
    elif demoted is ACL_DENIED:
        target.write_bytes(b'{"mlv:venue-stage":"2026-11-27T01:00:00Z"}')
    seam = "$script:HeavySlotDemotedFile = '" + str(target).replace("'", "''") + "'\n"
    user = _deny_read(target) if demoted is ACL_DENIED else None
    held = _open_with_delete_access(target) if hold_delete_handle else None
    try:
        return _library_driver(
            box,
            f"{seam}{opts_line}"
            f"Invoke-BuildGuard -Label 'build' -Options $opts -Action {{ param($Jobs) Set-Content -LiteralPath '{box['marker']}' -Value ran -Encoding ascii }}\n",
            str(box["lock"]),
            extra={**CLASS_LANE_ENV, **(extra or {})},
        )
    finally:
        if held is not None:
            import ctypes
            ctypes.windll.kernel32.CloseHandle(held)
        if user is not None:
            subprocess.run(["icacls", str(target.parent), "/remove:d", user], capture_output=True, check=False)
            subprocess.run(["icacls", str(target), "/remove:d", user], capture_output=True, check=False)


def _class_line(done: subprocess.CompletedProcess) -> re.Match:
    [line] = [l.strip() for l in done.stdout.splitlines() if l.startswith("BUILD_HEAVY_SLOT_CLASS ")]
    found = CLASS_LINE.match(line)
    assert found, line
    return found


def _argv_head(call: dict) -> list:
    return call["argv"][:call["argv"].index("--exit-file")]


def test_the_default_class_is_shared_and_the_class_line_says_so(box) -> None:
    done = _class_attempt(box)
    assert done.returncode == 0, done.stdout + done.stderr
    assert box["marker"].exists()
    assert _class_line(done).groups() == ("mlv:CARD-HS-1:build", "shared", "20m")
    [call] = _stub_calls(box)
    assert _argv_head(call) == ["run", "--class", "shared", "--label", "mlv:CARD-HS-1:build", "--eta", "20m", "--wait", "60m"]


TICKET_LINE = re.compile(r"^BUILD_HEAVY_SLOT_TICKET ticket=(\S+) class=(shared|exclusive-short)$")


@pytest.mark.parametrize("klass_opts, klass", [("", "shared"), ("$opts.HeavySlotClass = 'exclusive-short'; $opts.HeavySlotEtaMinutes = 12\n", "exclusive-short")])
def test_the_admit_path_prints_the_ticket_id_the_order_proof_takes_as_ticketid(box, klass_opts, klass) -> None:
    # G6 (Grok, r9): heavy-slot-order-proof.ps1 -TicketId needs the id, and the build's stdout is the one place cleanup never reaches (the
    # lease .log / .ready / .stop / .exit.json files are deleted; stdout is not). One line, the id heavy-slot itself logged, the class asked.
    done = _class_attempt(box, klass_opts)
    assert done.returncode == 0, done.stdout + done.stderr
    assert box["marker"].exists(), "the build ran after the line"
    lines = [l.strip() for l in done.stdout.splitlines() if l.startswith("BUILD_HEAVY_SLOT_TICKET ")]
    assert len(lines) == 1, done.stdout
    found = TICKET_LINE.match(lines[0])
    assert found and found.group(2) == klass, lines[0]
    assert f"HEAVY-SLOT TICKET {found.group(1)} " in done.stderr, "the id is the one on heavy-slot's own HEAVY-SLOT TICKET line"
    assert found.group(1).startswith("stub-"), found.group(1)
    leftovers = [p.name for p in box["dir"].rglob("*") if p.is_file() and p.name.endswith((".ready", ".stop", ".exit.json"))]
    assert leftovers == [], f"cleanup removed the lease files, and the line is still on stdout: {leftovers}"


def test_a_requeue_or_a_refusal_before_admission_prints_no_ticket_line(box) -> None:
    done = _class_attempt(box, "$opts.HeavySlotClass = 'exclusive-short'; $opts.HeavySlotEtaMinutes = 16\n")
    assert done.returncode == 2, done.stdout + done.stderr
    assert "BUILD_HEAVY_SLOT_TICKET" not in done.stdout


def test_exclusive_short_with_a_12_minute_eta_is_the_venue_stage_key(box) -> None:
    done = _class_attempt(box, "$opts.HeavySlotClass = 'exclusive-short'; $opts.HeavySlotEtaMinutes = 12\n")
    assert done.returncode == 0, done.stdout + done.stderr
    assert box["marker"].exists()
    assert _class_line(done).groups() == ("mlv:venue-stage:CARD-HS-1", "exclusive-short", "12m")
    [call] = _stub_calls(box)
    assert _argv_head(call) == ["run", "--class", "exclusive-short", "--label", "mlv:venue-stage:CARD-HS-1", "--eta", "12m", "--wait", "60m"]
    assert "heavy-slot: waiting label=mlv:venue-stage:CARD-HS-1 " in done.stderr, done.stderr


def test_command_mode_takes_the_class_from_its_parameter_and_prints_the_class_line(box) -> None:
    done = _heavy(box, "run", ["-HeavySlotClass", "exclusive-short", "-HeavySlotEtaMinutes", "10", "-Command", "cmd /c exit 0"])
    assert done.returncode == 0, done.stdout + done.stderr
    [call] = _stub_calls(box)
    argv = call["argv"]
    sep = argv.index("--")
    assert argv[:sep] == ["run", "--class", "exclusive-short", "--label", "mlv:venue-stage:CARD-HS-1", "--eta", "10m", "--wait", "60m",
                          "--exit-file", argv[sep - 1]]
    assert _class_line(done).groups() == ("mlv:venue-stage:CARD-HS-1", "exclusive-short", "10m")


def test_command_mode_defaults_to_shared_and_prints_the_class_line(box) -> None:
    done = _heavy(box, "run", ["-Command", "cmd /c exit 0"])
    assert done.returncode == 0, done.stdout + done.stderr
    assert _class_line(done).groups() == ("mlv:CARD-HS-1:build", "shared", "20m")


# r2 (Grok CoS G1, #931): the class line reported only the class ASKED. A demoted key makes heavy-slot order the ticket as shared, so the
# line also carries the state got, read-only from heavy-slot's demoted.json before the launch: demoted=true|false|unknown (na: shared).

EXCLUSIVE = "$opts.HeavySlotClass = 'exclusive-short'; $opts.HeavySlotEtaMinutes = 12\n"


def _demotion_of(done: subprocess.CompletedProcess) -> tuple:
    state = DEMOTED_STATE.match([l for l in done.stdout.splitlines() if l.startswith("BUILD_HEAVY_SLOT_CLASS ")][0].strip()).group(1)
    lines = [l.strip() for l in done.stdout.splitlines() if l.startswith("BUILD_HEAVY_SLOT_DEMOTED ")]
    return state, lines


def test_a_demoted_stage_key_is_named_on_the_class_line_and_in_a_typed_demoted_line(box) -> None:
    seeded = '{"mlv:EXPORT-KILL-1":"2026-11-26T02:53:03.7835213Z","mlv:venue-stage":"2026-11-27T01:00:00.0000000Z"}'
    done = _class_attempt(box, EXCLUSIVE, demoted=seeded)
    assert done.returncode == 0, done.stdout + done.stderr
    assert _class_line(done).groups() == ("mlv:venue-stage:CARD-HS-1", "exclusive-short", "12m")
    state, lines = _demotion_of(done)
    assert state == "true"
    [line] = lines
    assert DEMOTED_LINE.match(line).groups() == ("mlv:venue-stage", "mlv:venue-stage:CARD-HS-1", "exclusive-short"), line
    # The class is still the one asked for: the demotion is reported, never silently turned into a shared request.
    [call] = _stub_calls(box)
    assert _argv_head(call) == ["run", "--class", "exclusive-short", "--label", "mlv:venue-stage:CARD-HS-1", "--eta", "12m", "--wait", "60m"]
    # Read-only: the record is exactly what was seeded.
    assert (box["dir"] / "hs-state" / "demoted.json").read_bytes() == seeded.encode("utf-8")


@pytest.mark.parametrize("seeded", [
    '{"mlv:EXPORT-KILL-1":"2026-11-26T02:53:03.7835213Z"}',          # another key
    "{}",                                                            # an empty record
    '{"mlv:hub":"2026-11-27T01:00:00Z"}',                            # a sibling lane's key
    '{"mlv:venue-stage:CARD-HS-1":"2026-11-27T01:00:00Z"}',          # the key is two segments, never the whole label
    NO_FILE,                                                         # heavy-slot has never demoted anything
])
def test_a_stage_key_that_is_not_demoted_reads_false(box, seeded) -> None:
    done = _class_attempt(box, EXCLUSIVE, demoted=seeded)
    assert done.returncode == 0, done.stdout + done.stderr
    assert _demotion_of(done) == ("false", [])
    assert not (box["dir"] / "hs-state" / "demoted.json").exists() or seeded is not NO_FILE


@pytest.mark.parametrize("seeded", [
    "{ this is not json",                  # unparsable
    "",                                   # an empty file
    "[]",                                 # JSON, but not one object
    "null",
    '"mlv:venue-stage"',
    "[{}]",                               # ConvertFrom-Json unwraps a one-element array to its object (r3 adversary A2)
    '[{"mlv:venue-stage":"2026-11-27T01:00:00Z"}]',   # the same, carrying the key: must not read true
    '[{"mlv:hub":"2026-11-27T01:00:00Z"},{"mlv:venue-stage":"2026-11-27T01:00:00Z"}]',
    Path("a-directory-where-the-file-should-be"),   # the path is no file
    NO_STATE_DIR,                         # heavy-slot's state dir is not there at all
    ACL_DENIED,                           # the file is there, but an ACL denies reading it AND its attributes (r4 adversary A1: Exists() reads false)
])
def test_a_state_the_guard_cannot_read_reads_unknown_never_false(box, seeded) -> None:
    done = _class_attempt(box, EXCLUSIVE, demoted=seeded)
    assert done.returncode == 0, done.stdout + done.stderr   # fail open as before: the build still goes
    assert box["marker"].exists()
    assert _demotion_of(done) == ("unknown", [])
    assert "heavy-slot: demotion of key mlv:venue-stage unknown (" in done.stderr, done.stderr


@pytest.mark.parametrize("seeded, expected", [
    ('{"mlv:venue-stage":"2026-11-27T01:00:00Z"}', "true"),
    ('{"mlv:hub":"2026-11-27T01:00:00Z"}', "false"),
])
def test_the_demotion_record_is_read_sharing_delete_so_heavy_slots_replace_is_never_blocked(box, seeded, expected) -> None:
    # r4 adversary A1': [IO.File]::ReadAllText opens with FileShare.Read, so while the guard held the record a venue unit's atomic replace of it
    # (a DELETE-access handle) hit a sharing violation, gave up, and the demotion was never written. The read shares DELETE (as
    # Read-BuildGuardText does): with such a handle held, the record still reads, and the read is not an "unknown".
    done = _class_attempt(box, EXCLUSIVE, demoted=seeded, hold_delete_handle=True)
    assert done.returncode == 0, done.stdout + done.stderr
    assert _demotion_of(done)[0] == expected, done.stdout + done.stderr


def _json_demotion_oracle(text: str) -> str:
    # The exact oracle (Python's json module): the key counts only when the ROOT is one JSON object; any other root is unknown.
    try:
        root = json.loads(text)
    except ValueError:
        return "unknown"
    if not isinstance(root, dict):
        return "unknown"
    return "true" if "mlv:venue-stage" in root else "false"


_ORACLE_BODIES = ['{}', '{"mlv:hub":"2026-11-27T01:00:00Z"}', '{"mlv:venue-stage":"2026-11-27T01:00:00Z","mlv:hub":"2026-11-27T01:00:00Z"}']
_ORACLE_WRAPPERS = ["{b}", " {b}", "\n\t{b} \r\n", "[{b}]", "[{b},{b}]", "[ {b} ]", "[[{b}]]"]
_ORACLE_ROOTS = [w.format(b=b) for b in _ORACLE_BODIES for w in _ORACLE_WRAPPERS]


@pytest.mark.parametrize("seeded", _ORACLE_ROOTS)
def test_the_demotion_state_matches_a_json_oracle_for_generated_roots(box, seeded) -> None:
    # r3 adversary A2, the class: generated roots (an object bare or padded, and arrays of one, two or nested objects) against json.loads.
    done = _class_attempt(box, EXCLUSIVE, demoted=seeded)
    assert done.returncode == 0, done.stdout + done.stderr
    state, lines = _demotion_of(done)
    assert state == _json_demotion_oracle(seeded), (seeded, state)
    assert (len(lines) == 1) == (state == "true")


def test_a_shared_ticket_reports_na_and_never_reads_the_demotion_record(box) -> None:
    done = _class_attempt(box, "", demoted='{"mlv:CARD-HS-1":"2026-11-27T01:00:00Z","mlv:venue-stage":"2026-11-27T01:00:00Z"}')
    assert done.returncode == 0, done.stdout + done.stderr
    assert _class_line(done).groups() == ("mlv:CARD-HS-1:build", "shared", "20m")
    assert _demotion_of(done) == ("na", [])


def test_command_mode_prints_the_demotion_state_too(box) -> None:
    # Command mode reads the machine record (no seam there): whatever it holds, the line is typed and the class is the one asked for.
    done = _heavy(box, "run", ["-HeavySlotClass", "exclusive-short", "-HeavySlotEtaMinutes", "10", "-Command", "cmd /c exit 0"])
    assert done.returncode == 0, done.stdout + done.stderr
    state, lines = _demotion_of(done)
    assert state in ("true", "false", "unknown")
    assert (len(lines) == 1) == (state == "true")


@pytest.mark.parametrize("eta, arg", [("15", "15m"), ("0.5", "0.5m"), ("10", "10m")])
def test_exclusive_short_accepts_every_eta_up_to_15_minutes(box, eta, arg) -> None:
    done = _class_attempt(box, f"$opts.HeavySlotClass = 'exclusive-short'; $opts.HeavySlotEtaMinutes = {eta}\n")
    assert done.returncode == 0, done.stdout + done.stderr
    [call] = _stub_calls(box)
    assert call["argv"][call["argv"].index("--eta") + 1] == arg
    assert call["argv"][call["argv"].index("--class") + 1] == "exclusive-short"


@pytest.mark.parametrize("eta", ["0", "16", "45"])
def test_a_shared_class_keeps_its_own_eta_range(box, eta) -> None:
    # The 15 min cap is exclusive-short's (heavy-slot promotes no longer unit); a shared build keeps the 0..10080 range it always had.
    done = _class_attempt(box, f"$opts.HeavySlotClass = 'shared'; $opts.HeavySlotEtaMinutes = {eta}\n")
    assert done.returncode == 0, done.stdout + done.stderr
    assert _class_line(done).group(2) == "shared"


@pytest.mark.parametrize("klass, eta, shown", [
    ("'bulk'", "20", "HeavySlotClass=bulk "),
    ("'Exclusive-Short'", "10", "HeavySlotClass=Exclusive-Short "),
    ("'SHARED'", "20", "HeavySlotClass=SHARED "),
    ("' shared'", "20", "HeavySlotClass= shared "),
    ("'exclusive-short '", "10", "HeavySlotClass=exclusive-short  "),
    ("('shared' + [char]0x00AD)", "20", "HeavySlotClass=shared"),
    ("('exclusive-short' + [char]0x00AD)", "10", "HeavySlotClass=exclusive-short"),
    ("''", "20", "HeavySlotClass= "),
    ("$null", "20", "HeavySlotClass= "),
    ("'exclusive-short'", "16", "HeavySlotClass=exclusive-short "),
    ("'exclusive-short'", "15.01", "HeavySlotClass=exclusive-short "),
    ("'exclusive-short'", "0", "HeavySlotClass=exclusive-short "),
    ("'exclusive-short'", "-1", "HeavySlotClass=exclusive-short "),
])
def test_a_class_or_class_eta_pair_heavy_slot_would_not_promote_is_refused_before_heavy_slot_starts(box, klass, eta, shown) -> None:
    # Never clamped and never a silent fall-back to shared: a typed refusal, exit 2, heavy-slot never started, nothing built.
    done = _class_attempt(box, f"$opts.HeavySlotClass = {klass}; $opts.HeavySlotEtaMinutes = {eta}\n")
    assert done.returncode == 2, done.stdout + done.stderr
    assert "BUILD_HEAVY_SLOT_REFUSED label=build reason=invalid-option HeavySlotWaitMinutes=60 HeavySlotEtaMinutes=" in done.stdout, done.stdout
    assert shown in done.stdout, done.stdout
    assert "BUILD_HEAVY_SLOT_CLASS" not in done.stdout
    assert _stub_calls(box) == [] and not box["marker"].exists()


@pytest.mark.parametrize("klass, eta", [
    ("@('exclusive-short')", "12"),   # the adversary's literal input: a singleton array cast to the string it holds
    ("@('shared')", "20"),
    ("@('exclusive-short', 'shared')", "12"),
    ("@(,@('shared'))", "20"),
    ("@($null)", "20"),
    ("@()", "20"),
    ("5", "20"),
    ("$true", "20"),
    ("[pscustomobject]@{ a = 1 }", "20"),
])
def test_r15_pass16_a2_a_class_that_is_not_a_scalar_string_is_refused_never_cast(box, klass, eta) -> None:
    done = _class_attempt(box, f"$opts.HeavySlotClass = {klass}; $opts.HeavySlotEtaMinutes = {eta}\n")
    assert done.returncode == 2, done.stdout + done.stderr
    assert "BUILD_HEAVY_SLOT_REFUSED label=build reason=invalid-option" in done.stdout, done.stdout
    assert "is not a scalar string" in done.stdout, done.stdout
    assert "BUILD_HEAVY_SLOT_CLASS" not in done.stdout
    assert _stub_calls(box) == [] and not box["marker"].exists()


@pytest.mark.parametrize("klass", ["@('exclusive-short')", "@('shared')", "@('exclusive-short','shared')"])
def test_r15_pass17_a2_the_script_parameter_does_not_cast_an_array_class_to_its_text(box, klass) -> None:
    # The adversary's literal input (pass 17 A2): `& build-guard.ps1 -HeavySlotClass @('exclusive-short') -HeavySlotEtaMinutes 12 -Command ...`.
    # The [string] parameter bound the array to 'exclusive-short' before Invoke-BuildGuard could judge its type.
    memory_file = _write_json(box["dir"] / "memory.json", OK_MEMORY)
    table_file = _write_json(box["dir"] / "table.json", [])
    env = _env(heavy_slot=HEAVY_STUB, extra={"STUB_HEAVY_SLOT_MODE": "run", "STUB_HEAVY_SLOT_LOG": str(box["dir"] / "stub.log")})
    done = subprocess.run(
        [PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass", "-Command",
         f"& '{GUARD}' -MemoryProbeFile '{memory_file}' -ProcessTableFile '{table_file}' -LockPath '{box['lock']}' -ExemptLogPath '{box['exempt_log']}' "
         f"-HeavySlotSha256 '{_stub_sha()}' -HeavySlotClass {klass} -HeavySlotEtaMinutes 12 -Command 'cmd /c exit 0'; exit $LASTEXITCODE"],
        capture_output=True, text=True, timeout=120, env=env, check=False)
    assert done.returncode == 2, done.stdout + done.stderr
    assert "BUILD_HEAVY_SLOT_REFUSED label=build reason=invalid-option" in done.stdout and "is not a scalar string" in done.stdout, done.stdout
    assert _stub_calls(box) == []


@pytest.mark.parametrize("name", ["HEAVY_SLOT_CLASS", "MLV_HEAVY_SLOT_CLASS", "HeavySlotClass", "MLV_HEAVY_SLOT_ETA_MINUTES", "BUILD_GUARD_HEAVY_SLOT_CLASS"])
def test_an_environment_variable_named_like_the_option_has_no_effect(box, name) -> None:
    # The class comes ONLY from explicit Options: an env value would leak into every nested or sibling guard call.
    done = _class_attempt(box, extra={name: "exclusive-short"})
    assert done.returncode == 0, done.stdout + done.stderr
    assert _class_line(done).groups() == ("mlv:CARD-HS-1:build", "shared", "20m")
    [call] = _stub_calls(box)
    assert _argv_head(call) == ["run", "--class", "shared", "--label", "mlv:CARD-HS-1:build", "--eta", "20m", "--wait", "60m"]


def test_an_invalid_environment_value_is_not_judged_at_all(box) -> None:
    done = _class_attempt(box, extra={"HEAVY_SLOT_CLASS": "bogus", "MLV_HEAVY_SLOT_CLASS": "bogus"})
    assert done.returncode == 0, done.stdout + done.stderr
    assert "BUILD_HEAVY_SLOT_REFUSED" not in done.stdout


# Adversary e6b3762c, A1 (a class judged after the fail-open returns) and A2/A3 (an [int] parameter rounds the eta before any check sees it).


@pytest.mark.parametrize("klass, eta", [
    ("bulk", "12"), ("Exclusive-Short", "12"), ("exclusive-short", "16"), ("exclusive-short", "15.49"), ("exclusive-short", "0"),
])
def test_a_refused_class_is_refused_on_a_host_without_heavy_slot_too(box, klass, eta) -> None:
    # A1: with no heavy-slot shim the guard fails open and builds WITHOUT the slot. The class (and exclusive-short's eta cap) is judged before
    # that, so the refusal does not depend on the host having heavy-slot installed. Also the siblings: a shim path with '%', a lease dir
    # that cannot be made, are fail-open returns of the same function and come after the class check.
    done = _heavy(box, "run", ["-HeavySlotClass", klass, "-HeavySlotEtaMinutes", eta, "-Command", _marker_command(box)], shim=NO_HEAVY_SLOT)
    assert done.returncode == 2, done.stdout + done.stderr
    assert "BUILD_HEAVY_SLOT_REFUSED label=build reason=invalid-option" in done.stdout, done.stdout
    assert f"HeavySlotClass={klass} " in done.stdout, done.stdout
    assert not box["marker"].exists(), "the build action never ran"
    assert _stub_calls(box) == []


def test_a_refused_class_is_refused_when_the_shim_path_holds_a_percent_sign(box) -> None:
    pct = box["dir"] / "100%" / "heavy-slot.cmd"
    done = _heavy(box, "run", ["-HeavySlotClass", "bulk", "-Command", _marker_command(box)], shim=pct)
    assert done.returncode == 2, done.stdout + done.stderr
    assert "BUILD_HEAVY_SLOT_REFUSED label=build reason=invalid-option" in done.stdout
    assert not box["marker"].exists()


@pytest.mark.parametrize("eta", ["15.49", "15.5", "15.01"])
def test_command_mode_never_rounds_an_exclusive_short_eta_into_promotion(box, eta) -> None:
    # A2: [int]$HeavySlotEtaMinutes bound 15.49 as 15, so the stub saw --eta 15m. The parameter is a [double] now.
    done = _heavy(box, "run", ["-HeavySlotClass", "exclusive-short", "-HeavySlotEtaMinutes", eta, "-Command", _marker_command(box)])
    assert done.returncode == 2, done.stdout + done.stderr
    assert "BUILD_HEAVY_SLOT_REFUSED label=build reason=invalid-option" in done.stdout, done.stdout
    assert f"HeavySlotEtaMinutes={eta} " in done.stdout, done.stdout
    assert _stub_calls(box) == [] and not box["marker"].exists()


@pytest.mark.parametrize("eta, arg", [("15", "15m"), ("14.99", "14.99m"), ("0.5", "0.5m")])
def test_command_mode_passes_a_fractional_eta_through_unrounded(box, eta, arg) -> None:
    done = _heavy(box, "run", ["-HeavySlotClass", "exclusive-short", "-HeavySlotEtaMinutes", eta, "-Command", "cmd /c exit 0"])
    assert done.returncode == 0, done.stdout + done.stderr
    [call] = _stub_calls(box)
    assert call["argv"][call["argv"].index("--eta") + 1] == arg


@pytest.mark.parametrize("option, value", [
    ("HeavySlotEtaMinutes", "10080.49"), ("HeavySlotWaitMinutes", "10080.49"), ("HeavySlotWaitMinutes", "-0.49"), ("HeavySlotEtaMinutes", "-0.49"),
])
def test_command_mode_refuses_a_shared_minutes_value_that_integer_binding_used_to_round_into_range(box, option, value) -> None:
    # A3 (pre-existing sibling, same binding): 10080.49 bound as 10080 and -0.49 as 0, skipping the 0..10080 refusal.
    done = _heavy(box, "run", [f"-{option}", value, "-Command", _marker_command(box)])
    assert done.returncode == 2, done.stdout + done.stderr
    assert "BUILD_HEAVY_SLOT_REFUSED label=build reason=invalid-option" in done.stdout, done.stdout
    assert _stub_calls(box) == [] and not box["marker"].exists()


def test_an_exclusive_short_eta_that_formats_as_zero_is_refused(box) -> None:
    # Precision note of the same pass: 1e-12 is above 0 but goes to heavy-slot as '0m'; exclusive-short needs 0 < eta as SENT.
    done = _class_attempt(box, "$opts.HeavySlotClass = 'exclusive-short'; $opts.HeavySlotEtaMinutes = 1e-12\n")
    assert done.returncode == 2, done.stdout + done.stderr
    assert "BUILD_HEAVY_SLOT_REFUSED label=build reason=invalid-option" in done.stdout, done.stdout
    assert _stub_calls(box) == [] and not box["marker"].exists()


# Adversary db7a9734, A1/A2: the durations were judged after the fail-open returns too, and a [double] parameter lets NaN and 1e100 reach them.


@pytest.mark.parametrize("args", [
    ["-HeavySlotEtaMinutes", "NaN"], ["-HeavySlotWaitMinutes", "NaN"],
    ["-HeavySlotEtaMinutes", "1e100"], ["-HeavySlotWaitMinutes", "1e100"],
    ["-HeavySlotEtaMinutes", "-1"], ["-HeavySlotWaitMinutes", "10081"],
    ["-HeavySlotClass", "exclusive-short", "-HeavySlotEtaMinutes", "NaN"],
    ["-HeavySlotClass", "exclusive-short", "-HeavySlotEtaMinutes", "1e-12"],
], ids=lambda a: " ".join(a))
def test_a_duration_heavy_slot_cannot_hold_is_refused_on_a_host_without_heavy_slot_too(box, args) -> None:
    # The shim is absent, so every fail-open return of Enter-HeavySlot is reachable: the build would run WITHOUT the slot on a figure heavy-slot
    # (or the guard's own range) would have refused. The durations are judged before the shim is looked for, like the deadline and the class.
    done = _heavy(box, "run", [*args, "-Command", _marker_command(box)], shim=NO_HEAVY_SLOT)
    assert done.returncode == 2, done.stdout + done.stderr
    assert "BUILD_HEAVY_SLOT_REFUSED label=build reason=invalid-option" in done.stdout, done.stdout
    assert not box["marker"].exists(), "the build action never ran"
    assert _stub_calls(box) == []


def test_a_valid_exclusive_short_request_on_a_host_without_heavy_slot_still_fails_open(box) -> None:
    # The refusal is for what is WRONG with the request; a good one on a host without heavy-slot keeps today's fail-open (one WARN, builds).
    done = _heavy(box, "run", ["-HeavySlotClass", "exclusive-short", "-HeavySlotEtaMinutes", "12", "-Command", _marker_command(box)], shim=NO_HEAVY_SLOT)
    assert done.returncode == 0, done.stdout + done.stderr
    assert "HEAVY_SLOT_WARN" in done.stderr and "fail open" in done.stderr, done.stderr
    assert box["marker"].exists()
    assert "BUILD_HEAVY_SLOT_CLASS" not in done.stdout, "no heavy-slot was started, so there is no class to name"


# --- BUILD-SLOT-SCALE-TO-HOST-1 r6 (sol r6 B1..B4) ----------------------------------------------------------------------------
# B1 concurrent admissions over-commit memory; B2 a nested exclusive-short is sized as a whole machine; B3 a missing-shim inherited holder is
# trusted without proof; B4 the numbered-lock scan is not bounded by the admission deadline.


def _proc_start_iso(pid: int) -> str:
    probe = _ps(["-Command", f"(Get-Process -Id {pid}).StartTime.ToUniversalTime().ToString('o')"])
    assert probe.returncode == 0, probe.stderr
    return probe.stdout.strip()


def _now_ticks() -> int:
    return 621355968000000000 + int(time.time() * 10_000_000)


def _seed_reserved(path: Path, owner_pid: int, start_ticks: int, slots: int, reserve_gb: float, admitted_ago_s: float) -> None:
    path.write_text(json.dumps({"ownerPid": owner_pid, "startTicks": start_ticks, "startUtc": "test", "expiresTicks": _now_ticks() + 60 * 60 * 10_000_000,
                                "label": "seeded-slot", "host": "test", "slots": slots, "reserveGB": reserve_gb,
                                "admittedTicks": _now_ticks() - int(admitted_ago_s * 10_000_000)}), encoding="ascii")


@pytest.mark.parametrize("override", [[], ["-BuildSlots", "8"]], ids=["computed-n", "override-8"])
@pytest.mark.parametrize("memory, holder_reserve, admitted_ago, refused", [
    ({"freePhysGB": 13, "freeCommitGB": 60}, 12.5, 5, True),      # sol B1: A planned -j5 (12.5 GB) against 46 GB, B now sees 13 GB: 17.5 GB planned
    ({"freePhysGB": 13, "freeCommitGB": 9}, 5.0, 5, True),         # sol B1: two -j2 builds budget 10 GB against 9 GB of free commit
    ({"freePhysGB": 13, "freeCommitGB": 60}, 5.0, 5, False),       # two -j2 builds, 10 GB planned against 13 GB: admitted
    ({"freePhysGB": 13, "freeCommitGB": 60}, 12.5, 600, False),    # past the 180 s ramp window the holder's use is in the sample: admitted
])
def test_r6_sol_b1_a_second_admission_counts_what_a_recent_holder_has_still_to_allocate(box, memory, holder_reserve, admitted_ago, refused, override) -> None:
    holder, ticks = _live_holder()
    try:
        _seed_reserved(_slot_lock(box, 1), holder.pid, ticks, 3, holder_reserve, admitted_ago)
        done = _guard(box, [memory], [], [*_private_mutex(box), "-DeadlineMinutes", "0.03", *override], ["-Command", "cmd /c exit 0"],
                      env_extra={"MLV_BUILD_SLOTS": None})
        if refused:
            assert done.returncode == 3 and "BUILD_SLOT_BUSY" in done.stdout and "memory-committed" in done.stdout, done.stdout + done.stderr
            assert not _slot_lock(box, 2).exists()
        else:
            assert done.returncode == 0, done.stdout + done.stderr
    finally:
        holder.kill()
        holder.wait()


def test_r6_sol_b1_the_admitted_record_carries_the_planned_memory(box) -> None:
    # The record a build writes is what a later admission reads: reserveGB is jobs x per-job GB of its own admission sample.
    done = _guard(box, [{"freePhysGB": 13, "freeCommitGB": 60}], [], [*_private_mutex(box)],
                  ["-Command", f"Get-Content -Raw -LiteralPath '{_slot_lock(box, 1)}'"], env_extra={"MLV_BUILD_SLOTS": "2"})
    assert done.returncode == 0, done.stdout + done.stderr
    rec = json.loads(next(l for l in done.stdout.splitlines() if l.startswith("{")))
    assert rec["reserveGB"] == 5.0 and rec["admittedTicks"] > 0 and rec["slots"] == 2, rec


def _scan_stall_run(box, stall_ms: int, deadline_minutes: float):
    started = time.monotonic()
    done = _heavy(box, "run", [*_private_mutex(box), "-DeadlineMinutes", str(deadline_minutes), "-PollSeconds", "0.2", "-Command", "cmd /c exit 0"],
                  extra={"MLV_BUILD_GUARD_TEST_SCAN_STALL": f"build-slot-8.lock={stall_ms}"}, memory=BIG_MEMORY)
    return done, time.monotonic() - started


@pytest.mark.parametrize("stall_ms, deadline_minutes", [(6000, 0.01), (6000, 0.03), (12000, 0.01), (12000, 0.03)])
def test_r6_sol_b4_a_stalled_numbered_lock_read_gives_both_holds_back_at_the_deadline(box, stall_ms, deadline_minutes) -> None:
    # TIMING_SWEEP: the stall (6 s, 12 s: the bound must not scale with it) x the deadline (0.6 s, 1.8 s). The guard's own waitedSec is the
    # measure: a bounded scan returns by the deadline plus a runspace start, an unbounded one waits the stall out.
    done, wall = _scan_stall_run(box, stall_ms, deadline_minutes)
    assert done.returncode == 3 and "BUILD_SLOT_BUSY" in done.stdout and "scan-timeout" in done.stdout, done.stdout + done.stderr
    waited = int(re.search(r"waitedSec=(\d+)", done.stdout).group(1))
    assert waited <= math.ceil(deadline_minutes * 60) + 2 < stall_ms / 1000, (waited, done.stdout)
    # Both holds are back: the machine heavy slot (the stub that stands for it ended) and the local one (no slot file, a second guard admits).
    [call] = _stub_calls(box)
    assert call["childEnd"] is not None or call["childStart"] is None, call
    assert not any(_slot_lock(box, k).exists() for k in range(1, 9))
    again = _heavy(box, "run", [*_private_mutex(box), "-DeadlineMinutes", "0.5", "-Command", "cmd /c exit 0"], memory=BIG_MEMORY)
    assert again.returncode == 0, again.stdout + again.stderr


def test_r6_sol_b4_the_scan_budget_is_what_is_left_of_the_deadline(tmp_path) -> None:
    # TIMING_SWEEP: -100 ms .. +1000 ms around the deadline in 25 ms steps (pure, a fixed clock): 0 once passed, never more than the time left
    # rounded up, and no deadline is no bound.
    probe = (f". '{GUARD}' -Library\n$now = [DateTime]::new(2026, 12, 5, 12, 0, 0, [DateTimeKind]::Utc)\n"
             "foreach ($ms in -100..1000) { if ($ms % 25 -ne 0) { continue }\n"
             "  $b = Resolve-BuildGuardScanBudgetMs -DeadlineUtc $now.AddMilliseconds($ms) -NowUtc $now\n"
             "  Write-Output ('{0}={1}' -f $ms, $b) }\n"
             "Write-Output ('none=' + [string]($null -eq (Resolve-BuildGuardScanBudgetMs -DeadlineUtc $null -NowUtc $now)))\n")
    done = _ps(["-Command", probe])
    assert done.returncode == 0, done.stdout + done.stderr
    got = dict(l.split("=") for l in done.stdout.split())
    points = [k for k in got if k != "none"]
    assert len(points) == 45 and got["none"] == "True", got
    for k in points:
        assert int(got[k]) == max(0, int(k)), (k, got[k])


# B2: a nested exclusive-short under a verified ancestor shared slot is that ONE shared slot, sized as one of the canonical count.
def _nested_driver(box, class_args: str, no_slot: bool = False):
    held_dir = box["dir"] / "held"
    held_dir.mkdir(exist_ok=True)
    start = _proc_start_iso(os.getpid())
    _write_json(held_dir / "t-3.json", {"ticket": "t-3", "pid": os.getpid(), "pidStart": start, "slotName": "Global\\HeavySlot", "slotCount": 3, "slots": [2]})
    big = _write_json(box["dir"] / "big-memory.json", BIG_MEMORY)
    return _library_driver(
        box,
        f"$script:HeavySlotHeldDir = '{held_dir}'\n$opts.MemoryProbeFile = '{big}'\n{class_args}\n"
        f"Invoke-BuildGuard -Label 'build' -Options $opts {'-NoSlot ' if no_slot else ''}-Action {{ param($Jobs) Write-Output \"built=$Jobs\" }}\n",
        str(box["lock"]),
        extra={**_reg(user="3"), "MLV_BUILD_SLOTS": None, "STUB_HEAVY_SLOT_MODE": "passthrough", "HEAVY_SLOT_HELD": f"t-3:{os.getpid()}",
               "HEAVY_SLOT_HELD_START": start, "HEAVY_SLOT_HELD_NAME": "Global\\HeavySlot"},
    )


@pytest.mark.parametrize("no_slot", [False, True], ids=["passthrough-lease", "no-slot"])
def test_r6_sol_b2_a_nested_exclusive_short_is_sized_from_the_inherited_shared_slot(box, no_slot) -> None:
    done = _nested_driver(box, "$opts.HeavySlotClass = 'exclusive-short'; $opts.HeavySlotEtaMinutes = 12", no_slot)
    assert done.returncode == 0, done.stdout + done.stderr
    line = _admitted_line(done)
    assert " slots=3 slotBasis=heavy-slot-count:3:user+computed " in line + " " and "jobs=5 " in line, line + done.stderr
    assert "heavy-slot-whole" not in line, line
    assert "ancestor's one shared slot" in done.stderr, done.stderr
    if not no_slot:
        [call] = _stub_calls(box)
        assert call["slotEnv"]["held"] == f"t-3:{os.getpid()}", "the ancestor's holder was passed through, not replaced"


def test_r6_sol_b2_sibling_a_shared_request_under_the_same_ancestor_is_unchanged(box) -> None:
    done = _nested_driver(box, "$opts.HeavySlotClass = 'shared'")
    assert done.returncode == 0, done.stdout + done.stderr
    assert " slots=3 slotBasis=heavy-slot-count:3:user+computed " in _admitted_line(done) + " " and "jobs=5 " in _admitted_line(done), _admitted_line(done)


# B3: with no shim nothing verifies an inherited holder, so the guard does: ticket and pid of the record, a running pid from the recorded
# start, HEAVY_SLOT_HELD_START, and a process that descends from it.
@pytest.mark.parametrize("case", ["other-pid", "other-ticket", "pid-reuse", "not-an-ancestor", "held-start-disagrees", "no-pid-start", "pid-field-array"])
def test_r6_sol_b3_a_missing_shim_trusts_an_inherited_holder_only_when_the_guard_can_prove_it(box, case) -> None:
    held_dir = box["dir"] / "held"
    held_dir.mkdir()
    me = os.getpid()
    start = _proc_start_iso(me)
    rec = {"ticket": "t-3", "pid": me, "pidStart": start, "slotName": "Global\\HeavySlot", "slotCount": 3, "slots": [2]}
    held_pid, held_start = me, start
    stranger = None
    try:
        if case == "other-pid":
            rec["pid"] = 2147483647
        elif case == "other-ticket":
            rec["ticket"] = "t-9"
        elif case == "pid-reuse":
            rec["pidStart"] = "2020-01-01T00:00:00.0000000Z"
        elif case == "not-an-ancestor":
            stranger, _ = _live_holder()
            held_pid = rec["pid"] = stranger.pid
            held_start = rec["pidStart"] = _proc_start_iso(stranger.pid)
        elif case == "held-start-disagrees":
            held_start = "2020-01-01T00:00:00.0000000Z"
        elif case == "no-pid-start":
            del rec["pidStart"]
        elif case == "pid-field-array":
            rec["pid"] = [me]
        _write_json(held_dir / "t-3.json", rec)
        big = _write_json(box["dir"] / "big-memory.json", BIG_MEMORY)
        done = _library_driver(
            box,
            f"$script:HeavySlotHeldDir = '{held_dir}'\n$opts.MemoryProbeFile = '{big}'\n"
            "Invoke-BuildGuard -Label 'build' -Options $opts -Action { param($Jobs) Write-Output \"built=$Jobs\" }\n",
            str(box["lock"]),
            extra={**_reg(user="3"), "MLV_BUILD_SLOTS": None, "MLV_HEAVY_SLOT_CMD": str(NO_HEAVY_SLOT), "HEAVY_SLOT_HELD": f"t-3:{held_pid}",
                   "HEAVY_SLOT_HELD_START": held_start},
        )
        assert done.returncode == 0, done.stdout + done.stderr
        line = _admitted_line(done)
        assert " slots=4 slotBasis=computed " in line + " ", (case, line)
        assert "is not a canonical holder" in done.stderr and "the heavy-slot count does not cap N" in done.stderr, done.stderr
        reason = {"other-pid": "names ticket 't-3' pid '2147483647'", "other-ticket": "names ticket 't-9'", "pid-reuse": "(pid reuse)",
                  "not-an-ancestor": "does not descend from holder pid", "held-start-disagrees": "HEAVY_SLOT_HELD_START disagrees",
                  "no-pid-start": "no readable pid start time", "pid-field-array": "pid '<not-a-scalar>'"}[case]
        assert reason in done.stderr, (case, done.stderr)
    finally:
        if stranger:
            stranger.kill()
            stranger.wait()


# --- BUILD-SLOT-SCALE-TO-HOST-1 r7: the reason for the card, end to end on the stub ---------------------------------------------
# 2026-12-29: 29 tickets waited while heavy slots 1 and 2 were idle, because master's guard strips HEAVY_SLOT_COUNT and so asks heavy-slot
# for slot 0 only, while a test batch asks for any of 3. Three real contenders here: a test batch and a build hold two of the three slots,
# and a second build asks. The stub's `slots` mode is heavy-slot's rule (any one free slot below the caller's own count), on files.


def _wait_for(path: Path, procs: list, seconds: float = 90) -> None:
    deadline = time.monotonic() + seconds
    while not path.exists():
        ended = [p.communicate(timeout=30) for p in procs if p.poll() is not None]
        assert not ended, (path.name, ended)
        assert time.monotonic() < deadline, f"{path.name} was not written within {seconds} s"
        time.sleep(0.05)


def _hold_until(entered: Path, release: Path) -> str:
    return (f"Set-Content -LiteralPath '{entered}' -Value ok -Encoding ascii; $d = (Get-Date).AddSeconds(200); "
            f"while (-not (Test-Path -LiteralPath '{release}') -and (Get-Date) -lt $d) {{ Start-Sleep -Milliseconds 50 }}")


@pytest.mark.parametrize("free, commit, refused", [
    (40, 60, ""),                       # both builds plan -j5 (12.5 GB each): 25 GB fits 40 GB free and 60 GB commit
    (13, 60, "memory-committed"),       # 12.5 GB planned by the first plus 5 GB (-j2) for this one, against 13 GB free
    (40, 20, "memory-committed"),       # 25 GB planned against 20 GB of free commit
    (5.9, 60, "BUILD_MEM_REFUSED"),     # below the memory floor on its own
], ids=["admitted", "physical-committed", "commit-committed", "below-floor"])
def test_r7_a_second_build_enters_beside_a_test_batch_and_a_build_at_a_host_count_of_3_unless_memory_says_no(box, free, commit, refused) -> None:
    d = box["dir"]
    mutex = f"Local\\MLV-BuildGuardTest-r7-{os.getpid()}-{time.time_ns()}"
    table = _write_json(d / "table.json", [])
    big = _write_json(d / "memory-1.json", [{"freePhysGB": 46, "freeCommitGB": 60}])
    second_mem = _write_json(d / "memory-2.json", [{"freePhysGB": free, "freeCommitGB": commit}])
    stub_env = {**_reg(user="3"), "MLV_BUILD_SLOTS": None, "MLV_HEAVY_SLOT_CMD": str(HEAVY_STUB), "STUB_HEAVY_SLOT_MODE": "slots",
                "STUB_HEAVY_SLOT_DIR": str(d), "STUB_HEAVY_SLOT_LOG": str(d / "stub.log"), "HEAVY_SLOT_COUNT": "3"}
    # Master's list of accepted pins (HEAVY-SLOT-BUILD-GUARD-DUAL-PIN-1) and the slot count meet in one launch: the stub's sha is the second pin.
    opts = ["-HeavySlotSha256", f"{'0' * 64},{_stub_sha()}", "-HeavySlotWaitMinutes", "0.5"]
    procs = []
    try:
        batch = subprocess.Popen(
            [PWSH, "-NoLogo", "-NoProfile", "-NonInteractive", "-File", str(HEAVY_STUB_DIR / "heavy-slot.ps1"), "run", "--class", "shared",
             "--label", "mlv:batch:pytest", "--wait", "1m", "--exit-file", str(d / "batch.exit.json"), "--",
             PWSH, "-NoProfile", "-NonInteractive", "-Command", _hold_until(d / "batch-in.txt", d / "batch-out.txt")],
            stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, env=_env(extra=stub_env))
        procs.append(batch)
        _wait_for(d / "batch-in.txt", procs)
        first = _start_guard(box, _hold_until(d / "first-in.txt", d / "first-out.txt"), mutex, big, table, ["-DeadlineMinutes", "1", *opts], stub_env)
        procs.append(first)
        _wait_for(d / "first-in.txt", procs)
        assert _slot_lock(box, 1).exists()
        second = _start_guard(box, _hold_until(d / "second-in.txt", d / "second-out.txt"), mutex, second_mem, table,
                              ["-DeadlineMinutes", "0.1" if refused else "1", *opts], stub_env)
        if refused:
            out, err = second.communicate(timeout=120)
            assert second.returncode == 3 and refused in out, out + err
            assert not (d / "second-in.txt").exists(), "the refused build never ran"
        else:
            procs.append(second)
            _wait_for(d / "second-in.txt", procs)
            assert _slot_lock(box, 1).exists() and _slot_lock(box, 2).exists(), "two builds at once, each in its own build slot"
            (d / "second-out.txt").write_text("go", encoding="ascii")
            out, err = second.communicate(timeout=120)
            assert second.returncode == 0, out + err
            assert " slots=3 slotBasis=heavy-slot-count:3:user+computed slotIndex=2" in err, err
        # The second build gave both of its holds back while the first build and the batch still run.
        assert batch.poll() is None and first.poll() is None
        assert _slot_lock(box, 1).exists() and not _slot_lock(box, 2).exists()
        with open(d / "slot-2.lock", "r+b"):
            pass
        (d / "first-out.txt").write_text("go", encoding="ascii")
        out, err = first.communicate(timeout=120)
        assert first.returncode == 0, out + err
        (d / "batch-out.txt").write_text("go", encoding="ascii")
        out, err = batch.communicate(timeout=120)
        assert batch.returncode == 0, out + err
    finally:
        for p in procs:
            if p.poll() is None:
                p.kill()
                p.wait()
    calls = _stub_calls(box)
    assert {(c["argv"][c["argv"].index("--label") + 1].split(":")[-1], c["slot"]) for c in calls} == {("pytest", 0), ("build", 1), ("build", 2)}, calls
    builds = [c for c in calls if c["slot"] > 0]
    assert all(c["slotEnv"]["count"] == "3" and c["expectSha"] == _stub_sha() for c in builds), builds
    assert not _slot_lock(box, 1).exists() and not box["lock"].exists()
