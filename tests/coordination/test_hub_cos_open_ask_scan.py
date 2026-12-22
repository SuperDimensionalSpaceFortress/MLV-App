"""Contract tests for the tracked CoS open-ask scanner (HUB-TOOLS-TRACKED-1 r1).

tools/coordination/hub/cos-open-ask-scan.ps1 is the tracked, profile-driven copy of the hub's
board-local scanner. Every scenario here runs against fixtures and profiles written under a temp
dir; the real bus, the real board and GitHub are never read. The script under test is the tracked
copy unless HUB_COS_SCAN_SCRIPT names another one (the RED run points it at the pre-profile copy).
"""
import json
import os
import re
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path


ROOT = Path(__file__).resolve().parents[2]
HUB = ROOT / 'tools' / 'coordination' / 'hub'
TRACKED_SCRIPT = HUB / 'cos-open-ask-scan.ps1'
SUITE = HUB / 'Test-CosOpenAskScan.ps1'
PROFILE = HUB / 'hub-profile.json'

PWSH = ['pwsh.exe', '-NoLogo', '-NoProfile', '-NonInteractive', '-ExecutionPolicy', 'Bypass']
SUBPROCESS_TIMEOUT = 900

# The number of assertions the live suite passed when the scanner was ported (pinned in the run receipt).
LIVE_PASSED = 157

REPO = 'SuperDimensionalSpaceFortress/MLV-App'
GREEN_FIXTURE = (
    'schema: cos-feedback.v1\n'
    'project: mlv-app\n'
    f'repo: {REPO}\n'
    'pr: {pr}\n'
    'head: bb29c1abe84827e7f1baf96f9d05e5470f64249e\n'
    'reviewed_utc: 2026-10-13T13:58:00Z\n'
    'event: pr-opened\n'
    'verdict: merge-when-ci-green\n'
    '\n'
    '## Notes\n'
    '\n'
    'Nothing to answer.\n'
)

EXPECTED_PROFILE = {
    'schema': 'hub-profile.v1',
    'project': 'mlv-app',
    'boardRoot': 'C:\\!Layi Wkspc\\MLV-App',
    'repoSlug': 'SuperDimensionalSpaceFortress/MLV-App',
    'repoAliases': ['layibabalola/MLV-App'],
    'ownerLogin': 'layibabalola',
    'busRoot': 'C:\\!Layi Wkspc\\softwarefactory-fleet-doctrine',
    'busRef': 'origin/master',
    'cosFeedbackPath': 'cos-feedback/mlv-app',
    'cosOpenAsksOutFile': '.claude-state/heartbeat/cos-open-asks.md',
}


def script_under_test() -> Path:
    override = os.environ.get('HUB_COS_SCAN_SCRIPT')
    return Path(override) if override else TRACKED_SCRIPT


class ScanCase(unittest.TestCase):
    def setUp(self):
        self.tmp = Path(tempfile.mkdtemp(prefix='hub-cos-scan-test-'))
        self.addCleanup(shutil.rmtree, self.tmp, True)
        self.script = script_under_test()

    def write_profile(self, name='profile.json', **overrides):
        data = dict(EXPECTED_PROFILE)
        data['boardRoot'] = str(self.tmp / 'board')
        data.update(overrides)
        drop = [k for k, v in overrides.items() if v is None]
        for k in drop:
            data.pop(k)
        path = self.tmp / name
        path.write_text(json.dumps(data), encoding='utf-8')
        return path

    def fixture_dir(self, header_repo=None, pr=77):
        d = self.tmp / 'fixtures'
        d.mkdir(exist_ok=True)
        text = GREEN_FIXTURE.format(pr=pr)
        if header_repo:
            text = text.replace(f'repo: {REPO}', f'repo: {header_repo}')
        (d / f'pr-{pr}.md').write_text(text, encoding='utf-8', newline='\n')
        return d

    def scan(self, *args):
        # A script with no -ProfilePath parameter silently ignores it (no CmdletBinding), so an unbound -OutFile would fall
        # back to that script's own literal default, a real board path. Refuse before running anything.
        if '-ProfilePath' in args and 'ProfilePath' not in self.script.read_text(encoding='utf-8'):
            self.fail(f'{self.script} has no -ProfilePath parameter; not run (its defaults name real board paths)')
        cmd = [*PWSH, '-File', str(self.script), *args]
        r = subprocess.run(cmd, text=True, capture_output=True, timeout=SUBPROCESS_TIMEOUT, cwd=str(self.tmp))
        return r.returncode, r.stdout, r.stderr

    def explicit_args(self, fixtures):
        """Every profile-backed parameter passed, so the profile is never consulted."""
        return [
            '-BusRoot', str(self.tmp / 'no-bus'), '-Ref', 'origin/master', '-Repo', REPO,
            '-OwnerLogin', 'layibabalola', '-OutFile', '', '-FeedbackPath', 'cos-feedback/mlv-app',
            '-RepoAlias', 'layibabalola/MLV-App', '-FixtureDir', str(fixtures),
        ]


