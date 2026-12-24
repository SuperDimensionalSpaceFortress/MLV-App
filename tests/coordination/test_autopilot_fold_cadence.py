"""Contract tests for the tracked fold-cadence verdict step (DOCTRINE-FOLD-CADENCE-1).

tools/coordination/autopilot/fold-cadence.ps1 prices the doctrine fold debt (it binds
`doctrine_recall.py --fold-debt`) and says whether a fold lane is due:

    dueFold = owedCount > 0 AND usageLevel == 'ok' AND (now - lastFold) >= 6 h

Every scenario here runs against a fake recall script and throwaway files under a temp dir;
the real bus, the real last-seen.json and the real fleet-runs root are never named. The rule is
tested as a pure function by dot-sourcing the script; the step is tested end to end through
`pwsh -File`, where every verdict, failures included, must exit 0.
"""
import calendar
import json
import os
import shutil
import subprocess
import tempfile
import textwrap
import time
import unittest
from pathlib import Path


ROOT = Path(__file__).resolve().parents[2]
SCRIPT = ROOT / 'tools' / 'coordination' / 'autopilot' / 'fold-cadence.ps1'

PWSH = ['pwsh.exe', '-NoLogo', '-NoProfile', '-NonInteractive', '-ExecutionPolicy', 'Bypass']
NOW = '2026-10-10T12:00:00Z'
SHA = '1342569e280ce747df9af4541bdf636f96697625'
# Two owed commits: 13.26 h and 8.47 h before NOW (offsets exercise the UTC conversion).
OLD_COMMIT = '2026-10-09T17:44:31-05:00'
NEW_COMMIT = '2026-10-09T22:31:52-05:00'
LONG_AGO = '2026-10-09T00:00:00Z'


def commit(sha, when):
    return {'sha': sha, 'date': when, 'files': ['TRAPS.md'], 'subject': 'fixture'}


class CadenceWorld(unittest.TestCase):
    def setUp(self):
        self.tmp = Path(tempfile.mkdtemp(prefix='fold-cadence-test-'))
        self.addCleanup(shutil.rmtree, self.tmp, True)
        self.out = self.tmp / 'verdict.json'
        self.last_seen = self.tmp / 'last-seen.json'
        self.last_seen.write_text(json.dumps({'project': 'mlv-app', 'lastSeen': SHA, 'lastSeenAt': '2026-10-09T22:44:17.837Z'}),
                                  encoding='utf-8')
        self.argv_log = self.tmp / 'argv.json'
        self.scratch_tmp = self.tmp / 'scratch-tmp'   # TEMP of the step: its redirect files must not outlive it
        self.scratch_tmp.mkdir()

    def fake_recall(self, body, name='fake_recall.py'):
        path = self.tmp / name
        path.write_text('import json, sys\n'
                        f'open({str(self.argv_log)!r}, "w").write(json.dumps(sys.argv[1:]))\n'
                        + textwrap.dedent(body), encoding='utf-8')
        return path

    def fake_debt(self, commits):
        payload = {'count': len(commits), 'commits': commits}
        return self.fake_recall(f'print({json.dumps(payload)!r})\n')

    def step(self, recall, *extra, last_seen=True, usage='ok', last_fold=LONG_AGO, deadline=30, output=True):
        """Run fold-cadence.ps1 through -File; returns (exit code, verdict object or None, stdout)."""
        args = ['-DeadlineSec', str(deadline), '-UsageLevel', usage, '-NowUtc', NOW, '-RecallScript', str(recall)]
        if last_seen is True:
            args += ['-LastSeenPath', str(self.last_seen)]
        elif last_seen:
            args += ['-LastSeenPath', str(last_seen)]
        if last_fold:
            args += ['-LastFoldUtc', last_fold]
        if output:
            args += ['-OutputPath', str(self.out)]
        env = dict(os.environ, TEMP=str(self.scratch_tmp), TMP=str(self.scratch_tmp))
        r = subprocess.run(PWSH + ['-File', str(SCRIPT), *args, *extra], text=True, capture_output=True, env=env)
        verdict = json.loads(self.out.read_text(encoding='utf-8')) if output and self.out.exists() else None
        return r.returncode, verdict, r.stdout


