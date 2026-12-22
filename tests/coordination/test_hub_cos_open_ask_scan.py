"""Contract tests for the tracked CoS open-ask scanner (HUB-TOOLS-TRACKED-1 r1).

tools/coordination/hub/cos-open-ask-scan.ps1 is the tracked, profile-driven copy of the hub's
board-local scanner. Every scenario here runs against fixtures and profiles written under a temp
dir; the real bus, the real board and GitHub are never read. The script under test is the tracked
copy unless HUB_COS_SCAN_SCRIPT names another one (the RED run points it at the pre-profile copy).
"""
import json
import os
import random
import re
import shutil
import subprocess
import tempfile
import unicodedata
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


def spell_word(rng, word):
    """One word as markdown that renders exactly as `word`: any character may be a numeric entity, and one inner run may be emphasised."""
    toks = [c if rng.random() < 0.6 else rng.choice((f'&#{ord(c)};', f'&#x{ord(c):x};')) for c in word]
    plain = [i for i, t in enumerate(toks) if len(t) == 1 and t.isalnum()]   # emphasis marks only next to letters: always a valid opener / closer
    if plain and rng.random() < 0.5:
        a, b = sorted((rng.choice(plain), rng.choice(plain)))
        mark = rng.choice(('*', '**'))
        toks[a] = mark + toks[a]
        toks[b] = toks[b] + mark
    return ''.join(toks)


def spell_heading(rng, phrase):
    """`phrase` as heading markdown; a run of words may be an inline link, or a reference link whose definition ends the document."""
    words = [spell_word(rng, w) for w in phrase.split(' ')]
    if '[' not in phrase and rng.random() < 0.6:   # a bracketed phrase stays bare: its own brackets would pair with the link marks
        a, b = sorted((rng.randrange(len(words)), rng.randrange(len(words))))
        words[a] = '[' + words[a]
        words[b] += rng.choice(('][g]', '](https://example.invalid/2026-01-01T00:00Z)'))
    return ' '.join(words)


GROK_ASK_PHRASES = ('Grok CoS ask', 'Grok CoS asks', 'grok cos ask')
OTHER_PHRASES = ('Grok CoS asked', 'Grok CoS ask-response', 'Grok CoS ask\u2011response', '[Grok CoS ask] examples', 'Grok CoS ask\U00010400',
                 'Grok CoSask', 'The Grok CoS ask', 'Notes', 'Review')