class TestPortedSuite(ScanCase):
    def test_g1_ported_suite_green(self):
        r = subprocess.run(
            [*PWSH, '-File', str(SUITE), '-ScriptPath', str(self.script),
             '-WorkRoot', str(self.tmp / 'suite-work')],
            text=True, capture_output=True, timeout=SUBPROCESS_TIMEOUT, cwd=str(self.tmp),
            # r2: the suite must never depend on a live gh. An unusable token makes any stray gh call fail the same way on every machine
            # (a dev box that is logged in used to hide two rows that read real PRs #301 / #303 live and went red on hosted CI).
            env={**os.environ, 'GH_TOKEN': 'invalid-token-hermetic-suite', 'GITHUB_TOKEN': 'invalid-token-hermetic-suite'})
        m = re.search(r'^TESTS passed=(\d+) failed=0\s*$', r.stdout, re.M)
        self.assertEqual(r.returncode, 0, r.stdout[-2000:] + r.stderr[-500:])
        self.assertIsNotNone(m, r.stdout[-2000:])
        self.assertGreaterEqual(int(m.group(1)), LIVE_PASSED)


class TestProfileSeam(ScanCase):
    def test_g2_profile_drives_the_repo(self):
        profile = self.write_profile(repoSlug='other/Repo')
        fx = self.fixture_dir(header_repo=REPO, pr=77)
        # ownerLogin etc. come from the profile too; -OutFile '' keeps the run file-free
        code, out, err = self.scan('-FixtureDir', str(fx), '-ProfilePath', str(profile), '-OutFile', '')
        self.assertEqual(code, 20, out + err)
        self.assertRegex(out, r'(?m)^UNKNOWN pr=77 reason=header-repo-mismatch .*scan_repo=other/Repo')

    def test_g3_unreadable_profile_with_unbound_param(self):
        missing = self.tmp / 'absent.json'
        code, out, err = self.scan('-FixtureDir', str(self.fixture_dir()), '-ProfilePath', str(missing), '-OutFile', '')
        self.assertEqual(code, 20, out + err)
        self.assertIn(f'UNKNOWN pr=- reason=hub-profile-unreadable path={missing}', out.splitlines())
        self.assertIn('COS_OPEN_ASKS unanswered=0 answered=0 skipped=0 unknown=1', out.splitlines())

    def test_g3_explicit_params_never_read_the_profile(self):
        missing = self.tmp / 'absent.json'
        fx = self.fixture_dir()
        code, out, err = self.scan(*self.explicit_args(fx), '-ProfilePath', str(missing))
        self.assertEqual(code, 0, out + err)
        self.assertRegex(out, r'(?m)^NOASK pr=77 verdict=merge-when-ci-green')
        self.assertNotIn('hub-profile', out)

    def test_g4_profile_missing_owner_login(self):
        profile = self.write_profile(ownerLogin=None)
        code, out, err = self.scan('-FixtureDir', str(self.fixture_dir()), '-ProfilePath', str(profile), '-OutFile', '')
        self.assertEqual(code, 20, out + err)
        self.assertIn('UNKNOWN pr=- reason=hub-profile-missing-key key=ownerLogin', out.splitlines())

    def test_g5_bound_empty_outfile_writes_no_file(self):
        profile = self.write_profile()
        board = self.tmp / 'board'
        target = board / '.claude-state' / 'heartbeat' / 'cos-open-asks.md'
        fx = self.fixture_dir()

        code, out, err = self.scan('-FixtureDir', str(fx), '-ProfilePath', str(profile), '-OutFile', '')
        self.assertEqual(code, 0, out + err)
        self.assertFalse(board.exists(), 'a bound -OutFile "" must not create the profile boardRoot')

        code, out, err = self.scan('-FixtureDir', str(fx), '-ProfilePath', str(profile))
        self.assertEqual(code, 0, out + err)
        self.assertTrue(target.is_file(), 'an unbound -OutFile writes boardRoot/cosOpenAsksOutFile')
        self.assertIn('COS_OPEN_ASKS unanswered=0', target.read_text(encoding='utf-8'))

    def test_g6_tracked_profile_holds_the_live_defaults(self):
        self.assertEqual(json.loads(PROFILE.read_text(encoding='utf-8')), EXPECTED_PROFILE)

    def test_g7_scalar_json_profile_is_unreadable_not_missing_key(self):
        # HUB-TOOLS-TRACKED-HARDENING-1: a valid JSON scalar / array root is "not a JSON object" (unreadable), never missing-key schema.
        for label, text in (('int', '17'), ('string', '"x"'), ('bool', 'true'), ('array', '[1]'), ('null', 'null')):
            with self.subTest(root=label):
                profile = self.tmp / f'scalar-{label}.json'
                profile.write_text(text, encoding='utf-8')
                code, out, err = self.scan('-FixtureDir', str(self.fixture_dir()), '-ProfilePath', str(profile), '-OutFile', '')
                self.assertEqual(code, 20, out + err)
                self.assertIn(f'UNKNOWN pr=- reason=hub-profile-unreadable path={profile}', out.splitlines())
                self.assertNotIn('hub-profile-missing-key', out)

    def test_g8_module_raises_the_documented_exception_for_a_scalar_root(self):
        module = HUB / 'HubProfile.psm1'
        for label, text in (('int', '17'), ('string', '"x"')):
            with self.subTest(root=label):
                profile = self.tmp / f'module-{label}.json'
                profile.write_text(text, encoding='utf-8')
                script = (
                    f"Import-Module '{module}' -Force; "
                    f"try {{ Get-HubProfile -Path '{profile}' | Out-Null; 'NO-THROW' }} "
                    "catch { $_.Exception.GetType().Name }"
                )
                r = subprocess.run([*PWSH, '-Command', script], text=True, capture_output=True, timeout=SUBPROCESS_TIMEOUT, cwd=str(self.tmp))
                self.assertEqual(r.stdout.strip(), 'HubProfileUnreadableException', r.stdout + r.stderr)

    def module_outcome(self, name, text):
        """Run Get-HubProfile on a profile file holding `text`; return 'TypeName|Message' of the throw, or 'LOADED|<project>'."""
        profile = self.tmp / name
        profile.write_text(text, encoding='utf-8')
        script = (
            f"Import-Module '{HUB / 'HubProfile.psm1'}' -Force; "
            f"try {{ $p = Get-HubProfile -Path '{profile}'; 'LOADED|' + $p.project }} "
            "catch { $_.Exception.GetType().Name + '|' + $_.Exception.Message }"
        )
        r = subprocess.run([*PWSH, '-Command', script], text=True, capture_output=True, timeout=SUBPROCESS_TIMEOUT, cwd=str(self.tmp))
        return r.stdout.strip()

    def test_g9_array_root_is_unreadable_never_unwrapped(self):
        # HUB-PROFILE-ROOT-SHAPE-NOENUMERATE-1: ConvertFrom-Json without -NoEnumerate unwrapped a one-element array into its
        # element, so [ {valid profile} ] loaded and [{}] raised missing-key instead of unreadable.
        valid = json.dumps(EXPECTED_PROFILE)
        for label, text in (('singleton-valid', f'[{valid}]'), ('singleton-empty-object', '[{}]'), ('empty-array', '[]'),
                            ('two-valid', f'[{valid},{valid}]'), ('nested-singleton', f'[[{valid}]]')):
            with self.subTest(root=label):
                out = self.module_outcome(f'array-{label}.json', text)
                self.assertTrue(out.startswith('HubProfileUnreadableException|hub-profile-unreadable: '), out)
                self.assertNotIn('hub-profile-missing-key', out)

    def test_g9_scanner_reports_a_singleton_array_profile_as_unreadable(self):
        profile = self.tmp / 'singleton-array.json'
        profile.write_text(f'[{json.dumps(EXPECTED_PROFILE)}]', encoding='utf-8')
        code, out, err = self.scan('-FixtureDir', str(self.fixture_dir()), '-ProfilePath', str(profile), '-OutFile', '')
        self.assertEqual(code, 20, out + err)
        self.assertIn(f'UNKNOWN pr=- reason=hub-profile-unreadable path={profile}', out.splitlines())

    def test_g10_single_object_profile_still_loads(self):
        self.assertEqual(self.module_outcome('object-root.json', json.dumps(EXPECTED_PROFILE)), 'LOADED|mlv-app')

    def test_g10_missing_key_still_raises_missing_key(self):
        data = dict(EXPECTED_PROFILE)
        data.pop('ownerLogin')
        self.assertEqual(self.module_outcome('missing-key.json', json.dumps(data)),
                         'HubProfileMissingKeyException|hub-profile-missing-key: ownerLogin')
        self.assertEqual(self.module_outcome('empty-object.json', '{}'),
                         'HubProfileMissingKeyException|hub-profile-missing-key: schema')