class DecisionRuleTests(unittest.TestCase):
    """The rule as a pure function: dot-source the script and call Get-FoldCadenceDecision."""

    def decide(self, cases):
        calls = '; '.join(
            f"$r = Get-FoldCadenceDecision -OwedCount {owed} -UsageLevel '{usage}' -LastFoldUtc {last!r} "
            f"-NowUtc ([datetime]'{NOW}').ToUniversalTime() -MinFoldIntervalHours {hours}; "
            "$o += ,@($r.DueFold, $r.Reason)"
            for owed, usage, last, hours in cases)
        cmd = f". '{SCRIPT}'; $o = @(); {calls}; ConvertTo-Json -InputObject $o -Compress -Depth 4"
        r = subprocess.run(PWSH + ['-Command', cmd], text=True, capture_output=True)
        self.assertEqual(r.returncode, 0, r.stderr)
        return json.loads(r.stdout.strip().splitlines()[-1])

    def test_rule_table(self):
        cases = [
            # owed, usage, last fold, interval hours  ->  due, reason
            ((3, 'ok', '2026-10-09T00:00:00Z', 6), (True, 'due')),
            ((1, 'ok', '2026-10-10T06:00:00Z', 6), (True, 'due')),        # exactly 6 h: due
            ((0, 'ok', '2026-10-09T00:00:00Z', 6), (False, 'no-owed')),
            ((3, 'hold', '2026-10-09T00:00:00Z', 6), (False, 'usage-hold')),
            ((3, 'prep', '2026-10-09T00:00:00Z', 6), (False, 'usage-prep')),
            ((3, '', '2026-10-09T00:00:00Z', 6), (False, 'usage-unknown')),
            ((3, 'ok', '2026-10-10T06:00:01Z', 6), (False, 'fold-recent')),  # 1 s short of 6 h
            ((3, 'ok', '2026-10-10T11:00:00Z', 6), (False, 'fold-recent')),
            ((3, 'ok', '2026-10-10T11:00:00Z', 0.5), (True, 'due')),       # the interval is a parameter
            ((3, 'OK', '2026-10-09T00:00:00Z', 6), (True, 'due')),         # level is case-insensitive
            ((3, 'ok', '', 6), (True, 'due')),                              # no fold ever recorded
            (('$null', 'ok', '2026-10-09T00:00:00Z', 6), (False, 'owed-unknown')),
        ]
        got = self.decide([c for c, _ in cases])
        for (case, want), have in zip(cases, got):
            with self.subTest(case=case):
                self.assertEqual((have[0], have[1]), want)