def generated_document(rng):
    """(markdown, explicit_only, is_ask, [stamps of the asking sections]): the expectation comes from how the text was built, never from a parser."""
    explicit = rng.random() < 0.5
    eol = rng.choice(('\n', '\r\n'))
    sections, lines = [], []
    for n in range(rng.randint(1, 5)):
        level, is_grok = rng.randint(1, 4), rng.random() < 0.4
        phrase = rng.choice(GROK_ASK_PHRASES if is_grok else OTHER_PHRASES)
        stamp = f'2026-12-{n + 10}T{rng.randint(10, 23)}:{rng.randint(10, 59)}' if rng.random() < 0.6 else ''
        body, text_ask = rng.choice((
            (['Reply with a plan.'], False),
            (['```', '## Grok CoS ask (2026-12-30T10:00Z)', 'x', '```'], False),
            (['> ## Grok CoS ask (2026-12-30T10:00Z)'], False),
            (['ACK required for G1.'], True),
            (['Answer ACK or DISTINGUISH.'], not explicit)))
        lines += [' ' * rng.randint(0, 3) + '#' * level + ' ' + spell_heading(rng, phrase) + (f' ({stamp}Z)' if stamp else '')
                  + (' ![Grok CoS ask 2026-12-30T10:00Z](https://example.invalid/x.png)' if rng.random() < 0.2 else ''), ''] + body + ['']
        sections.append((level, stamp, (is_grok and level in (2, 3)) or text_ask))
    lines += ['[g]: https://example.invalid', '']
    stamps = []
    for i, (level, stamp, _) in enumerate(sections):
        end = next((k for k in range(i + 1, len(sections)) if sections[k][0] <= level), len(sections))
        if stamp and any(s[2] for s in sections[i:end]):
            stamps.append(f'{stamp}:00Z')
    return eol.join(lines), explicit, any(s[2] for s in sections), stamps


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

    # r2: adversary A1, A2 on 414aa1cd (adversary-414aa1cd.json) and their class: a heading means what the ONE parse of the whole document renders
    def test_k28_a1_entity_spelled_grok_is_an_ask(self):
        self.assert_one(9128, r'^UNANSWERED pr=9128 .* ask_utc=2026-12-18T16:00:00Z .* ask_src=comment$')

    def test_k29_a1_emphasis_inside_grok_is_an_ask(self):
        self.assert_one(9129, r'^UNANSWERED pr=9129 .* ask_utc=2026-12-18T16:00:00Z .* ask_src=comment$')

    def test_k30_a1_entity_spelling_is_explicit_on_a_merged_pr(self):
        self.assert_one(9130, r'^UNANSWERED pr=9130 .* state=MERGED ask_src=header$')

    def test_k31_a2_reference_link_heading_keeps_its_stamp(self):
        # the finding's own input; 414aa1cd passes it only because the unresolved "[" vanished from the slice's text; k32 and k34 are the RED rows
        self.assert_one(9131, r'^UNANSWERED pr=9131 .* ask_utc=2026-12-19T10:00:00Z .* ask_src=section$')

    def test_k32_a2_one_reference_link_word_keeps_the_stamp(self):
        self.assert_one(9132, r'^UNANSWERED pr=9132 .* ask_utc=2026-12-19T10:00:00Z .* ask_src=section$')

    def test_k33_a2_reference_link_compound_word_never_redates(self):
        self.assert_one(9133, r'^ANSWERED pr=9133 by=913301 2026-12-18T16:00:00Z author=layibabalola kind=ACK ask_src=header$')

    def test_k34_a2_reference_link_sub_heading_asks_for_its_section(self):
        self.assert_one(9134, r'^UNANSWERED pr=9134 .* ask_utc=2026-12-19T10:00:00Z .* ask_src=section$')

    def test_k35_bracket_that_opens_no_link_keeps_the_stamp_readable(self):
        self.assert_one(9135, r'^UNANSWERED pr=9135 .* ask_utc=2026-12-19T10:00:00Z .* ask_src=section$')

    def read_documents(self, docs):
        """[(is_ask, [stamps])] of HasAskText / Get-StampedAskTimes for each (markdown, explicit_only), with the functions loaded from the scanner's AST."""
        cases = self.tmp / 'documents.json'
        cases.write_text(json.dumps([{'text': t, 'explicit': bool(e)} for t, e in docs]), encoding='utf-8')
        loader = self.tmp / 'read-documents.ps1'
        loader.write_text(
            'param([string]$ScanPath, [string]$CasesPath)\n'
            'Set-StrictMode -Version Latest\n'
            '$ErrorActionPreference = "Stop"\n'
            '$inv = [Globalization.CultureInfo]::InvariantCulture\n'
            '$tok = $null; $perr = $null\n'
            '$ast = [Management.Automation.Language.Parser]::ParseFile($ScanPath, [ref]$tok, [ref]$perr)\n'
            'foreach ($name in "ToUtc", "HasAskText", "Get-StampedAskTimes") {\n'
            '    $fn = $ast.Find({ param($n) $n -is [Management.Automation.Language.FunctionDefinitionAst] -and $n.Name -eq $name }, $true)\n'
            '    . ([scriptblock]::Create($fn.Extent.Text))\n'
            '}\n'
            'foreach ($c in (ConvertFrom-Json ([IO.File]::ReadAllText($CasesPath)) -DateKind String)) {\n'
            '    $s = Get-StampedAskTimes $c.text $c.explicit\n'
            '    "RESULT " + (HasAskText $c.text -ExplicitOnly:$c.explicit) + "|" + (@($s | ForEach-Object { $_.UtcDateTime.ToString("yyyy-MM-ddTHH:mm:ssZ", $inv) }) -join ",")\n'
            '}\n', encoding='utf-8')
        r = subprocess.run([*PWSH, '-File', str(loader), '-ScanPath', str(self.script), '-CasesPath', str(cases)],
                           text=True, capture_output=True, timeout=SUBPROCESS_TIMEOUT, cwd=str(self.tmp))
        got = [ln[len('RESULT '):].split('|') for ln in r.stdout.splitlines() if ln.startswith('RESULT ')]
        self.assertEqual(len(got), len(docs), r.stdout[-1000:] + r.stderr[-2000:])
        return [(a == 'True', [x for x in s.split(',') if x]) for a, s in got]

    # r2b: adversary A1-A5 on 0799ec51 (adversary-0799ec51.json); the parser-refusal rows are k38, the one-parse rule is k39
    def test_k40_literal_bracket_before_the_words_is_no_ask(self):
        self.assert_one(9136, r'^NOASK pr=9136 verdict=merge-when-ci-green$')

    def test_k41_unicode_hyphen_makes_a_compound_word(self):
        self.assert_one(9137, r'^NOASK pr=9137 verdict=merge-when-ci-green$')

    def test_k42_a_longer_word_after_the_time_is_no_stamp(self):
        self.assert_one(9138, r'^ANSWERED pr=9138 by=913801 2026-12-18T16:00:00Z author=layibabalola kind=ACK ask_src=header$')

    def test_k43_a_tag_that_only_starts_like_br_is_no_space(self):
        self.assert_one(9139, r'^NOASK pr=9139 verdict=merge-when-ci-green$')

    # r2c: adversary A1-A4 on 465a382d (adversary-465a382d.json); A4 is k49
    def test_k44_image_alt_text_is_no_ask(self):
        self.assert_one(9140, r'^NOASK pr=9140 verdict=merge-when-ci-green$')

    def test_k45_image_alt_text_never_dates_an_ask(self):
        self.assert_one(9141, r'^ANSWERED pr=9141 by=914101 2026-12-18T16:00:00Z author=layibabalola kind=ACK ask_src=header$')

    def test_k46_a_letter_beyond_the_bmp_makes_a_longer_word(self):
        self.assert_one(9142, r'^NOASK pr=9142 verdict=merge-when-ci-green$')

    def test_k47_a_letter_beyond_the_bmp_after_the_time_is_no_stamp(self):
        self.assert_one(9143, r'^ANSWERED pr=9143 by=914301 2026-12-18T16:00:00Z author=layibabalola kind=ACK ask_src=header$')

    def test_k48_an_unusable_first_stamp_does_not_hide_the_second(self):
        self.assert_one(9144, r'^UNANSWERED pr=9144 .* ask_utc=2026-12-19T10:00:00Z .* ask_src=section$')

    # r3: adversary A1, A2 on b83666c0 (adversary-b83666c0.json); A1 is also in k49, A3 is in k38; k53 and k54 are their property rows
    def test_k50_a_spacing_mark_after_the_time_is_no_stamp(self):
        self.assert_one(9145, r'^ANSWERED pr=9145 by=914501 2026-12-18T16:00:00Z author=layibabalola kind=ACK ask_src=header$')

    def test_k51_an_enclosing_mark_after_the_time_is_no_stamp(self):
        self.assert_one(9146, r'^ANSWERED pr=9146 by=914601 2026-12-18T16:00:00Z author=layibabalola kind=ACK ask_src=header$')

    def test_k52_a_lowercase_ack_first_line_hides_no_heading_ask(self):
        self.assert_one(9147, r'^UNANSWERED pr=9147 .* ask_utc=2026-12-18T16:00:00Z .* ask_src=comment$')

    def test_k55_a_visible_format_character_separates_the_stamp(self):
        # adversary 56a75683:A2 (adversary-56a75683.json), the finding's own input
        self.assert_one(9148, r'^UNANSWERED pr=9148 .* ask_utc=2026-12-19T10:00:00Z .* ask_src=section$')

    def test_k53_only_the_exact_reply_prefix_is_a_reply(self):
        # property row: every spelling is a reply exactly when Python's case-sensitive startswith says so, for both questions the scanner asks of it
        words = [''.join(c.upper() if mask >> i & 1 else c for i, c in enumerate('ack')) for mask in range(8)]
        words += ['AC\u212A', 'DISTINGUISH', 'distinguish', 'Distinguish', 'DISTINGUISh', 'D\u0130STINGUISH', 'ACKS', 'NACK']
        prefixes = [lead + w + ':' for w in words for lead in ('', ' \n\t')] + ['ACK :', '**ACK:**']
        d = self.tmp / 'prefix'
        d.mkdir()
        want = {}
        for k, p in enumerate(prefixes):
            is_reply = p.lstrip().startswith(('ACK:', 'DISTINGUISH:'))
            refused = ('2026-12-18T16:00:00Z', '>' * 400 + ' x\n\n## Grok CoS ask\n')
            for pr, rows, pattern in (
                    (100 + k, [refused, ('2026-12-18T19:00:00Z', p + ' noted\n')], r'^NOASK ' if is_reply else r'^UNKNOWN .* reason=markdown-unparsable'),
                    (200 + k, [('2026-12-18T17:00:00Z', p + ' see below\n\n## Grok CoS ask\n')], r'^NOASK ' if is_reply else r'^UNANSWERED .* ask_src=comment$')):
                (d / f'pr-{pr}.md').write_text(GREEN_FIXTURE.format(pr=pr), encoding='utf-8', newline='\n')
                (d / f'{pr}.comments.json').write_text(json.dumps(
                    [{'id': i, 'user': {'login': 'layibabalola'}, 'created_at': at, 'updated_at': at, 'body': b} for i, (at, b) in enumerate(rows, 1)]), encoding='utf-8')
                (d / f'{pr}.state.txt').write_text('OPEN', encoding='utf-8')
                want[pr] = (p, pattern)
        _, out, err = self.scan(*self.explicit_args(d))
        got = {int(m.group(1)): m.group(0) for m in re.finditer(r'(?m)^[A-Z]+ pr=(\d+)\b.*$', out)}
        self.assertEqual(sorted(got), sorted(want), out[-3000:] + err)
        for pr, (p, pattern) in want.items():
            with self.subTest(pr=pr, prefix=ascii(p)):
                self.assertRegex(got[pr], pattern)

    def test_k54_a_stamp_stands_alone_among_every_kind_of_character(self):
        # property row: a letter, mark, decimal digit or connector touching either end makes a longer token; anything else leaves the stamp alone.
        # The oracle is Python's unicodedata category; the sample holds long-assigned characters of every kind that markdown gives no meaning.
        sample = ('A\u00e9\u01c5\u02b0\u05d0\u0915'      # Lu Ll Lt Lm Lo
                  '\u0301\u093e\u0903\u20dd\u0488'         # Mn Mc Me
                  '5\u0663\u2160\u00b2\u00bd'                # Nd Nl No
                  '\u203f\u2040-\u2014(\u00ab)\u00bb,;/'    # Pc Pd Ps Pi Pe Pf Po
                  '+\u20ac\u00a9\u00a0\u200b\u00ad'          # Sm Sc So Zs Cf
                  '\U00010400\U0001D165\U0001D7CE\U0001F6A8\U0001D173\U000E0061')   # Lu Mc Nd So Cf Cf beyond U+FFFF
        # the format characters that show (Unicode Prepended_Concatenation_Mark); every other Cf shows nothing
        shown = '\u0600\u0601\u0602\u0603\u0604\u0605\u06dd\u070f\u0890\u0891\u08e2\U000110BD\U000110CD'
        docs, want = [], []
        for c in sample + shown:
            cat = 'So' if c in shown else unicodedata.category(c)
            alone = not (cat[0] in 'LM' or cat in ('Nd', 'Pc'))
            for raw in (c, f'&#x{ord(c):x};'):
                for text in (f'## Review (2026-12-19T10:00Z{raw} x)\n\nACK required.\n', f'## Review (x \u0915{raw}2026-12-19T10:00Z)\n\nACK required.\n'):
                    # an invisible character (Cf) is dropped, so before the stamp it leaves the letter touching it
                    ok = alone and not (cat == 'Cf' and '\u0915' in text)
                    docs.append((text, True))
                    want.append((True, ['2026-12-19T10:00:00Z'] if ok else []))
        self.assertGreaterEqual(len({unicodedata.category(c) for c in sample}), 23)
        for (text, _), g, w in zip(docs, self.read_documents(docs), want):
            with self.subTest(ascii(text)):
                self.assertEqual(g, w)

    def test_k49_a_refused_document_counts_by_its_time_never_by_its_order(self):
        # a refused owner comment / review matters only when it is newer than the newest known ask; every arrival order gives the same row
        def row(cid, hour, body, created=None):
            at = f'2026-12-18T{hour}:00:00Z'
            return {'id': cid, 'user': {'login': 'layibabalola'}, 'created_at': created or at, 'updated_at': at, 'body': body}

        refused = '>' * 400 + ' x\n\n## Grok CoS ask\n'
        ask = '## Grok CoS ask\n'
        old, mid, new = row(1, 16, refused), row(2, 17, ask), row(3, 18, refused)
        # a comment edited late: created before the ask, refused text newer than it (and the reverse), so creation order differs from edit order
        late_ask = row(4, 17, ask, created='2026-12-18T15:10:00Z')
        known = r'^UNANSWERED pr=\d+ .* ask_utc=2026-12-18T17:00:00Z .* ask_src=(review|comment)$'
        unknown = r'^UNKNOWN pr=\d+ reason=markdown-unparsable header_pr=\d+$'
        cases = [([old, mid], known), ([mid, old], known), ([mid, new], unknown), ([new, mid], unknown), ([old, late_ask], known), ([old], unknown)]
        d = self.tmp / 'order'
        d.mkdir()
        want = {}
        # an owner reply newer than the refused document answers it, whether or not it was an ask; an older reply does not
        ack17, ack19 = row(5, 17, 'ACK: fixed\n'), row(6, 19, 'ACK: fixed\n')
        answered = r'^ANSWERED pr=\d+ by=6 2026-12-18T19:00:00Z .* ask_src=comment$'
        # adversary b83666c0:A1: the reply prefix is case-sensitive, so `ack:` clears no refused document
        ask16, low19 = row(7, 16, ask), row(8, 19, 'ack: noted\n')
        for pr, rows, pattern in ((301, [old, ack19], r'^NOASK pr=301 '), (302, [mid, new, ack19], answered), (303, [new, ack17], unknown),
                                  (304, [ask16, ack17, new, low19], unknown), (305, [new, low19], unknown)):
            (d / f'pr-{pr}.md').write_text(GREEN_FIXTURE.format(pr=pr), encoding='utf-8', newline='\n')
            (d / f'{pr}.comments.json').write_text(json.dumps(rows), encoding='utf-8')
            (d / f'{pr}.state.txt').write_text('OPEN', encoding='utf-8')
            want[pr] = pattern
        for k, (rows, pattern) in enumerate(cases):
            for pr, reviews, comments in ((100 + k, rows, []), (200 + k, [], rows)):
                (d / f'pr-{pr}.md').write_text(GREEN_FIXTURE.format(pr=pr), encoding='utf-8', newline='\n')
                (d / f'{pr}.reviews.json').write_text(json.dumps(reviews), encoding='utf-8')
                (d / f'{pr}.comments.json').write_text(json.dumps(comments), encoding='utf-8')
                (d / f'{pr}.state.txt').write_text('OPEN', encoding='utf-8')
                want[pr] = pattern
        _, out, err = self.scan(*self.explicit_args(d))
        for pr, pattern in want.items():
            with self.subTest(pr=pr):
                got = [ln for ln in out.splitlines() if re.match(rf'^[A-Z]+ pr={pr}(?!\d)', ln)]
                self.assertEqual(len(got), 1, out[-3000:] + err)
                self.assertRegex(got[0], pattern)

    def test_k36_reading_edges(self):
        stamp = '2026-12-19T10:00:00Z'
        rows = [
            ('a section keeps its own line ends', '## Review (2026-12-19T10:00Z)\n\nACK\rrequired\n', True, [stamp]),
            ('<br>', '## Grok<br>CoS ask (2026-12-19T10:00Z)\n', True, [stamp]),
            ('<BR />', '## Grok<BR />CoS ask (2026-12-19T10:00Z)\n', True, [stamp]),
            ('escaped asterisks', '## \\*\\*Grok CoS ask (2026-12-19T10:00Z)\n', False, []),
            ('escaped bracket', '## \\[Grok CoS ask] (2026-12-19T10:00Z)\n', False, []),
            ('undefined reference', '## [Grok CoS ask][nope] (2026-12-19T10:00Z)\n', False, []),
            ('many open brackets', '## ' + '[' * 100 + 'Grok CoS ask (2026-12-19T10:00Z)\n', False, []),
            ('adjacent emoji', '## Grok CoS ask\U0001F6A8 (2026-12-19T10:00Z)\n', True, [stamp]),
            ('soft hyphen inside a longer word', '## Grok CoS ask&shy;response (2026-12-19T10:00Z)\n', False, []),
            ('zero-width space inside a word', '## Gr&#8203;ok CoS ask (2026-12-19T10:00Z)\n', True, [stamp]),
            ('image before the words', '## ![logo](https://example.invalid/x.png) Grok CoS ask (2026-12-19T10:00Z)\n', True, [stamp]),
            ('no date, then a stamp', '## Grok CoS ask (2026-13-45T10:00Z, 2026-12-19T10:00Z)\n', True, [stamp]),
            ('em dash', '## Grok CoS ask\u2014G7 (2026-12-19T10:00Z)\n', True, [stamp]),
            # adversary 56a75683:A2: most format characters show nothing and are dropped, on either side of U+FFFF; U+06DD shows, so it stays a separator
            ('visible format character ends the words', '## Grok CoS ask&#x06DD;ed (2026-12-19T10:00Z)\n', True, [stamp]),
            ('invisible format character beyond U+FFFF', '## Gr&#xE0061;ok CoS ask (2026-12-19T10:00Z)\n', True, [stamp]),
            ('invisible format character beyond U+FFFF, first', '## &#xE0001; Grok CoS ask (2026-12-19T10:00Z)\n', True, [stamp]),
            # guards for 56a75683:A1 (not a defect): GitHub, where these headings are read, drops these tags and attributes and SHOWS their text
            ('text in a template tag', '## <template>Grok CoS ask</template> <template>2026-12-19T10&#58;00Z</template>\n', True, [stamp]),
            ('text in a hidden span', '## <span hidden>Grok CoS ask</span> (2026-12-19T10:00Z)\n', True, [stamp]),
        ]
        got = self.read_documents([(t, False) for _, t, _, _ in rows])
        for (label, text, is_ask, stamps), g in zip(rows, got):
            with self.subTest(label):
                self.assertEqual(g, (is_ask, stamps), text[-120:])

    def test_k38_a_document_the_parser_refuses_is_unknown_never_a_guess(self):
        # Markdig refuses nesting deeper than 128, so such a document's headings are unknown: a decoy in a fence must not become an ask or a stamp,
        # and a real ask must not be lost. A text rule needs no headings, so it still decides a comment.
        deep = '>' * 400 + ' x\n\n'
        decoy = deep + '~~~\n## Grok CoS ask (2026-12-19T10:00Z)\n~~~\n'
        real = deep + '## Gr&#111;k CoS ask\n'
        utc = '2026-12-18T16:00:00Z'
        d = self.tmp / 'refused'
        d.mkdir()
        cases = {81: (decoy, None), 82: ('', decoy), 83: ('', real), 84: ('', deep + 'ACK required.\n'), 85: ('', deep + 'No heading here.\n')}
        for pr, (bus, comment) in cases.items():
            (d / f'pr-{pr}.md').write_text(GREEN_FIXTURE.format(pr=pr) + '\n' + bus, encoding='utf-8', newline='\n')
            rows = [] if comment is None else [{'id': pr, 'user': {'login': 'layibabalola'}, 'created_at': utc, 'updated_at': utc, 'body': comment}]
            (d / f'{pr}.comments.json').write_text(json.dumps(rows), encoding='utf-8')
            (d / f'{pr}.state.txt').write_text('OPEN', encoding='utf-8')
        # adversary b83666c0:A3: a refused bus file is UNKNOWN even when it holds no '#' at all
        (d / 'pr-86.md').write_text(GREEN_FIXTURE.format(pr=86).split('\n## Notes')[0] + '\n' + '>' * 400 + ' x\n', encoding='utf-8', newline='\n')
        (d / '86.comments.json').write_text('[]', encoding='utf-8')
        (d / '86.state.txt').write_text('OPEN', encoding='utf-8')
        code, out, err = self.scan(*self.explicit_args(d))
        got = [ln for ln in out.splitlines() if re.match(r'^[A-Z]+ pr=', ln)]
        self.assertEqual(len(got), 6, out + err)
        for ln, want in zip(got, (r'^UNKNOWN pr=81 reason=markdown-unparsable header_pr=81$', r'^UNKNOWN pr=82 reason=markdown-unparsable header_pr=82$',
                                  r'^UNKNOWN pr=83 reason=markdown-unparsable header_pr=83$', r'^UNANSWERED pr=84 .* ask_src=comment$', r'^NOASK pr=85 ',
                                  r'^UNKNOWN pr=86 reason=markdown-unparsable header_pr=86$')):
            with self.subTest(want):
                self.assertRegex(ln, want)
        self.assertEqual(code, 20, out + err)

    def test_k39_the_bus_file_headings_are_read_once(self):
        # one parser call in the script, and every question about the bus file after the first is asked with the headings already read
        code_lines = [ln for ln in self.script.read_text(encoding='utf-8').splitlines() if not ln.lstrip().startswith('#')]
        self.assertEqual(sum('[Markdig.Markdown]::Parse(' in ln for ln in code_lines), 1)
        bus = [ln.strip() for ln in code_lines if re.search(r'(HasAskText|Get-StampedAskTimes) \$e\.text', ln)]
        self.assertEqual(bus[0], '$busHeads = HasAskText $e.text -HeadingsOnly')
        self.assertEqual(len(bus), 5, bus)
        for ln in bus[1:]:
            self.assertIn('$busHeads', ln)

    def test_k37_generated_documents_match_how_they_were_built(self):
        # property test: spellings (entities, emphasis, inline and reference links), levels, indents, nesting, decoys in code and quotes, line ends
        rng = random.Random(20261222)
        docs = [generated_document(rng) for _ in range(600)]
        got = self.read_documents([(d[0], d[1]) for d in docs])
        bad = [(d, g) for d, g in zip(docs, got) if g != (d[2], d[3])]
        self.assertEqual(len(bad), 0, f'{len(bad)} of {len(docs)} documents misread; first: {bad[:1]}')
        # the sample holds both answers for both functions
        self.assertGreater(sum(1 for d in docs if d[2]), 100)
        self.assertGreater(sum(1 for d in docs if not d[2]), 100)
        self.assertGreater(sum(1 for d in docs if d[3]), 100)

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