@unittest.skipUnless(os.name == 'nt', 'the fake gh is a .cmd')
class TestStateListGhExeSeam(ScanCase):
    """COS-SCAN-STATE-LIST-GHEXE-SEAM-1: the PR state-list call runs through -GhExe, so a run with no -PrStateFile never reaches the real gh."""

    PR = 77

    def make_bus(self):
        bus = self.tmp / 'bus'
        (bus / 'cos-feedback' / 'mlv-app').mkdir(parents=True)
        (bus / 'cos-feedback' / 'mlv-app' / f'pr-{self.PR}.md').write_text(GREEN_FIXTURE.format(pr=self.PR), encoding='utf-8', newline='\n')
        for g in (['init', '-q', '-b', 'master'], ['add', 'cos-feedback'],
                  ['-c', 'user.name=t', '-c', 'user.email=t@example.invalid', 'commit', '-q', '-m', 'fixture']):
            subprocess.run(['git', '-C', str(bus), *g], check=True, capture_output=True)
        return bus

    def make_fake_gh(self, list_reply):
        """A fake gh that records every call to calls.log; `pr list` answers list_reply (or fails when it is None)."""
        calls = self.tmp / 'calls.log'
        answer = f'echo {list_reply}\r\nexit /b 0' if list_reply is not None else 'exit /b 1'
        fake = self.tmp / 'fake-gh.cmd'
        fake.write_text(
            '@echo off\r\n'
            f'echo %*>>"{calls}"\r\n'
            'if "%~1"=="pr" if "%~2"=="list" goto list\r\n'
            'echo [[]]\r\nexit /b 0\r\n'
            f':list\r\n{answer}\r\n',
            encoding='ascii',
        )
        return fake, calls

    def run_scan(self, fake):
        # No -PrStateFile, no -FixtureDir, no -GhDataDir: the live path. The environment makes any stray real gh unusable
        # (a bad token and an unresolvable host), so a regression fails the assertions instead of reading GitHub.
        env = {**os.environ, 'GH_TOKEN': 'invalid-token-hermetic', 'GITHUB_TOKEN': 'invalid-token-hermetic',
               'GH_ENTERPRISE_TOKEN': 'invalid-token-hermetic', 'GH_HOST': 'gh.invalid'}
        cmd = [*PWSH, '-File', str(self.script), '-BusRoot', str(self.make_bus()), '-Ref', 'master', '-Repo', REPO,
               '-OwnerLogin', 'layibabalola', '-OutFile', '', '-FeedbackPath', 'cos-feedback/mlv-app',
               '-RepoAlias', 'layibabalola/MLV-App', '-GhExe', str(fake), '-GhTimeoutSec', '30']
        r = subprocess.run(cmd, text=True, capture_output=True, timeout=SUBPROCESS_TIMEOUT, cwd=str(self.tmp), env=env)
        return r.returncode, r.stdout, r.stderr

    def test_h1_state_list_goes_through_ghexe(self):
        fake, calls = self.make_fake_gh(f'[{{"number":{self.PR},"state":"MERGED"}}]')
        code, out, err = self.run_scan(fake)
        log = calls.read_text(encoding='ascii') if calls.exists() else ''
        self.assertRegex(log, r'(?m)^pr list --repo \S+ --state all ', 'the state list never reached the injected GhExe')
        self.assertEqual(code, 0, out + err)
        self.assertRegex(out, rf'(?m)^NOASK pr={self.PR} verdict=merge-when-ci-green state=MERGED$')

    def test_h2_failed_ghexe_state_list_is_unknown(self):
        fake, calls = self.make_fake_gh(None)
        code, out, err = self.run_scan(fake)
        log = calls.read_text(encoding='ascii') if calls.exists() else ''
        self.assertRegex(log, r'(?m)^pr list ', 'the state list never reached the injected GhExe')
        self.assertEqual(code, 20, out + err)
        self.assertRegex(out, r'(?m)^UNKNOWN pr=- reason=pr-state-list-failed gh-failed')