class FoldCadenceStepTests(CadenceWorld):
    def test_owed_ok_usage_old_fold_is_due(self):
        code, v, stdout = self.step(self.fake_debt([commit('a' * 40, OLD_COMMIT), commit('b' * 40, NEW_COMMIT)]))
        self.assertEqual(code, 0)
        self.assertEqual(v['schema'], 'mlv-app/fold-cadence/v1')
        self.assertIs(v['dueFold'], True)
        self.assertEqual(v['reason'], 'due')
        self.assertEqual(v['owedCount'], 2)
        self.assertEqual(v['oldestOwedCommitUtc'][:19], '2026-10-09T22:44:31')
        self.assertAlmostEqual(v['oldestOwedAgeHours'], 13.26, places=2)
        self.assertEqual(v['ackedSha'], SHA)
        self.assertEqual(v['ackedAtUtc'][:19], '2026-10-09T22:44:17')
        self.assertEqual(v['lastFoldUtc'][:19], '2026-10-09T00:00:00')
        self.assertEqual(v['evaluatedAtUtc'][:19], '2026-10-10T12:00:00')
        self.assertGreaterEqual(v['elapsedSec'], 0)
        self.assertEqual(sorted(v), sorted([
            'schema', 'meterState', 'consecutiveUnknown', 'recallOutcome', 'recallAttempts', 'recallStderr', 'unknownReason',
            'owedCount', 'oldestOwedCommitUtc', 'oldestOwedAgeHours', 'busFetch', 'ackedSha', 'ackedAtUtc', 'lastFoldUtc',
            'lastFoldAgeHours', 'dueFold', 'reason', 'evaluatedAtUtc', 'elapsedSec']))
        # The step also returns the verdict to its caller.
        self.assertIn('dueFold', stdout)

    def test_cursor_and_deadline_are_passed_to_the_recall_tool(self):
        self.step(self.fake_debt([commit('a' * 40, OLD_COMMIT)]), '-Bus', str(self.tmp))
        argv = json.loads(self.argv_log.read_text(encoding='utf-8'))
        self.assertIn('--fold-debt', argv)
        self.assertEqual(argv[argv.index('--since') + 1], SHA)
        self.assertEqual(argv[argv.index('--bus') + 1], str(self.tmp))
        self.assertLessEqual(float(argv[argv.index('--git-timeout') + 1]), 10.0)
        # DOCTRINE-BUS-CLONE-CURRENT-1: the recall tool fetches first; its fetch gets a slice of the deadline, never more than 30 s.
        self.assertLessEqual(float(argv[argv.index('--fetch-timeout') + 1]), 30.0)
        self.assertLess(float(argv[argv.index('--fetch-timeout') + 1]) + float(argv[argv.index('--git-timeout') + 1]), 30)

    def test_the_recall_tools_fetch_status_is_carried_into_the_verdict(self):
        payload = {'count': 1, 'commits': [commit('a' * 40, OLD_COMMIT)], 'fetch': 'FETCH_FAILED timeout after 12 s'}
        code, v, _ = self.step(self.fake_recall(f'print({json.dumps(payload)!r})\n'))
        self.assertEqual((code, v['busFetch'], v['dueFold']), (0, 'FETCH_FAILED timeout after 12 s', True))
        code, v, _ = self.step(self.fake_debt([commit('a' * 40, OLD_COMMIT)]))  # a recall that reports nothing: unknown, not ok
        self.assertIsNone(v['busFetch'])

    def test_no_owed_is_not_due(self):
        code, v, _ = self.step(self.fake_debt([]))
        self.assertEqual(code, 0)
        self.assertIs(v['dueFold'], False)
        self.assertEqual(v['reason'], 'no-owed')
        self.assertEqual(v['owedCount'], 0)
        self.assertIsNone(v['oldestOwedCommitUtc'])
        self.assertIsNone(v['oldestOwedAgeHours'])

    def test_usage_hold_is_not_due(self):
        for level in ('hold', 'prep'):
            with self.subTest(level=level):
                code, v, _ = self.step(self.fake_debt([commit('a' * 40, OLD_COMMIT)]), usage=level)
                self.assertEqual(code, 0)
                self.assertIs(v['dueFold'], False)
                self.assertEqual(v['reason'], f'usage-{level}')
                self.assertEqual(v['owedCount'], 1)

    def test_fold_within_six_hours_is_not_due(self):
        code, v, _ = self.step(self.fake_debt([commit('a' * 40, OLD_COMMIT)]), last_fold='2026-10-10T07:00:00Z')
        self.assertEqual(code, 0)
        self.assertIs(v['dueFold'], False)
        self.assertEqual(v['reason'], 'fold-recent')
        self.assertAlmostEqual(v['lastFoldAgeHours'], 5.0, places=2)

    def test_min_interval_is_a_parameter(self):
        code, v, _ = self.step(self.fake_debt([commit('a' * 40, OLD_COMMIT)]), '-MinFoldIntervalHours', '4',
                               last_fold='2026-10-10T07:00:00Z')
        self.assertEqual(code, 0)
        self.assertIs(v['dueFold'], True)

    def test_timeout_is_a_typed_verdict_and_the_child_is_killed(self):
        pid_file = self.tmp / 'pid.txt'
        recall = self.fake_recall(f'import os, time\nopen({str(pid_file)!r}, "a").write(str(os.getpid()) + "\\n")\ntime.sleep(120)\n')
        started = time.monotonic()
        code, v, _ = self.step(recall, '-RetryDeadlineSec', '3', deadline=5)
        wall = time.monotonic() - started
        self.assertEqual(code, 0)
        self.assertIs(v['dueFold'], False)
        self.assertEqual(v['reason'], 'timeout')
        self.assertEqual(v['recallOutcome'], 'timeout')
        self.assertIsNone(v['owedCount'])
        self.assertLess(wall, 40, 'the deadline did not bound the step')
        self.assertLess(v['elapsedSec'], 25)
        # A timeout is retried once with the retry budget, and every child tree is killed (none left sleeping to the end).
        self.assertEqual([a['outcome'] for a in v['recallAttempts']], ['timeout', 'timeout'])
        pids = pid_file.read_text(encoding='utf-8').split()
        self.assertGreaterEqual(len(pids), 1)   # a loaded host may not get the second python far enough to record its pid
        for pid in pids:
            for _ in range(20):
                alive = pid in subprocess.run(['tasklist', '/FI', f'PID eq {pid}', '/NH'], text=True, capture_output=True).stdout
                if not alive:
                    break
                time.sleep(0.25)
            self.assertFalse(alive, f'recall child {pid} survived the deadline')

    def test_missing_last_seen_is_typed(self):
        code, v, _ = self.step(self.fake_debt([commit('a' * 40, OLD_COMMIT)]), last_seen=str(self.tmp / 'absent.json'))
        self.assertEqual(code, 0)
        self.assertIs(v['dueFold'], False)
        self.assertEqual(v['reason'], 'last-seen-missing')
        self.assertFalse(self.argv_log.exists(), 'the recall tool must not run without a cursor')

    def test_no_last_seen_parameter_is_typed(self):
        code, v, _ = self.step(self.fake_debt([commit('a' * 40, OLD_COMMIT)]), last_seen=False)
        self.assertEqual(code, 0)
        self.assertEqual(v['reason'], 'last-seen-missing')
        self.assertIs(v['dueFold'], False)

    def test_unreadable_and_shaless_last_seen_are_typed(self):
        recall = self.fake_debt([commit('a' * 40, OLD_COMMIT)])
        cases = [('{not json', 'last-seen-unreadable'), ('[]', 'last-seen-unreadable'),
                 (json.dumps({'project': 'mlv-app'}), 'last-seen-no-sha'),
                 (json.dumps({'lastSeen': 'not-a-sha'}), 'last-seen-no-sha')]
        for text, reason in cases:
            with self.subTest(reason=reason, text=text):
                self.last_seen.write_text(text, encoding='utf-8')
                code, v, _ = self.step(recall)
                self.assertEqual(code, 0)
                self.assertIs(v['dueFold'], False)
                self.assertEqual(v['reason'], reason)

    def test_recall_failures_are_typed(self):
        cases = [
            ('import sys\nsys.exit(3)\n', 'recall-unknown-sha'),
            ('import sys\nsys.exit(4)\n', 'recall-failed-exit-4'),
            ('import sys\nsys.exit(2)\n', 'recall-failed-exit-2'),
            ('print("not json at all")\n', 'recall-output-unreadable'),
            ('print("{}")\n', 'recall-output-unreadable'),
            ('raise SystemExit("boom")\n', 'recall-failed-exit-1'),
        ]
        for body, reason in cases:
            with self.subTest(reason=reason, body=body):
                code, v, _ = self.step(self.fake_recall(body))
                self.assertEqual(code, 0)
                self.assertIs(v['dueFold'], False)
                self.assertEqual(v['reason'], reason)
                self.assertEqual(v['ackedSha'], SHA)

    def test_missing_recall_script_and_launcher_are_typed(self):
        code, v, _ = self.step(self.tmp / 'no-such-recall.py')
        self.assertEqual(code, 0)
        self.assertIs(v['dueFold'], False)
        self.assertEqual(v['reason'], 'recall-failed-exit-2')
        code, v, _ = self.step(self.fake_debt([]), '-PythonCommand', 'no-such-launcher-xyz')
        self.assertEqual(code, 0)
        self.assertIs(v['dueFold'], False)
        self.assertEqual(v['reason'], 'error')

    def test_no_output_path_still_returns_the_verdict(self):
        code, v, stdout = self.step(self.fake_debt([commit('a' * 40, OLD_COMMIT)]), output=False)
        self.assertEqual(code, 0)
        self.assertIsNone(v)
        self.assertFalse(self.out.exists())
        self.assertIn('due', stdout)

    def test_unwritable_output_path_does_not_fail_the_step(self):
        blocker = self.tmp / 'blocker'
        blocker.write_text('a file where a directory is needed', encoding='utf-8')
        r = subprocess.run(PWSH + ['-File', str(SCRIPT), '-LastSeenPath', str(self.last_seen), '-NowUtc', NOW,
                                   '-RecallScript', str(self.fake_debt([])), '-OutputPath', str(blocker / 'sub' / 'v.json')],
                           text=True, capture_output=True)
        self.assertEqual(r.returncode, 0, r.stderr)

    def test_last_fold_comes_from_the_newest_fold_report_of_a_fold_run_dir(self):
        runs = self.tmp / 'fleet-runs'
        newest = runs / 'lane-DOCTRINE-FOLD-20261010-r1-20261010T0200Z'
        older = runs / 'lane-DOCTRINE-FOLD-20261009-r1-20261009T2236Z'
        cadence = runs / 'lane-DOCTRINE-FOLD-CADENCE-1-r1-20261010T1125Z'   # fold-named, but never folded
        other = runs / 'lane-SOMETHING-ELSE-r1'                              # not fold-named: never looked into
        for d in (newest, older, cadence, other):
            d.mkdir(parents=True)
        (newest / 'fold-report.md').write_text('x', encoding='utf-8')
        (older / 'fold-report.md').write_text('x', encoding='utf-8')
        (other / 'fold-note.md').write_text('x', encoding='utf-8')
        (cadence / 'summary.md').write_text('x', encoding='utf-8')
        t_new = calendar.timegm(time.strptime('2026-10-10 07:00:00', '%Y-%m-%d %H:%M:%S'))
        t_old = t_new - 86400
        t_other = t_new + 3600
        os.utime(newest / 'fold-report.md', (t_new, t_new))
        os.utime(older / 'fold-report.md', (t_old, t_old))
        os.utime(other / 'fold-note.md', (t_other, t_other))
        code, v, _ = self.step(self.fake_debt([commit('a' * 40, OLD_COMMIT)]), '-FoldRunsRoot', str(runs), last_fold=None)
        self.assertEqual(code, 0)
        self.assertEqual(v['lastFoldUtc'][:19], '2026-10-10T07:00:00')
        self.assertAlmostEqual(v['lastFoldAgeHours'], 5.0, places=2)
        self.assertIs(v['dueFold'], False)
        self.assertEqual(v['reason'], 'fold-recent')

    def test_no_fold_run_dirs_means_no_recorded_fold(self):
        runs = self.tmp / 'fleet-runs'
        (runs / 'lane-DOCTRINE-FOLD-CADENCE-1-r1').mkdir(parents=True)
        code, v, _ = self.step(self.fake_debt([commit('a' * 40, OLD_COMMIT)]), '-FoldRunsRoot', str(runs), last_fold=None)
        self.assertEqual(code, 0)
        self.assertIsNone(v['lastFoldUtc'])
        self.assertIs(v['dueFold'], True)

    def test_missing_fold_runs_root_is_not_an_error(self):
        code, v, _ = self.step(self.fake_debt([commit('a' * 40, OLD_COMMIT)]), '-FoldRunsRoot', str(self.tmp / 'nope'),
                               last_fold=None)
        self.assertEqual(code, 0)
        self.assertIs(v['dueFold'], True)

    def test_step_removes_its_redirect_files(self):
        for recall in (self.fake_debt([commit('a' * 40, OLD_COMMIT)]), self.fake_recall('import sys\nsys.exit(4)\n')):
            code, v, _ = self.step(recall)
            self.assertEqual(code, 0)
            self.assertIsNotNone(v, 'the step must have run and written its verdict')
            self.assertEqual(list(self.scratch_tmp.iterdir()), [])


class AttemptDeadlineTests(CadenceWorld):
    """The clock of one recall attempt starts before Python is looked for. A fake clock, a fake resolver and a fake child: no real wait."""

    HARNESS = r'''
$ErrorActionPreference = 'Stop'
. (Join-Path $PSScriptRoot 'tools/coordination/autopilot/fold-cadence.ps1')
function New-FoldStopwatch {
    [pscustomobject]@{ From = $global:now } | Add-Member -PassThru ScriptProperty Elapsed { [timespan]::FromMilliseconds($global:now - $this.From) }
}
function Start-Process {
    $global:now += $global:c.spawn
    $global:started = $true
    $global:gone = $global:now + $global:c.child
    [pscustomobject]@{ Handle = 0; ExitCode = 0 } | Add-Member -PassThru ScriptMethod Kill { param($tree) $global:killed = $true } |
        Add-Member -PassThru ScriptMethod WaitForExit { param($ms) $global:now += $global:pause; $global:pause = 0
            $global:longest = [math]::Max($global:longest, $ms); $rest = [math]::Max(0.0, $global:gone - $global:now)
            $global:now += [math]::Min([double]$ms, $rest); $rest -le $ms }
}
$cases = Get-Content -LiteralPath (Join-Path $PSScriptRoot 'cases.json') -Raw | ConvertFrom-Json
$rows = foreach ($case in $cases) {
    $global:c = $case; $global:now = 0.0; $global:longest = 0; $global:pause = $case.pause; $global:started = $false; $global:killed = $false
    $r = Invoke-RecallAttempt -Script 'x' -Sha 'abcd' -DeadlineSec $case.deadline -GitSec 1 -FetchSec 1
    [ordered]@{ outcome = $r.outcome; elapsed = $r.elapsedSec; started = $global:started; killed = $global:killed; longest = $global:longest; now = $global:now }
}
ConvertTo-Json -InputObject @($rows) -Compress -Depth 4
'''

    def attempts(self, cases):
        for rel, text in (('tools/coordination/autopilot/fold-cadence.ps1', SCRIPT.read_text(encoding='utf-8')),
                          ('tools/Resolve-RepoPython.ps1', "function Resolve-RepoPython { $global:now += $global:c.resolver; "
                                                           "[pscustomobject]@{ Exe = 'fake'; Lead = @() } }\n"),
                          ('harness.ps1', self.HARNESS)):
            (self.tmp / rel).parent.mkdir(parents=True, exist_ok=True)
            (self.tmp / rel).write_text(text, encoding='utf-8')
        (self.tmp / 'cases.json').write_text(json.dumps(cases), encoding='utf-8')
        r = subprocess.run(PWSH + ['-File', str(self.tmp / 'harness.ps1')], text=True, capture_output=True)
        self.assertEqual(r.returncode, 0, r.stderr)
        rows = json.loads(r.stdout.strip().splitlines()[-1])
        self.assertEqual(len(rows), len(cases))
        return rows

    def test_a_deadline_of_more_ms_than_an_int32_holds(self):
        row, = self.attempts([{'deadline': 2147484, 'resolver': 0, 'spawn': 0, 'child': 600, 'pause': 0}])
        self.assertEqual((row['outcome'], row['now'], row['killed']), ('ok', 600, False))

    def test_the_time_spent_finding_python_counts_against_the_deadline(self):
        cases = []
        for deadline in (1, 2, 45, 60):   # the smallest, a small one, the retry default, the default; all other times in ms
            limit = deadline * 1000
            step = limit // 20
            for resolver in [*range(0, limit + 6 * step, step), *(limit + d for d in (-1.25, -1, -0.75, -0.25, 0.25, 1))]:
                for spawn in (0, step, step + 0.5, limit):
                    left = max(0, limit - resolver - spawn)
                    for child in {0, max(0, left - 1), left, left + 0.25, left + 1, limit, 2 * limit}:
                        for pause in (0,) if spawn else (0, 0.25, step, limit):   # the host stops this process between the clock and the wait
                            cases.append({'deadline': deadline, 'resolver': resolver, 'spawn': spawn, 'child': child, 'pause': pause})
        rows = self.attempts(cases)
        self.assertGreater(len(cases), 1000)
        wrong = []
        for case, row in zip(cases, rows):
            limit, before, child = case['deadline'] * 1000, case['resolver'] + case['spawn'], case['child']
            start = case['resolver'] < limit      # nothing is left: no child is started at all
            waited = start and before < limit     # a process start that returns at or after the deadline is a timeout, whatever the child did
            resumed = before + case['pause']
            seen = max(before + child, resumed)   # when the exit can be seen; after the deadline it is a timeout too
            ok = row['outcome'] == 'ok'
            if not waited:
                end = (case['resolver'] if not start else before,) * 2
            elif ok:
                end = (seen, seen)
            else:   # killed within the last millisecond before the deadline; only a slice that a pause moved past it ends later
                late = resumed + int(min(limit - before, 250))
                end = (limit - 1, max(limit, late if case['pause'] else 0))
            right = (ok == (waited and seen <= limit) or waited and limit - 1 < seen <= limit,   # whole milliseconds are waited
                     row['outcome'] in ('ok', 'timeout'), row['started'] == start, row['killed'] == (start and not ok),
                     row['longest'] <= 250, end[0] <= row['now'] <= end[1], abs(row['elapsed'] - row['now'] / 1000) <= 0.0051)
            if not all(right):
                wrong.append((case, row, right))
        self.assertEqual(wrong[:3], [], f'{len(wrong)} of {len(cases)} points')