GROK_FIXTURES = HUB / 'cos-scan-fixtures-bus' / 'grok-ask-header'

# HasAskText's single-quoted '(?i)...' patterns as on fork/master 764a1ff0c. merge-gate-tip-legs.ps1 (Test-MergeGateAskText) pins a copy of
# exactly this list (its suite row W9 extracts it the same way), so the Grok header rule must live outside it: no merge rule changes.
HAS_ASK_TEXT_PATTERNS = [
    r'(?i)\bACK\s+(required|requested|request)\b',
    r'(?i)\bACK\s*:\s*(<\s*[A-Za-z]|plan)',
    r'(?i)starting\s+with\s+\W{0,4}ACK\b',
    r'(?i)\bACK\b',
    r'(?i)\bDISTINGUISH\b',
]


class TestGrokAskHeader(ScanCase):
    """COS-SCAN-GROK-ASK-HEADER-R17-FIXTURES-1: `## Grok CoS ask` / `### Grok CoS ask` headings are asks (bus f493e27d), with R17.1 fixtures.

    The fixtures are synthetic (cos-scan-fixtures-bus/grok-ask-header/README.md maps each PR to its case); one scan reads them all.
    """

    _rows = None

    def rows(self):
        if TestGrokAskHeader._rows is None:
            code, out, err = self.scan(*self.explicit_args(GROK_FIXTURES))
            lines = [ln for ln in out.splitlines() if ln and not ln.startswith('SCAN ')]
            TestGrokAskHeader._rows = (code, lines, out + err)
        return TestGrokAskHeader._rows

    def rows_for(self, pr):
        _, lines, _ = self.rows()
        return [ln for ln in lines if re.match(rf'^\S+ pr={pr}(?!\d)', ln)]

    def assert_one(self, pr, pattern):
        got = self.rows_for(pr)
        self.assertEqual(len(got), 1, f'PR {pr}: expected exactly one row, got {got}\n{self.rows()[2][-3000:]}')
        self.assertRegex(got[0], pattern)

    def test_k1_double_hash_header_alone_is_an_ask(self):
        # (a) a bus record whose only ask is a `## Grok CoS ask` heading: green verdict, no ACK wording at all
        self.assert_one(9101, r'^UNANSWERED pr=9101 .* verdict=merge-when-ci-green ask_src=header$')

    def test_k2_triple_hash_header_is_an_ask(self):
        # (b) the `###` form, under an earlier `## Review` section
        self.assert_one(9102, r'^UNANSWERED pr=9102 .* ask_src=header$')

    def test_k3_header_plus_ack_required_is_one_ask(self):
        # (c) heading and ACK REQUIRED in one record (bus 9103, comment 9113): ONE row each, never two
        self.assert_one(9103, r'^UNANSWERED pr=9103 ')
        self.assert_one(9113, r'^UNANSWERED pr=9113 .* ask_src=comment$')

    def test_k4_fenced_quoted_or_indented_header_is_not_an_ask(self):
        # (d) the heading inside ``` and ~~~~ fences (a shorter ~~~ does not close a ~~~~ fence), a `>` quote and indented code
        self.assert_one(9104, r'^NOASK pr=9104 verdict=merge-when-ci-green$')
        # the same on the comment surface: an owner hub note that only quotes the heading
        self.assert_one(9111, r'^NOASK pr=9111 verdict=merge-when-ci-green$')

    def test_k4b_stamped_header_in_a_fence_never_redates_the_ask(self):
        # (d) a heading `## Grok CoS ask (2026-12-19T10:00Z ...)` inside a fence is code, so it is no stamped ask section: the 16:00Z ACK answers
        self.assert_one(9112, r'^ANSWERED pr=9112 by=911201 2026-12-18T16:00:00Z author=layibabalola kind=ACK ask_src=header$')

    def test_k5_header_ask_answered_by_a_thread_ack(self):
        # (e) a header-only ask with a later owner `ACK:` reply reads as answered
        self.assert_one(9105, r'^ANSWERED pr=9105 by=910501 2026-12-18T16:00:00Z author=layibabalola kind=ACK ask_src=header$')

    def test_k6_header_is_an_explicit_ask_on_a_merged_pr(self):
        # on a CLOSED / MERGED PR only an explicit request counts; the heading is one
        self.assert_one(9106, r'^UNANSWERED pr=9106 .* verdict=merged state=MERGED ask_src=header$')

    def test_k7_owner_comment_with_header_only_is_an_ask(self):
        # the surface Grok really uses: a PR comment headed `## Grok CoS ask`, with a green bus record
        self.assert_one(9107, r'^UNANSWERED pr=9107 .* ask_utc=2026-12-18T16:00:00Z .* ask_src=comment$')

    def test_k8_r17_review_closes_one_ask_and_raises_another(self):
        # R17.1 closing: G8 answered at 16:10, the 16:30 review closes G8 and raises G9, so the PR is open again at 16:30
        self.assert_one(9108, r'^UNANSWERED pr=9108 .* ask_utc=2026-12-18T16:30:00Z .* ask_src=comment$')

    def test_k9_r17_legacy_ask_answered_without_an_id(self):
        # R17.1 closing: an `ACK:` that names no item id still answers the (older) ask
        self.assert_one(9109, r'^ANSWERED pr=9109 by=910902 2026-12-18T16:05:00Z author=layibabalola kind=ACK ask_src=comment$')

    def test_k10_r17_reply_citing_only_the_first_ask_leaves_the_second_open(self):
        # R17.1 closing: two asks, the reply (between them) cites only G11; the later G12 ask stays OPEN
        self.assert_one(9110, r'^UNANSWERED pr=9110 .* ask_utc=2026-12-18T16:20:00Z .* ask_src=comment$')

    # r1b: adversary A1-A4 on 6cc2fac5, each fed the finding's own input (adversary-6cc2fac5.json)
    def test_k13_a1_fenced_stamped_heading_never_borrows_the_ask_below_the_fence(self):
        self.assert_one(9114, r'^ANSWERED pr=9114 by=911401 2026-12-18T16:00:00Z author=layibabalola kind=ACK ask_src=header$')

    def test_k14_a1_fenced_heading_does_not_end_a_stamped_section(self):
        self.assert_one(9115, r'^UNANSWERED pr=9115 .* ask_utc=2026-12-19T10:00:00Z .* ask_src=section$')

    def test_k15_a2_heading_in_a_fence_inside_a_list_item_is_code(self):
        self.assert_one(9116, r'^NOASK pr=9116 verdict=merge-when-ci-green$')

    def test_k16_a2_list_item_fence_ends_at_an_unindented_heading(self):
        self.assert_one(9117, r'^UNANSWERED pr=9117 .* ask_utc=2026-12-18T15:00:00Z .* ask_src=header$')

    def test_k17_a3_indented_heading_carries_its_stamp(self):
        self.assert_one(9118, r'^UNANSWERED pr=9118 .* ask_utc=2026-12-19T10:00:00Z .* ask_src=section$')

    def test_k18_a3_indented_heading_ends_a_stamped_section(self):
        self.assert_one(9119, r'^ANSWERED pr=9119 by=911901 2026-12-18T16:00:00Z author=layibabalola kind=ACK ask_src=header$')

    def test_k19_a4_compound_heading_word_is_no_ask(self):
        self.assert_one(9120, r'^NOASK pr=9120 verdict=merge-when-ci-green$')

    # r1c: adversary A1, A2, A4, A5 on 3db707c6, each fed the finding's own input (adversary-3db707c6.json); A3 is test_k27 below
    def test_k20_lone_cr_fence_is_code(self):
        self.assert_one(9121, r'^NOASK pr=9121 verdict=merge-when-ci-green$')

    def test_k21_lone_cr_breaks_a_line_before_a_real_heading(self):
        self.assert_one(9122, r'^UNANSWERED pr=9122 .* ask_src=comment$')

    def test_k22_rendered_entity_hyphen_is_a_compound(self):
        self.assert_one(9123, r'^NOASK pr=9123 verdict=merge-when-ci-green$')

    def test_k23_rendered_emphasis_still_reads_grok_cos_ask(self):
        self.assert_one(9124, r'^UNANSWERED pr=9124 .* ask_src=comment$')

    def test_k24_link_destination_stamp_never_dates_the_ask(self):
        self.assert_one(9125, r'^ANSWERED pr=9125 by=912501 2026-12-18T16:00:00Z author=layibabalola kind=ACK ask_src=header$')

    def test_k25_unrepresentable_stamp_is_no_ask_time(self):
        self.assert_one(9126, r'^UNANSWERED pr=9126 .* ask_utc=2026-12-18T15:00:00Z deadline=2026-12-19T15:00:00Z .* ask_src=header$')

    def test_k26_unrepresentable_deadline_is_typed_unknown(self):
        self.assert_one(9127, r'^UNANSWERED pr=9127 .* ask_utc=9999-12-31T12:00:00Z deadline=UNKNOWN verdict=')

    def test_k27_has_ask_text_works_when_loaded_alone(self):
        # adversary 3db707c6:A3: Post-CosReply.ps1 extracts HasAskText from the scanner's AST and dot-sources it ALONE, so the Grok rule may call
        # nothing else in the scanner. Same loader shape, under StrictMode; each body is passed by file so no quoting is involved.
        bodies = {
            'grok': '## Grok CoS ask (same standing as Dot)\n\nReply with a plan.\n',
            'reply': 'ACK: fixed\nVerification complete.\n.\n',
            'fenced': '```\n## Grok CoS ask\n```\n',
            'legacy': 'Please reply. ACK required.\n',
        }
        paths = {}
        for k, v in bodies.items():
            paths[k] = self.tmp / f'body-{k}.txt'
            paths[k].write_text(v, encoding='utf-8', newline='\n')
        loader = self.tmp / 'load-alone.ps1'
        loader.write_text(
            'param([string]$ScanPath, [string]$BodyList)\n'
            '$Bodies = @($BodyList.Split([char]0x7C))\n'
            'Set-StrictMode -Version Latest\n'
            '$ErrorActionPreference = "Stop"\n'
            '$tok = $null; $perr = $null\n'
            '$ast = [Management.Automation.Language.Parser]::ParseFile($ScanPath, [ref]$tok, [ref]$perr)\n'
            '$fn = $ast.Find({ param($n) $n -is [Management.Automation.Language.FunctionDefinitionAst] -and $n.Name -eq "HasAskText" }, $true)\n'
            '. ([scriptblock]::Create($fn.Extent.Text))\n'
            'foreach ($b in $Bodies) { "RESULT " + (HasAskText ([IO.File]::ReadAllText($b))) }\n',
            encoding='utf-8')
        r = subprocess.run([*PWSH, '-File', str(loader), '-ScanPath', str(self.script), '-BodyList',
                            '|'.join(str(paths[k]) for k in ('grok', 'reply', 'fenced', 'legacy'))],
                           text=True, capture_output=True, timeout=SUBPROCESS_TIMEOUT, cwd=str(self.tmp))
        got = [ln for ln in r.stdout.splitlines() if ln.startswith('RESULT ')]
        self.assertEqual(got, ['RESULT True', 'RESULT False', 'RESULT False', 'RESULT True'], r.stdout + r.stderr)

    def test_k11_rows_equal_the_expected_classifications(self):
        # the R17.1 fixture's expected classifications, every row in order, and the scan exit: 10 (at least one UNANSWERED), the existing code
        code, lines, raw = self.rows()
        expected = (GROK_FIXTURES / 'expected.txt').read_text(encoding='utf-8').splitlines()
        self.assertEqual(lines, expected, raw[-3000:])
        self.assertEqual(code, 10, raw[-3000:])

    def test_k12_has_ask_text_pattern_list_is_unchanged(self):
        # detector only: the Grok rule sits outside HasAskText's pinned pattern list, so the merge gate's copy (W9) does not move
        text = self.script.read_text(encoding='utf-8')
        m = re.search(r'(?s)function HasAskText\b.*?\r?\n\}', text)
        self.assertIsNotNone(m)
        self.assertEqual(re.findall(r"'(\(\?i\)[^']+)'", m.group(0)), HAS_ASK_TEXT_PATTERNS)


if __name__ == '__main__':
    unittest.main()