class FailClosedTests(CadenceWorld):
    """FACTORY-METERS-FAIL-CLOSED-1: an unknown debt is never read as 'nothing owed'."""

    def setUp(self):
        super().setUp()
        self.state = self.tmp / 'state' / 'fold-cadence-state.json'
        self.log = self.tmp / 'logs' / 'fold-cadence.log'

    def run_step(self, recall, *extra, **kw):
        return self.step(recall, '-StatePath', str(self.state), '-LogPath', str(self.log), *extra, **kw)

    def reset_state(self):
        shutil.rmtree(self.state.parent, True)

    def git_failure(self, text='git timed out resolving the cursor sha', name='fake_recall.py'):
        return self.fake_recall(f'import sys\nprint({text!r}, file=sys.stderr)\nsys.exit(4)\n', name)

    def test_exit_4_keeps_its_stderr_and_is_typed_git_failure(self):
        code, v, _ = self.run_step(self.git_failure())
        self.assertEqual(code, 0)
        self.assertEqual(v['recallOutcome'], 'git-failure')
        self.assertEqual(v['reason'], 'recall-failed-exit-4')
        self.assertIn('git timed out resolving the cursor sha', v['recallStderr'])
        self.assertEqual([a['exitCode'] for a in v['recallAttempts']], [4, 4])   # one retry, then it stays a failure
        self.assertEqual(list(self.scratch_tmp.iterdir()), [])
        self.assertEqual((v['meterState'], v['consecutiveUnknown'], v['dueFold']), ('UNKNOWN', 1, False))
        code, v2, _ = self.run_step(self.git_failure())
        self.assertEqual((v2['meterState'], v2['consecutiveUnknown'], v2['dueFold'], v2['reason']), ('UNKNOWN', 2, True, 'unknown-fail-closed'))
        self.assertIn('git timed out resolving the cursor sha', v2['recallStderr'])

    def test_retry_with_a_larger_budget_rescues_a_loaded_host(self):
        marker = self.tmp / 'first-attempt-done'
        payload = {'count': 1, 'commits': [commit('a' * 40, OLD_COMMIT)]}
        recall = self.fake_recall(
            'import os, sys\n'
            f'if not os.path.exists({str(marker)!r}):\n'
            f'    open({str(marker)!r}, "w").write("x")\n'
            '    print("git timed out", file=sys.stderr)\n'
            '    sys.exit(4)\n'
            f'print({json.dumps(payload)!r})\n')
        # Two unknown beats first: the second escalates (the escalation the rescue must then clear).
        failing = self.git_failure(name='failing_recall.py')
        code, u1, _ = self.run_step(failing)
        self.assertEqual((u1['consecutiveUnknown'], u1['dueFold']), (1, False))
        code, u2, _ = self.run_step(failing)
        self.assertEqual((u2['consecutiveUnknown'], u2['dueFold'], u2['reason']), (2, True, 'unknown-fail-closed'))
        code, v, _ = self.run_step(recall)
        self.assertEqual(code, 0)
        self.assertEqual(v['owedCount'], 1)
        self.assertIs(v['dueFold'], True)
        self.assertEqual(v['reason'], 'due')
        self.assertEqual(v['meterState'], 'DUE')
        self.assertEqual(v['consecutiveUnknown'], 0)
        self.assertEqual(json.loads(self.state.read_text(encoding='utf-8'))['consecutiveUnknown'], 0)
        self.assertEqual([a['outcome'] for a in v['recallAttempts']], ['git-failure', 'ok'])
        self.assertGreater(v['recallAttempts'][1]['gitTimeoutSec'], v['recallAttempts'][0]['gitTimeoutSec'])
        # FOLD-RETRY-BUDGET-MATCH-1: the retry git budget is min(-RetryGitTimeoutSec 30, half the 45 s retry deadline) = 22.5.
        self.assertEqual([a['gitTimeoutSec'] for a in v['recallAttempts']], [10, 22.5])

    def test_unknown_is_due_only_from_the_second_consecutive_beat(self):
        recall = self.git_failure()
        code, v1, _ = self.run_step(recall)
        self.assertEqual((v1['meterState'], v1['consecutiveUnknown'], v1['dueFold'], v1['reason']), ('UNKNOWN', 1, False, 'recall-failed-exit-4'))
        code, v2, _ = self.run_step(recall)
        self.assertEqual((v2['meterState'], v2['consecutiveUnknown'], v2['dueFold'], v2['reason']), ('UNKNOWN', 2, True, 'unknown-fail-closed'))
        self.assertEqual(v2['unknownReason'], 'recall-failed-exit-4')
        self.assertIsNone(v2['owedCount'])
        code, v3, _ = self.run_step(recall)
        self.assertEqual((v3['consecutiveUnknown'], v3['dueFold']), (3, True))

    def test_a_good_answer_resets_the_count(self):
        self.run_step(self.git_failure())
        code, esc, _ = self.run_step(self.git_failure())
        self.assertEqual((esc['consecutiveUnknown'], esc['dueFold']), (2, True))
        code, v, _ = self.run_step(self.fake_debt([]))
        self.assertEqual((v['meterState'], v['consecutiveUnknown'], v['dueFold'], v['reason']), ('OK', 0, False, 'no-owed'))
        state = json.loads(self.state.read_text(encoding='utf-8'))
        self.assertEqual(state['consecutiveUnknown'], 0)
        self.assertEqual(state['lastHealthyUtc'][:19], '2026-10-10T12:00:00')
        code, v, _ = self.run_step(self.git_failure())
        self.assertEqual((v['consecutiveUnknown'], v['dueFold']), (1, False))
        code, v, _ = self.run_step(self.git_failure())
        self.assertEqual((v['consecutiveUnknown'], v['dueFold'], v['reason']), (2, True, 'unknown-fail-closed'))

    def test_unknown_due_obeys_the_usage_and_recent_fold_gates(self):
        recall = self.git_failure()
        self.run_step(recall, usage='hold')
        code, v, _ = self.run_step(recall, usage='hold')
        # Held by the usage gate: still UNKNOWN, still not due, and the reason stays what failed (never a bare 'nothing owed').
        self.assertEqual((v['meterState'], v['dueFold'], v['reason']), ('UNKNOWN', False, 'recall-failed-exit-4'))
        self.assertEqual(v['unknownReason'], 'recall-failed-exit-4')
        code, v, _ = self.run_step(recall, last_fold='2026-10-10T07:00:00Z')
        self.assertEqual((v['meterState'], v['dueFold'], v['reason']), ('UNKNOWN', False, 'recall-failed-exit-4'))
        code, v, _ = self.run_step(recall)
        self.assertEqual((v['dueFold'], v['reason']), (True, 'unknown-fail-closed'))

    def test_every_unknown_reason_counts(self):
        cases = [self.git_failure(), self.fake_recall('import sys\nsys.exit(3)\n'), self.fake_recall('print("not json")\n')]
        for recall in cases:
            with self.subTest(recall=recall.name):
                self.reset_state()
                self.run_step(recall)
                code, v, _ = self.run_step(recall)
                self.assertEqual((v['dueFold'], v['reason']), (True, 'unknown-fail-closed'), v)
        self.reset_state()
        absent = str(self.tmp / 'absent.json')
        self.run_step(self.fake_debt([]), last_seen=absent)
        code, v, _ = self.run_step(self.fake_debt([]), last_seen=absent)
        self.assertEqual((v['unknownReason'], v['dueFold'], v['reason']), ('last-seen-missing', True, 'unknown-fail-closed'))

    def test_timeouts_count_as_unknown_too(self):
        recall = self.fake_recall('import time\ntime.sleep(120)\n')
        self.run_step(recall, '-RetryDeadlineSec', '2', deadline=2)
        code, v, _ = self.run_step(recall, '-RetryDeadlineSec', '2', deadline=2)
        self.assertEqual((v['recallOutcome'], v['unknownReason'], v['dueFold'], v['reason']), ('timeout', 'timeout', True, 'unknown-fail-closed'))

    def test_without_a_state_path_unknown_stays_not_due(self):
        for _ in range(3):
            code, v, _ = self.step(self.git_failure())
            self.assertEqual((v['meterState'], v['consecutiveUnknown'], v['dueFold']), ('UNKNOWN', 1, False))
        code, v, _ = self.step(self.git_failure(), '-UnknownDueAfter', '1')
        self.assertEqual((v['consecutiveUnknown'], v['dueFold'], v['reason']), (1, True, 'unknown-fail-closed'))

    def test_a_corrupt_state_file_counts_as_zero(self):
        self.state.parent.mkdir(parents=True)
        self.state.write_text('{not json', encoding='utf-8')
        code, v, _ = self.run_step(self.git_failure())
        self.assertEqual((code, v['consecutiveUnknown'], v['dueFold']), (0, 1, False))
        code, v, _ = self.run_step(self.git_failure())
        self.assertEqual((v['consecutiveUnknown'], v['dueFold'], v['reason']), (2, True, 'unknown-fail-closed'))

    def test_unknown_after_is_a_parameter(self):
        code, v, _ = self.run_step(self.git_failure(), '-UnknownDueAfter', '1')
        self.assertEqual((v['dueFold'], v['reason']), (True, 'unknown-fail-closed'))

    def test_failures_are_logged_and_the_log_rotates(self):
        for _ in range(8):
            self.run_step(self.git_failure('x' * 300), '-LogMaxBytes', '2000')
        logs = sorted(p.name for p in self.log.parent.iterdir())
        self.assertIn('fold-cadence.log', logs)
        self.assertIn('fold-cadence.log.1', logs)
        self.assertLessEqual(len([n for n in logs if n.startswith('fold-cadence.log')]), 4)
        rows = [json.loads(line) for line in self.log.read_text(encoding='ascii').splitlines()]
        self.assertTrue(rows)
        self.assertEqual(rows[-1]['recallOutcome'], 'git-failure')
        self.assertIn('x' * 100, rows[-1]['stderr'])
        self.assertEqual((rows[-1]['consecutiveUnknown'], rows[-1]['dueFold'], rows[-1]['reason']), (8, True, 'unknown-fail-closed'))

    def test_a_clean_first_try_is_not_logged(self):
        self.run_step(self.fake_debt([commit('a' * 40, OLD_COMMIT)]))
        self.assertFalse(self.log.exists())
        self.run_step(self.git_failure())
        code, v, _ = self.run_step(self.git_failure())
        self.assertEqual((v['consecutiveUnknown'], v['dueFold']), (2, True))
        rows = [json.loads(line) for line in self.log.read_text(encoding='ascii').splitlines()]
        self.assertEqual([(r['consecutiveUnknown'], r['dueFold']) for r in rows], [(1, False), (2, True)])

    # sol r1 BLOCKER: exit-0 output that is malformed must be UNKNOWN, never a healthy verdict.
    MALFORMED = {
        'null-count': '{"count": null, "commits": []}',
        'bad-commit-date': '{"count": 1, "commits": [{"date": "garbage"}]}',
        'string-count': '{"count": "1", "commits": []}',
        'negative-count': '{"count": -1, "commits": []}',
        'fractional-count': '{"count": 1.5, "commits": []}',
        'bool-count': '{"count": true, "commits": []}',
        'missing-commits': '{"count": 0}',
        'not-an-object': '[1, 2]',
        # sol r2 BLOCKER: a SINGLETON array root is unwrapped by pipeline enumeration and used to pass the object check.
        'singleton-array-root': '[{"count": 0, "commits": []}]',
        # sol r2 BLOCKER + FOLD-DEBT-COMMIT-LIST-CONSISTENCY-1: count and commits must agree, in both directions.
        'count-zero-commits-listed': '{"count": 0, "commits": [{"date": "2026-10-09T00:00:00Z"}]}',
        'count-positive-commits-empty': '{"count": 3, "commits": []}',
    }

    def malformed(self, name):
        return self.fake_recall(f'print({self.MALFORMED[name]!r})\n')

    def test_malformed_exit_0_output_is_unknown_not_healthy(self):
        for name in self.MALFORMED:
            recall = self.malformed(name)
            with self.subTest(shape=name):
                self.reset_state()
                code, v1, _ = self.run_step(recall)
                self.assertEqual(code, 0)
                self.assertEqual((v1['meterState'], v1['owedCount'], v1['consecutiveUnknown'], v1['dueFold']), ('UNKNOWN', None, 1, False), v1)
                self.assertEqual((v1['recallOutcome'], v1['reason'], v1['unknownReason']), ('unreadable', 'recall-output-unreadable', 'recall-output-unreadable'))
                self.assertIsNone(v1['oldestOwedCommitUtc'])
                code, v2, _ = self.run_step(recall)
                self.assertEqual((v2['meterState'], v2['owedCount'], v2['consecutiveUnknown'], v2['dueFold'], v2['reason']),
                                 ('UNKNOWN', None, 2, True, 'unknown-fail-closed'), v2)
                self.assertEqual(v2['unknownReason'], 'recall-output-unreadable')

    def test_malformed_exit_0_output_does_not_reset_a_prior_unknown_beat(self):
        for name in ('null-count', 'bad-commit-date', 'singleton-array-root', 'count-zero-commits-listed', 'count-positive-commits-empty'):
            with self.subTest(shape=name):
                self.reset_state()
                self.run_step(self.git_failure())    # one injected unknown beat
                code, v, _ = self.run_step(self.malformed(name))
                self.assertEqual((v['meterState'], v['owedCount'], v['consecutiveUnknown'], v['dueFold'], v['reason']),
                                 ('UNKNOWN', None, 2, True, 'unknown-fail-closed'), v)
                self.assertEqual(json.loads(self.state.read_text(encoding='utf-8'))['consecutiveUnknown'], 2)

    def test_well_formed_output_still_reads_healthy(self):
        cases = (('{"count": 0, "commits": []}', ('OK', 0, False, 'no-owed')),
                 ('{"count": 2, "commits": [{"date": "2026-10-09T17:44:31-05:00"}, {"date": "2026-10-09T18:00:00-05:00"}], "fetch": "ok"}', ('DUE', 2, True, 'due')),
                 ('{"count": 1, "commits": [{"date": "2026-10-09T17:44:31-05:00"}]}', ('DUE', 1, True, 'due')))
        for body, want in cases:
            code, v, _ = self.run_step(self.fake_recall(f'print({body!r})\n'))
            self.assertEqual((v['meterState'], v['owedCount'], v['dueFold'], v['reason']), want)
            self.assertEqual(v['consecutiveUnknown'], 0)


class UnknownDecisionRuleTests(unittest.TestCase):
    def decide(self, owed, usage, last, consecutive):
        cmd = (f". '{SCRIPT}'; $r = Get-FoldCadenceDecision -OwedCount {owed} -UsageLevel '{usage}' -LastFoldUtc {last!r} "
               f"-NowUtc ([datetime]'{NOW}').ToUniversalTime() -ConsecutiveUnknown {consecutive}; "
               "ConvertTo-Json -InputObject @($r.DueFold, $r.Reason) -Compress")
        r = subprocess.run(PWSH + ['-Command', cmd], text=True, capture_output=True)
        self.assertEqual(r.returncode, 0, r.stderr)
        return tuple(json.loads(r.stdout.strip().splitlines()[-1]))

    def test_unknown_rule_table(self):
        n = '$null'
        self.assertEqual(self.decide(n, 'ok', LONG_AGO, 0), (False, 'owed-unknown'))
        self.assertEqual(self.decide(n, 'ok', LONG_AGO, 1), (False, 'owed-unknown'))
        self.assertEqual(self.decide(n, 'ok', LONG_AGO, 2), (True, 'unknown-fail-closed'))
        self.assertEqual(self.decide(n, 'ok', '', 2), (True, 'unknown-fail-closed'))
        self.assertEqual(self.decide(n, 'prep', LONG_AGO, 5), (False, 'usage-prep'))
        self.assertEqual(self.decide(n, 'ok', '2026-10-10T11:00:00Z', 5), (False, 'fold-recent'))


class AsciiOnlyTests(unittest.TestCase):
    def test_script_is_ascii(self):
        SCRIPT.read_bytes().decode('ascii')


if __name__ == '__main__':
    unittest.main()
