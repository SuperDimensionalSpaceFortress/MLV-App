"""Contract tests for the near-realtime PR ask watcher (PR-ASK-ETAG-WATCHER-NEAR-REALTIME-1).

tools/coordination/hub/watch-pr-asks.ps1 polls issues/<pr>/comments and pulls/<pr>/comments for every open factory PR with
per-endpoint ETags and prints one NEWASK line per new, unhandled owner-account ask. Every scenario runs against raw
`gh api -i` response fixtures written under a temp dir (or a fake gh.cmd); GitHub is never read and nothing is posted.
One scenario per filter case: owner ask, ACK: self-reply, DISTINGUISH:, marker, non-owner, duplicate id, 304 with no new
comments, unreadable call.
"""
import json
import os
import random
import re
import shutil
import subprocess
import sys
import tempfile
import time
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
HUB = ROOT / 'tools' / 'coordination' / 'hub'
WATCHER = HUB / 'watch-pr-asks.ps1'
SCAN = HUB / 'cos-open-ask-scan.ps1'

PWSH = ['pwsh.exe', '-NoLogo', '-NoProfile', '-NonInteractive', '-ExecutionPolicy', 'Bypass']
REPO = 'SuperDimensionalSpaceFortress/MLV-App'
OWNER = 'layibabalola'
MARKER = 'mlvapp-factory-ack'
T0 = '2026-12-12T01:00:00Z'
T1 = '2026-12-12T02:00:00Z'
T2 = '2026-12-12T03:00:00Z'
ASK = 'Dot ADVISORY.\n\nACK required: reply with `ACK: <plan or ETA>` or DISTINGUISH.'


def comment(cid, login, body, created=T0, updated=None):
    return {'id': cid, 'user': {'login': login}, 'body': body, 'created_at': created, 'updated_at': updated or created}


def resp(body, status='200 OK', etag='"e1"', link=None, raw_body=None):
    head = f'HTTP/2.0 {status}\r\nEtag: {etag}\r\nX-Ratelimit-Remaining: 4999\r\n'
    if link:
        head += f'Link: {link}\r\n'
    payload = raw_body if raw_body is not None else ('' if body is None else json.dumps(body))
    return head + '\r\n' + payload


def scratch_base():
    """A temp base OUTSIDE the worktree: the watcher refuses a state file inside it, and a lane's TEMP can sit under the worktree."""
    base = Path(tempfile.gettempdir()).resolve()
    if base == ROOT or ROOT in base.parents:
        base = ROOT.parent
    return base


class WatchCase(unittest.TestCase):
    def setUp(self):
        self.tmp = Path(tempfile.mkdtemp(prefix='pr-ask-watch-test-', dir=str(scratch_base())))
        self.addCleanup(shutil.rmtree, self.tmp, True)
        self.fx = self.tmp / 'fx'
        self.fx.mkdir()
        self.state = self.tmp / 'state' / 'watch-state.json'

    # ---- fixture writers -------------------------------------------------------------------------------------------
    def put(self, name, text):
        (self.fx / f'{name}.resp.txt').write_text(text, encoding='utf-8', newline='')

    def open_list(self, *prs, status='200 OK', etag='"L1"'):
        rows = [{'number': n, 'head': {'ref': ref}} for n, ref in prs]
        self.put('open-prs', resp(rows if status.startswith('200') else None, status=status, etag=etag))

    def issues(self, n, rows, **kw):
        self.put(f'issues-{n}', resp(rows if kw.get('status', '200').startswith('200') else None, **kw))

    def pulls(self, n, rows, **kw):
        self.put(f'pulls-{n}', resp(rows if kw.get('status', '200').startswith('200') else None, **kw))

    def requests(self):
        p = self.fx / 'requests.log'
        return p.read_text(encoding='utf-8').splitlines() if p.exists() else []

    # ---- runner ----------------------------------------------------------------------------------------------------
    def run_watch(self, *args, script=WATCHER, state=True, extra_env=None, timeout=300, owner=OWNER):
        self.assertTrue(script.exists(), f'{script} does not exist')
        cmd = [*PWSH, '-File', str(script), '-Repo', REPO, '-OwnerLogin', owner]
        if state:
            cmd += ['-StateFile', str(self.state)]
        cmd += list(args)
        env = {**os.environ, 'GH_TOKEN': 'invalid-token-hermetic-suite', 'GITHUB_TOKEN': 'invalid-token-hermetic-suite'}
        env.update(extra_env or {})
        r = subprocess.run(cmd, text=True, capture_output=True, timeout=timeout, cwd=str(self.tmp), env=env)
        return r.returncode, r.stdout, r.stderr

    def watch(self, *args, **kw):
        return self.run_watch('-FixtureDir', str(self.fx), *args, **kw)

    def newasks(self, out):
        return [l for l in out.splitlines() if l.startswith('NEWASK ')]


class TestFilterCases(WatchCase):
    def test_owner_ask_wakes_once_with_typed_line(self):
        self.open_list((101, 'product/CARD-A-1'))
        self.issues(101, [comment(9001, OWNER, ASK)])
        self.pulls(101, [])
        code, out, err = self.watch()
        self.assertEqual(code, 10, out + err)
        self.assertEqual(self.newasks(out), [
            f'NEWASK pr=101 branch=product/CARD-A-1 src=issue comment=9001 created={T0} updated={T0}'])
        self.assertRegex(out, r'(?m)^WATCH_DONE new=1 unknown=0 ')

    def test_self_reply_with_ack_prefix_is_not_an_ask(self):
        self.open_list((102, 'product/CARD-B-1'))
        self.issues(102, [comment(9002, OWNER, 'ACK: plan below. The ask said ACK required and DISTINGUISH.')])
        self.pulls(102, [])
        code, out, err = self.watch()
        self.assertEqual(code, 0, out + err)
        self.assertEqual(self.newasks(out), [])

    def test_self_reply_with_distinguish_prefix_is_not_an_ask(self):
        self.open_list((103, 'product/CARD-C-1'))
        self.issues(103, [comment(9003, OWNER, '  \nDISTINGUISH: ACK required does not apply here.')])
        self.pulls(103, [])
        code, out, err = self.watch()
        self.assertEqual(code, 0, out + err)
        self.assertEqual(self.newasks(out), [])

    def test_factory_marker_is_not_an_ask_even_when_it_quotes_one(self):
        self.open_list((104, 'product/CARD-D-1'))
        body = f'Summary of the reply\n\n> ACK required: ACK: <plan or ETA>\n\n<!-- {MARKER} -->'
        self.issues(104, [comment(9004, OWNER, body)])
        self.pulls(104, [])
        code, out, err = self.watch()
        self.assertEqual(code, 0, out + err)
        self.assertEqual(self.newasks(out), [])

    def test_non_owner_comment_is_ignored_and_login_alone_never_filters_the_owner(self):
        self.open_list((105, 'product/CARD-E-1'))
        self.issues(105, [comment(9005, 'someone-else', ASK), comment(9006, OWNER, ASK, created=T1)])
        self.pulls(105, [])
        code, out, err = self.watch()
        self.assertEqual(code, 10, out + err)
        self.assertEqual([l.split()[4] for l in self.newasks(out)], ['comment=9006'])

    def test_duplicate_id_in_one_response_and_across_runs_wakes_once(self):
        self.open_list((106, 'product/CARD-F-1'))
        dup = comment(9007, OWNER, ASK)
        self.issues(106, [dup, dup])
        self.pulls(106, [])
        code, out, err = self.watch()
        self.assertEqual(code, 10, out + err)
        self.assertEqual(len(self.newasks(out)), 1, out)
        # second run, same content but a new etag (so a 200 again): the id is already emitted
        self.issues(106, [dup, dup], etag='"e2"')
        code, out, err = self.watch()
        self.assertEqual(code, 0, out + err)
        self.assertEqual(self.newasks(out), [])

    def test_304_with_no_new_comments_sends_the_etag_and_wakes_nothing(self):
        self.open_list((107, 'product/CARD-G-1'))
        self.issues(107, [comment(9008, OWNER, ASK)], etag='"iss-7"')
        self.pulls(107, [], etag='"pul-7"')
        code, out, err = self.watch()
        self.assertEqual(code, 10, out + err)
        (self.fx / 'requests.log').unlink()
        self.open_list((107, 'product/CARD-G-1'), status='304 Not Modified', etag='"L1"')
        self.issues(107, None, status='304 Not Modified', etag='"iss-7"')
        self.pulls(107, None, status='304 Not Modified', etag='"pul-7"')
        code, out, err = self.watch()
        self.assertEqual(code, 0, out + err)
        self.assertEqual(self.newasks(out), [])
        self.assertRegex(out, r'(?m)^WATCH_DONE new=0 unknown=0 .*not_modified=3\b')
        reqs = self.requests()
        self.assertIn('GET issues-107 page=1 inm="iss-7"', reqs)
        self.assertIn('GET pulls-107 page=1 inm="pul-7"', reqs)
        self.assertIn('GET open-prs page=1 inm="L1"', reqs)

    def test_unreadable_call_is_unknown_never_no_asks(self):
        self.open_list((108, 'product/CARD-H-1'))
        self.issues(108, [])
        self.put('pulls-108', 'FAIL')
        code, out, err = self.watch()
        self.assertEqual(code, 20, out + err)
        self.assertRegex(out, r'(?m)^UNKNOWN pr=108 reason=\S+')
        self.assertEqual(self.newasks(out), [])

    def test_missing_fixture_and_error_status_are_unknown(self):
        self.open_list((109, 'product/CARD-I-1'))
        self.issues(109, [], status='502 Bad Gateway')
        # pulls-109 file absent
        code, out, err = self.watch()
        self.assertEqual(code, 20, out + err)
        self.assertRegex(out, r'(?m)^UNKNOWN pr=109 reason=')

    def test_open_list_failure_is_blind_exit_20(self):
        self.put('open-prs', 'FAIL')
        code, out, err = self.watch()
        self.assertEqual(code, 20, out + err)
        self.assertRegex(out, r'(?m)^UNKNOWN pr=- reason=open-pr-list-')

    def test_304_without_a_cached_body_is_unknown(self):
        self.open_list((110, 'product/CARD-J-1'))
        self.issues(110, None, status='304 Not Modified')
        self.pulls(110, [])
        code, out, err = self.watch()
        self.assertEqual(code, 20, out + err)
        self.assertRegex(out, r'(?m)^UNKNOWN pr=110 reason=not-modified-without-cache')

    def test_unparsable_body_and_row_without_time_are_unknown(self):
        self.open_list((111, 'product/CARD-K-1'), (112, 'product/CARD-L-1'))
        self.put('issues-111', resp(None, raw_body='{"message":"Not Found"}'))
        self.pulls(111, [])
        bad = comment(9009, OWNER, ASK)
        del bad['created_at']
        self.issues(112, [bad])
        self.pulls(112, [])
        code, out, err = self.watch()
        self.assertEqual(code, 20, out + err)
        self.assertRegex(out, r'(?m)^UNKNOWN pr=111 reason=comments-unparsable')
        self.assertRegex(out, r'(?m)^UNKNOWN pr=112 reason=comments-unparsable')
        self.assertEqual(self.newasks(out), [])


class TestHandledAndSurfaces(WatchCase):
    def test_ask_answered_by_a_later_owner_ack_is_not_woken(self):
        self.open_list((120, 'product/CARD-M-1'))
        self.issues(120, [comment(9100, OWNER, ASK, created=T0), comment(9101, OWNER, 'ACK: on it, ETA 1h', created=T1)])
        self.pulls(120, [])
        code, out, err = self.watch()
        self.assertEqual(code, 0, out + err)
        self.assertEqual(self.newasks(out), [])

    def test_an_ack_older_than_the_ask_does_not_answer_it(self):
        self.open_list((121, 'product/CARD-N-1'))
        self.issues(121, [comment(9102, OWNER, 'ACK: earlier plan', created=T0), comment(9103, OWNER, ASK, created=T1)])
        self.pulls(121, [])
        code, out, err = self.watch()
        self.assertEqual(code, 10, out + err)
        self.assertEqual(len(self.newasks(out)), 1)

    def test_inline_review_comment_ask_wakes_and_an_issue_ack_answers_it(self):
        self.open_list((122, 'product/CARD-O-1'))
        self.issues(122, [])
        self.pulls(122, [comment(9200, OWNER, ASK, created=T0)])
        code, out, err = self.watch()
        self.assertEqual(code, 10, out + err)
        self.assertIn(f'NEWASK pr=122 branch=product/CARD-O-1 src=review comment=9200 created={T0} updated={T0}', out)
        self.issues(122, [comment(9201, OWNER, 'ACK: fixing in next push', created=T1)], etag='"e2"')
        code, out, err = self.watch('-AssertNoUnhandled', '122')
        self.assertEqual(code, 0, out + err)

    def test_an_ack_inside_a_review_thread_does_not_answer(self):
        self.open_list((123, 'product/CARD-P-1'))
        self.issues(123, [])
        self.pulls(123, [comment(9300, OWNER, ASK, created=T0), comment(9301, OWNER, 'ACK: in thread', created=T1)])
        code, out, err = self.watch('-AssertNoUnhandled', '123')
        self.assertEqual(code, 10, out + err)
        self.assertRegex(out, r'(?m)^UNHANDLED pr=123 src=review comment=9300 ask_utc=')

    def test_branch_filter_polls_only_factory_branches(self):
        self.open_list((130, 'product/CARD-Q-1'), (131, 'feature/by-hand'))
        self.issues(130, [])
        self.pulls(130, [])
        self.issues(131, [comment(9400, OWNER, ASK)])
        self.pulls(131, [])
        code, out, err = self.watch()
        self.assertEqual(code, 0, out + err)
        self.assertFalse([r for r in self.requests() if '131' in r], self.requests())
        code, out, err = self.watch('-BranchPrefix', 'feature/')
        self.assertEqual(code, 10, out + err)
        self.assertIn('pr=131', out)

    def test_multi_page_endpoint_reads_every_page_and_is_never_trusted_to_a_304(self):
        self.open_list((140, 'product/CARD-R-1'))
        self.put('issues-140', resp([comment(9500, OWNER, 'ACK: first page', created=T0)],
                                    link='<https://api.github.com/x?page=2>; rel="next", <https://api.github.com/x?page=2>; rel="last"'))
        self.put('issues-140.p2', resp([comment(9501, OWNER, ASK, created=T1)]))
        self.pulls(140, [])
        code, out, err = self.watch()
        self.assertEqual(code, 10, out + err)
        self.assertIn('comment=9501', out)
        (self.fx / 'requests.log').unlink()
        self.watch()
        self.assertIn('GET issues-140 page=1 inm=-', self.requests())

    def test_a_truncated_page_chain_is_unknown(self):
        self.open_list((141, 'product/CARD-S-1'))
        self.put('issues-141', resp([], link='<https://api.github.com/x?page=2>; rel="next"'))
        # page 2 absent = unreadable
        self.pulls(141, [])
        code, out, err = self.watch()
        self.assertEqual(code, 20, out + err)
        self.assertRegex(out, r'(?m)^UNKNOWN pr=141 reason=')


class TestAssertMode(WatchCase):
    def test_assert_exits_10_while_an_ask_is_unanswered_and_0_after_the_ack(self):
        self.open_list((150, 'product/CARD-T-1'))
        self.issues(150, [comment(9600, OWNER, ASK)])
        self.pulls(150, [])
        code, out, err = self.watch('-AssertNoUnhandled', '150')
        self.assertEqual(code, 10, out + err)
        self.assertRegex(out, rf'(?m)^UNHANDLED pr=150 src=issue comment=9600 ask_utc={T0}')
        self.assertRegex(out, r'(?m)^ASSERT pr=150 unhandled=1 unknown=0$')
        self.issues(150, [comment(9600, OWNER, ASK), comment(9601, OWNER, 'DISTINGUISH: not applicable', created=T1)], etag='"e2"')
        code, out, err = self.watch('-AssertNoUnhandled', '150')
        self.assertEqual(code, 0, out + err)
        self.assertRegex(out, r'(?m)^ASSERT pr=150 unhandled=0 unknown=0$')

    def test_assert_is_unknown_not_clean_when_a_call_fails(self):
        self.open_list((151, 'product/CARD-U-1'))
        self.issues(151, [])
        self.put('pulls-151', 'FAIL')
        code, out, err = self.watch('-AssertNoUnhandled', '151')
        self.assertEqual(code, 20, out + err)
        self.assertRegex(out, r'(?m)^ASSERT pr=151 unhandled=0 unknown=1$')

    def test_assert_works_from_the_cache_on_a_304_and_does_not_touch_the_state_or_the_wake_dedupe(self):
        self.open_list((152, 'product/CARD-V-1'))
        self.issues(152, [comment(9700, OWNER, ASK)], etag='"i"')
        self.pulls(152, [], etag='"p"')
        # assert first, with no state file: it must not create one
        code, out, err = self.watch('-AssertNoUnhandled', '152')
        self.assertEqual(code, 10, out + err)
        self.assertFalse(self.state.exists())
        # the watcher still wakes (assert did not consume the wake), then 304s keep the assert honest from the cache
        code, out, err = self.watch()
        self.assertEqual(code, 10, out + err)
        before = self.state.read_bytes()
        self.issues(152, None, status='304 Not Modified', etag='"i"')
        self.pulls(152, None, status='304 Not Modified', etag='"p"')
        code, out, err = self.watch('-AssertNoUnhandled', '152')
        self.assertEqual(code, 10, out + err)
        self.assertEqual(self.state.read_bytes(), before)

    def test_assert_on_a_pr_that_is_not_open_is_unknown(self):
        self.open_list((153, 'product/CARD-W-1'))
        code, out, err = self.watch('-AssertNoUnhandled', '999')
        self.assertEqual(code, 20, out + err)
        self.assertRegex(out, r'(?m)^UNKNOWN pr=999 reason=pr-not-open')


class TestInfrastructure(WatchCase):
    def test_state_file_inside_the_worktree_is_refused(self):
        self.open_list()
        code, out, err = self.run_watch('-FixtureDir', str(self.fx), '-StateFile', str(ROOT / 'tmp-watch-state.json'), state=False)
        self.assertEqual(code, 2, out + err)
        self.assertIn('state-file-inside-worktree', out + err)
        self.assertFalse((ROOT / 'tmp-watch-state.json').exists())

    def test_the_ask_test_is_the_scans_own_function_not_a_second_regex(self):
        # a copy of the scan whose HasAskText never matches: an owner ask must then not wake
        text = SCAN.read_text(encoding='utf-8')
        patched = re.sub(r'(?m)^(function HasAskText\(.*\) \{)$', r'\1\n    return $false', text, count=1)
        self.assertNotEqual(text, patched)
        scan_copy = self.tmp / 'scan-never-asks.ps1'
        scan_copy.write_text(patched, encoding='utf-8', newline='\n')
        self.open_list((160, 'product/CARD-X-1'))
        self.issues(160, [comment(9800, OWNER, ASK)])
        self.pulls(160, [])
        code, out, err = self.watch('-ScanScript', str(scan_copy))
        self.assertEqual(code, 0, out + err)
        self.assertEqual(self.newasks(out), [])
        code, out, err = self.watch('-ScanScript', str(SCAN), '-AssertNoUnhandled', '160')
        self.assertEqual(code, 10, out + err)

    def test_a_scan_without_hasasktext_is_blind(self):
        scan_copy = self.tmp / 'scan-empty.ps1'
        scan_copy.write_text('# no ask test here\nexit 0\n', encoding='utf-8')
        self.open_list((161, 'product/CARD-Y-1'))
        code, out, err = self.watch('-ScanScript', str(scan_copy))
        self.assertEqual(code, 20, out + err)
        self.assertRegex(out, r'(?m)^UNKNOWN pr=- reason=ask-detector-missing')

    def test_loop_dedupes_inside_one_process(self):
        self.open_list((162, 'product/CARD-Z-1'))
        self.issues(162, [comment(9900, OWNER, ASK)])
        self.pulls(162, [])
        code, out, err = self.watch('-Loop', '-IntervalSec', '0', '-MaxPasses', '2')
        self.assertEqual(len(self.newasks(out)), 1, out)
        self.assertEqual(len(re.findall(r'(?m)^WATCH ', out)), 2, out)

    def test_an_unreadable_state_file_is_reported_and_replaced(self):
        self.state.parent.mkdir(parents=True)
        self.state.write_text('{not json', encoding='utf-8')
        self.open_list((163, 'product/CARD-AA-1'))
        self.issues(163, [])
        self.pulls(163, [])
        code, out, err = self.watch()
        self.assertEqual(code, 20, out + err)
        self.assertRegex(out, r'(?m)^UNKNOWN pr=- reason=state-unreadable')
        json.loads(self.state.read_text(encoding='utf-8'))

    def test_live_path_reads_the_status_line_not_the_exit_code(self):
        # first a fixture run seeds etags and caches, then a fake gh.cmd answers 304 and exits 1 for every call (as the real gh does)
        self.open_list((170, 'product/CARD-AB-1'), etag='"e1"')
        self.issues(170, [comment(9950, OWNER, ASK)])
        self.pulls(170, [])
        code, out, err = self.watch()
        self.assertEqual(code, 10, out + err)
        fake = self.tmp / 'gh.cmd'
        # the three cached endpoints hold the same tag ("e1"), so one fixed echo is the tag every request sent: a 304 that echoes another tag, or none, is refused (r6 H1, pass 6 A4)
        fake.write_text('@echo off\r\necho HTTP/2.0 304 Not Modified\r\necho Etag: "e1"\r\necho.\r\nexit /b 1\r\n', encoding='ascii', newline='')
        code, out, err = self.run_watch('-GhExe', str(fake))
        self.assertEqual(code, 0, out + err)
        self.assertRegex(out, r'(?m)^WATCH_DONE new=0 unknown=0 .*not_modified=3\b')

    def test_a_hung_gh_is_killed_and_reported_unknown(self):
        fake = self.tmp / 'gh-hang.cmd'
        fake.write_text('@echo off\r\nping -n 60 127.0.0.1 >nul\r\n', encoding='ascii', newline='')
        t = time.time()
        code, out, err = self.run_watch('-GhExe', str(fake), '-GhTimeoutSec', '2')
        self.assertLess(time.time() - t, 45)
        self.assertEqual(code, 20, out + err)
        self.assertRegex(out, r'(?m)^UNKNOWN pr=- reason=open-pr-list-.*TIMEOUT')


LINK = 'https://github.com/SuperDimensionalSpaceFortress/MLV-App/pull/200#issuecomment-'


def link(pr):
    """A comment URL on PR <pr> of this repo: a URL that names another PR or repo names nothing here (r5 A3)."""
    return f'https://github.com/{REPO}/pull/{pr}#issuecomment-'

ASK_A = ('Dot ADVISORY first.\n\nBlocker alpha: the retry loop drops the first frame on resume.\n\n'
         'ACK required: reply with `ACK: <plan or ETA>` or DISTINGUISH.')
ASK_B = ('Dot ADVISORY second.\n\nBlocker beta: the manifest hash ignores the trailing newline.\n\n'
         'ACK required: reply with `ACK: <plan or ETA>` or DISTINGUISH.')
ID_A, ID_B = 5000001, 5000002


class TestReplyTargeting(WatchCase):
    """Dot pr-1072 blocker: a reply resolves an ask only when it names that ask; a bare ACK resolves only the sole open ask before it."""

    def woken(self, out):
        return [re.search(r'comment=(\d+)', l).group(1) for l in self.newasks(out)]

    def unhandled(self, out):
        return re.findall(r'(?m)^UNHANDLED pr=\d+ src=\w+ comment=(\d+)', out)

    def two_asks(self, pr, *answers, etag='"e1"'):
        self.open_list((pr, f'product/CARD-T{pr}'))
        rows = [comment(ID_A, OWNER, ASK_A, created=T0), comment(ID_B, OWNER, ASK_B, created=T1), *answers]
        self.issues(pr, rows, etag=etag)
        self.pulls(pr, [])

    def both_modes(self, pr, expect_open):
        code, out, err = self.watch('-AssertNoUnhandled', str(pr))
        self.assertEqual(self.unhandled(out), [str(i) for i in expect_open], out + err)
        self.assertEqual(code, 10 if expect_open else 0, out + err)
        code, out, err = self.watch()
        self.assertEqual(self.woken(out), [str(i) for i in expect_open], out + err)
        self.assertEqual(code, 10 if expect_open else 0, out + err)

    def test_a_two_asks_an_ack_naming_only_the_second_leaves_the_first_unhandled_by_url(self):
        self.two_asks(200, comment(5000003, OWNER, f'ACK: fixing beta now, see {LINK}{ID_B}', created=T2))
        self.both_modes(200, [ID_A])

    def test_a_two_asks_an_ack_naming_only_the_second_leaves_the_first_unhandled_by_comment_id(self):
        self.two_asks(201, comment(5000003, OWNER, f'ACK: plan for comment {ID_B}: one hour', created=T2))
        self.both_modes(201, [ID_A])

    def test_a_two_asks_an_ack_quoting_a_line_only_the_second_has_leaves_the_first_unhandled(self):
        quoted = '> Blocker beta: the manifest hash ignores the trailing newline.\n\nACK: on it, ETA 1h'
        self.two_asks(202, comment(5000003, OWNER, quoted, created=T2))
        self.both_modes(202, [ID_A])

    def test_a_ack_quoting_only_the_line_both_asks_share_is_ambiguous_and_resolves_neither(self):
        quoted = '> ACK required: reply with `ACK: <plan or ETA>` or DISTINGUISH.\n\nACK: on it'
        self.two_asks(203, comment(5000003, OWNER, quoted, created=T2))
        self.both_modes(203, [ID_A, ID_B])

    def test_a_ack_naming_both_asks_resolves_both(self):
        self.two_asks(204, comment(5000003, OWNER, f'ACK: both, {link(204)}{ID_A} and {link(204)}{ID_B}', created=T2))
        self.both_modes(204, [])

    def test_a_ack_naming_a_comment_that_is_not_an_ask_resolves_nothing_even_with_one_open_ask(self):
        self.open_list((205, 'product/CARD-T205'))
        self.issues(205, [comment(ID_A, OWNER, ASK_A, created=T0), comment(5000003, OWNER, f'ACK: see {link(205)}7777777', created=T2)])
        self.pulls(205, [])
        self.both_modes(205, [ID_A])

    def test_b_two_asks_one_untargeted_ack_keeps_both_open(self):
        self.two_asks(210, comment(5000003, OWNER, 'ACK: on it, ETA 1h', created=T2))
        self.both_modes(210, [ID_A, ID_B])

    def test_b_a_marker_reply_without_a_target_is_also_untargeted(self):
        self.two_asks(211, comment(5000003, OWNER, f'Done.\n\n<!-- {MARKER} -->', created=T2))
        self.both_modes(211, [ID_A, ID_B])

    def test_c_one_ask_one_untargeted_ack_is_resolved(self):
        self.open_list((220, 'product/CARD-T220'))
        self.issues(220, [comment(ID_A, OWNER, ASK_A, created=T0), comment(5000003, OWNER, 'ACK: on it, ETA 1h', created=T2)])
        self.pulls(220, [])
        self.both_modes(220, [])

    def test_c_an_untargeted_ack_resolves_the_sole_ask_left_after_a_targeted_ack_took_the_other(self):
        self.two_asks(221, comment(5000003, OWNER, f'ACK: alpha first {link(221)}{ID_A}', created=T2),
                      comment(5000004, OWNER, 'ACK: and the rest, ETA 2h', created='2026-12-12T04:00:00Z'))
        self.both_modes(221, [])

    def test_c_an_untargeted_ack_older_than_a_second_ask_does_not_reach_it(self):
        self.open_list((222, 'product/CARD-T222'))
        self.issues(222, [comment(ID_A, OWNER, ASK_A, created=T0), comment(5000003, OWNER, 'ACK: first one', created=T1),
                          comment(ID_B, OWNER, ASK_B, created=T2)])
        self.pulls(222, [])
        self.both_modes(222, [ID_B])

    def test_a_review_thread_ask_is_resolved_by_an_issue_ack_that_names_it(self):
        self.open_list((223, 'product/CARD-T223'))
        # a review comment's URL fragment is #discussion_r<id> (r5 pass 3 A5: an #issuecomment- link names an issue comment only)
        self.issues(223, [comment(5000003, OWNER, f'ACK: inline one, https://github.com/{REPO}/pull/223#discussion_r{ID_A}', created=T2)])
        self.pulls(223, [comment(ID_A, OWNER, ASK_A, created=T0), comment(ID_B, OWNER, ASK_B, created=T1)])
        self.both_modes(223, [ID_B])

    def test_the_targets_survive_the_state_cache_on_a_304(self):
        self.two_asks(224, comment(5000003, OWNER, f'ACK: beta only {link(224)}{ID_B}', created=T2), etag='"i"')
        code, out, err = self.watch()
        self.assertEqual(self.woken(out), [str(ID_A)], out + err)
        self.issues(224, None, status='304 Not Modified', etag='"i"')
        self.pulls(224, None, status='304 Not Modified', etag='"e1"')   # the tag the pulls read was cached under (a 304 echoes it, r6 H1)
        self.open_list((224, 'product/CARD-T224'), status='304 Not Modified', etag='"L1"')
        code, out, err = self.watch('-AssertNoUnhandled', '224')
        self.assertEqual(self.unhandled(out), [str(ID_A)], out + err)
        self.assertEqual(code, 10, out + err)

    def test_d_an_ask_edited_after_it_was_emitted_wakes_again_once_per_revision(self):
        self.open_list((230, 'product/CARD-T230'))
        self.issues(230, [comment(ID_A, OWNER, ASK_A, created=T0)], etag='"r0"')
        self.pulls(230, [])
        code, out, err = self.watch()
        self.assertEqual(code, 10, out + err)
        self.assertEqual(self.newasks(out), [f'NEWASK pr=230 branch=product/CARD-T230 src=issue comment={ID_A} created={T0} updated={T0}'])
        code, out, err = self.watch()
        self.assertEqual(self.newasks(out), [], 'same revision: no second wake')
        self.issues(230, [comment(ID_A, OWNER, ASK_A + '\n\nEdited: one more blocker.', created=T0, updated=T1)], etag='"r1"')
        code, out, err = self.watch()
        self.assertEqual(code, 10, out + err)
        self.assertEqual(self.newasks(out), [f'NEWASK pr=230 branch=product/CARD-T230 src=issue comment={ID_A} created={T0} updated={T1}'])
        code, out, err = self.watch()
        self.assertEqual(self.newasks(out), [], 'same revision again: still one wake')
        self.issues(230, [comment(ID_A, OWNER, ASK_A + '\n\nEdited again.', created=T0, updated=T2)], etag='"r2"')
        code, out, err = self.watch()
        self.assertEqual(len(self.newasks(out)), 1, out)
        self.assertIn(f'updated={T2}', self.newasks(out)[0])

    # ---- Dot r2 B2: a bare ACK is judged against the asks as they stood when it was posted ---------------------------------
    def test_e_ambiguous_bare_ack_then_edit_b_keeps_a_open_and_wakes_only_the_new_b_revision(self):
        # A and B open -> bare ACK (two asks stood: it resolves neither) -> edit B: A must stay open (the old ACK never transfers to it)
        # and B's new revision wakes once; A, already woken, does not wake again.
        T_EDIT = '2026-12-12T05:00:00Z'
        self.two_asks(240, comment(5000003, OWNER, 'ACK: on it, ETA 1h', created=T2), etag='"b0"')
        code, out, err = self.watch()
        self.assertEqual(self.woken(out), [str(ID_A), str(ID_B)], out + err)
        self.issues(240, [comment(ID_A, OWNER, ASK_A, created=T0), comment(ID_B, OWNER, ASK_B + '\n\nEdited: one more blocker.', created=T1, updated=T_EDIT),
                          comment(5000003, OWNER, 'ACK: on it, ETA 1h', created=T2)], etag='"b1"')
        code, out, err = self.watch('-AssertNoUnhandled', '240')
        self.assertEqual(self.unhandled(out), [str(ID_A), str(ID_B)], out + err)
        self.assertEqual(code, 10, out + err)
        code, out, err = self.watch()
        self.assertEqual(self.woken(out), [str(ID_B)], 'only the new B revision wakes: ' + out + err)
        self.assertIn(f'updated={T_EDIT}', self.newasks(out)[0])
        code, out, err = self.watch()
        self.assertEqual(self.woken(out), [], 'same revisions: no further wake')
        code, out, err = self.watch('-AssertNoUnhandled', '240')
        self.assertEqual(self.unhandled(out), [str(ID_A), str(ID_B)], out + err)

    def test_e_a_second_bare_ack_after_the_edit_still_resolves_neither(self):
        T_EDIT = '2026-12-12T05:00:00Z'
        self.open_list((241, 'product/CARD-T241'))
        self.issues(241, [comment(ID_A, OWNER, ASK_A, created=T0), comment(ID_B, OWNER, ASK_B + '\n\nEdited.', created=T1, updated=T_EDIT),
                          comment(5000003, OWNER, 'ACK: on it, ETA 1h', created=T2), comment(5000004, OWNER, 'ACK: again, ETA 2h', created='2026-12-12T06:00:00Z')])
        self.pulls(241, [])
        self.both_modes(241, [ID_A, ID_B])

    def test_e_a_bare_ack_never_resolves_the_edited_sole_ask_it_stood_before(self):
        # one ask, a bare ACK, then the ask is edited: the ACK answered the old revision only
        self.open_list((242, 'product/CARD-T242'))
        self.issues(242, [comment(ID_A, OWNER, ASK_A + '\n\nEdited.', created=T0, updated='2026-12-12T05:00:00Z'), comment(5000003, OWNER, 'ACK: on it, ETA 1h', created=T2)])
        self.pulls(242, [])
        self.both_modes(242, [ID_A])

    def test_e_the_same_holds_when_b_is_a_review_thread_ask(self):
        T_EDIT = '2026-12-12T05:00:00Z'
        self.open_list((243, 'product/CARD-T243'))
        self.issues(243, [comment(ID_A, OWNER, ASK_A, created=T0), comment(5000003, OWNER, 'ACK: on it, ETA 1h', created=T2)])
        self.pulls(243, [comment(ID_B, OWNER, ASK_B + '\n\nEdited.', created=T1, updated=T_EDIT)])
        self.both_modes(243, [ID_A, ID_B])

    def test_e_an_ack_quoting_a_line_that_b_edited_away_is_untargeted_and_never_lands_on_a(self):
        # the ACK quoted B's old blocker line; B was then rewritten, so the line no longer names any ask: it reads as a bare ACK over the two asks that stood
        T_EDIT = '2026-12-12T05:00:00Z'
        self.open_list((245, 'product/CARD-T245'))
        b_new = 'Dot ADVISORY second, revised.\n\nBlocker gamma: the lock file is never released on abort.\n\nACK required: reply with `ACK: <plan or ETA>` or DISTINGUISH.'
        quoted = '> Blocker beta: the manifest hash ignores the trailing newline.\n\nACK: on it, ETA 1h'
        self.issues(245, [comment(ID_A, OWNER, ASK_A, created=T0), comment(ID_B, OWNER, b_new, created=T1, updated=T_EDIT), comment(5000003, OWNER, quoted, created=T2)])
        self.pulls(245, [])
        self.both_modes(245, [ID_A, ID_B])

    def test_e_an_ask_posted_after_the_bare_ack_is_not_counted_among_the_asks_that_stood(self):
        # A (T0), bare ACK (T1), B (T2): only A stood when the ACK was posted, so it resolves A and never reaches B
        self.open_list((244, 'product/CARD-T244'))
        self.issues(244, [comment(ID_A, OWNER, ASK_A, created=T0), comment(5000003, OWNER, 'ACK: first one', created=T1), comment(ID_B, OWNER, ASK_B, created=T2)])
        self.pulls(244, [])
        self.both_modes(244, [ID_B])

    # ---- G4: the answer test is NOT shared with the scan, so the divergence is pinned (successor COS-SCAN-QUOTE-REPLY-ACK-1) ----
    QUOTE_REPLY_ACK = '> Blocker alpha: the retry loop drops the first frame on resume.\n\nACK: on it, ETA 1h'
    LIVE_SCAN = Path(r'C:\!Layi Wkspc\MLV-App\.claude-state\fleet-runs\hub-tools\cos-open-ask-scan.ps1')

    def scan_answer_patterns(self, script):
        """Every string literal in <script> that is an ACK/DISTINGUISH answer test, and whether `-cmatch` on QUOTE_REPLY_ACK accepts it (what the scan decides)."""
        ps = r'''
$tok = $null; $perr = $null
$ast = [Management.Automation.Language.Parser]::ParseFile($env:AST_FILE, [ref]$tok, [ref]$perr)
foreach ($s in $ast.FindAll({ param($a) $a -is [Management.Automation.Language.StringConstantExpressionAst] -and $a.Value -like '*(ACK|DISTINGUISH):*' }, $true)) {
    "PATTERN@@$($s.Value)@@$($env:QUOTE_REPLY_BODY -cmatch $s.Value)"
}
'''
        r = subprocess.run([*PWSH, '-Command', ps], text=True, capture_output=True, timeout=120,
                           env={**os.environ, 'AST_FILE': str(script), 'QUOTE_REPLY_BODY': self.QUOTE_REPLY_ACK})
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        return [tuple(l.split("@@")[1:]) for l in r.stdout.splitlines() if l.startswith("PATTERN@@")]

    def test_g4_pin_the_scan_does_not_skip_quote_lines_but_the_watcher_does(self):
        scans = [SCAN] + ([self.LIVE_SCAN] if self.LIVE_SCAN.exists() else [])
        for scan in scans:
            pats = self.scan_answer_patterns(scan)
            self.assertGreaterEqual(len(pats), 1, f"{scan}: no inline answer test found: {pats}")
            for pat, accepts in pats:
                self.assertEqual(pat, r'^\s*(ACK|DISTINGUISH):', f'{scan}: the scan answer test changed: successor COS-SCAN-QUOTE-REPLY-ACK-1 may be done; retire this pin')
                self.assertEqual(accepts, 'False', f'{scan}: the scan now reads a quote-reply ACK as an answer; retire this pin (COS-SCAN-QUOTE-REPLY-ACK-1)')
        # the watcher, on the very same body, reads it as an answer to the ask whose line it quotes
        self.open_list((250, 'product/CARD-T250'))
        self.issues(250, [comment(ID_A, OWNER, ASK_A, created=T0), comment(5000003, OWNER, self.QUOTE_REPLY_ACK, created=T2)])
        self.pulls(250, [])
        code, out, err = self.watch('-AssertNoUnhandled', '250')
        self.assertEqual(code, 0, out + err)
        self.assertEqual(self.unhandled(out), [])

    # ---- G5: the extracted ask function is checked by an AST allowlist, never by a text denylist ---------------------------
    def ast_violations(self, script):
        """Run the watcher's OWN Test-AskFunctionAst (cut out of it by AST) over HasAskText in <script>; returns (exit code, output lines)."""
        ps = r'''
$tok = $null; $perr = $null
$w = [Management.Automation.Language.Parser]::ParseFile($env:AST_WATCHER, [ref]$tok, [ref]$perr)
foreach ($a in $w.FindAll({ param($n) $n -is [Management.Automation.Language.AssignmentStatementAst] -and $n.Left.Extent.Text -like '$script:AskAst*' }, $true)) { . ([scriptblock]::Create($a.Extent.Text)) }
$g = $w.Find({ param($n) $n -is [Management.Automation.Language.FunctionDefinitionAst] -and $n.Name -eq 'Test-AskFunctionAst' }, $true)
. ([scriptblock]::Create($g.Extent.Text))
foreach ($file in ($env:AST_FILES -split '\|')) {
    $ast = [Management.Automation.Language.Parser]::ParseFile($file, [ref]$tok, [ref]$perr)
    $fn = $ast.Find({ param($n) $n -is [Management.Automation.Language.FunctionDefinitionAst] -and $n.Name -eq 'HasAskText' }, $true)
    if ($perr.Count -gt 0 -or -not $fn) { 'BROKEN' } elseif (Test-AskFunctionAst $fn) { 'OK' } else { 'VIOLATION' }
}
'''
        files = script if isinstance(script, list) else [script]
        r = subprocess.run([*PWSH, '-Command', ps], text=True, capture_output=True, timeout=240,
                           env={**os.environ, 'AST_WATCHER': str(WATCHER), 'AST_FILES': '|'.join(str(f) for f in files)})
        return r.returncode, r.stdout.split()

    def test_the_extracted_ask_function_runs_nothing(self):
        # watch-pr-asks.ps1 compiles the scan's HasAskText from its text (the launcher census classifies that site on this premise).
        # The closed allowlist the watcher applies before it compiles: the committed scan function passes it.
        self.assertEqual(self.ast_violations(SCAN), (0, ['OK']))

    def test_the_ast_allowlist_fails_on_planted_code_in_a_scratch_copy(self):
        text = SCAN.read_text(encoding='utf-8')
        marker = '    if (-not $HeadingsOnly) {\n'
        self.assertEqual(text.count(marker), 1)
        planted = [
            'Start-Process calc.exe', 'iex "1"', '. $Text', '& $Text', '$z = { Start-Process calc }', '$z = "$(Get-Date)"',
            '[void]$Text.GetType()', '[void]$Text.Invoke()', '$z = $Text.$Headings()',
            '[void][IO.File]::Exists("x")', '[void][Markdig.Markdown]::ToHtml($Text)', '$z = [Environment]::CurrentDirectory', '$z = [regex]::new("a")',
            '$z = [scriptblock]$Text', '[scriptblock]$z = $Text', '$z = [type]"System.IO.File"', '$z = $Text -as [Text.StringBuilder]', '$z = $Text -f 1',
            '$env:PATH = "x"', '$global:z = 1', '$Text.Length = 1', '$Headings[0] = 1', '$z += 1', '$z = $ExecutionContext', '$z = $HOME', '$z = $env:PATH',
            '$Text > x.txt', 'function z { 1 }', 'throw $Text',
        ]
        scratches = []
        for k, line in enumerate(planted):
            scratch = self.tmp / f'scan-planted-{k}.ps1'
            scratch.write_text(text.replace(marker, '    ' + line + '\n' + marker, 1), encoding='utf-8', newline='\n')
            scratches.append(scratch)
        for attr in ('function HasAskText([ValidateScript({ $true })][string]$Text) { return $false }', 'function HasAskText([IO.FileInfo]$Text) { return $false }'):
            scratch = self.tmp / f'scan-planted-{len(scratches)}.ps1'
            scratch.write_text(attr + '\n', encoding='utf-8', newline='\n')
            scratches.append(scratch)
            planted.append(attr)
        code, lines = self.ast_violations(scratches)
        self.assertEqual(len(lines), len(planted), lines)
        self.assertEqual([p for p, v in zip(planted, lines) if v != 'VIOLATION'], [])


T3 = '2026-12-12T04:00:00Z'
T4 = '2026-12-12T05:00:00Z'
SHARED = 'The original blocker line appears in both asks, word for word.'


class TestAdversaryR4(WatchCase):
    """Adversary pass on 5c323aad (A1-A14): a history decision is made from the asks as they stood, never from their latest text; a cache is
    bound to the settings that built it; one watcher per state file; a reply names a comment id exactly; every gh call obeys its bound."""
    woken = TestReplyTargeting.woken
    unhandled = TestReplyTargeting.unhandled
    two_asks = TestReplyTargeting.two_asks
    both_modes = TestReplyTargeting.both_modes

    # A1: an edit that turns B into a non-ask must not turn an earlier ambiguous bare ACK into an answer for A
    def test_a1_b_edited_into_a_non_ask_after_a_bare_ack_leaves_a_open_on_the_issue_endpoint(self):
        self.open_list((300, 'product/CARD-T300'))
        self.issues(300, [comment(ID_A, OWNER, ASK_A, created=T0), comment(ID_B, OWNER, 'Status updated.', created=T1, updated=T4), comment(5000003, OWNER, 'ACK: on it', created=T2)])
        self.pulls(300, [])
        self.both_modes(300, [ID_A])

    def test_a1_b_edited_into_a_non_ask_after_a_bare_ack_leaves_a_open_on_the_review_endpoint(self):
        self.open_list((301, 'product/CARD-T301'))
        self.issues(301, [comment(ID_A, OWNER, ASK_A, created=T0), comment(5000003, OWNER, 'ACK: on it', created=T2)])
        self.pulls(301, [comment(ID_B, OWNER, 'Status updated.', created=T1, updated=T4)])
        self.both_modes(301, [ID_A])

    def test_a1_a_chatter_comment_edited_before_the_ack_does_not_make_it_ambiguous(self):
        self.open_list((302, 'product/CARD-T302'))
        self.issues(302, [comment(ID_A, OWNER, ASK_A, created=T0), comment(ID_B, OWNER, 'Status updated.', created=T0, updated=T1), comment(5000003, OWNER, 'ACK: on it', created=T2)])
        self.pulls(302, [])
        self.both_modes(302, [])

    # A2: a quote that two asks carried when it was posted cannot become a unique carrier by an edit of the other ask
    def test_a2_an_edit_of_the_other_carrier_never_moves_an_ambiguous_quote_onto_a(self):
        ask_a = ASK_A + '\n\n' + SHARED
        b_new = ASK_B + '\n\nHere is a different blocker line, entirely new text.'
        self.open_list((303, 'product/CARD-T303'))
        self.issues(303, [comment(ID_A, OWNER, ask_a, created=T0), comment(ID_B, OWNER, b_new, created=T1, updated=T4), comment(5000003, OWNER, f'> {SHARED}\n\nACK: on it', created=T2)])
        self.pulls(303, [])
        self.both_modes(303, [ID_A, ID_B])

    # A3: an answer edited after a later bare ACK was posted takes effect at its edit, not before that ACK
    def test_a3_an_answer_edited_later_does_not_resolve_a_before_the_bare_ack_and_so_never_lets_it_resolve_b(self):
        self.open_list((304, 'product/CARD-T304'))
        self.issues(304, [comment(ID_A, OWNER, ASK_A, created=T0), comment(ID_B, OWNER, ASK_B, created=T1),
                          comment(5000003, OWNER, f'ACK: comment {ID_A} only', created=T2, updated=T4), comment(5000004, OWNER, 'ACK: on it', created=T3)])
        self.pulls(304, [])
        self.both_modes(304, [ID_B])

    # A4: a comment id is matched whole, never as the front of a longer slug
    def test_a4_a_longer_slug_never_names_a_comment(self):
        for k, text in enumerate(['https://example.com/comments/5000001-notes', 'https://example.com/pull/200#issuecomment-5000001-notes', 'https://example.com/pull/200#discussion_r5000001-notes']):
            with self.subTest(text=text):
                pr = 310 + k
                self.two_asks(pr, comment(5000003, OWNER, f'ACK: see {text}', created=T2))
                self.both_modes(pr, [ID_A, ID_B])

    def test_a4_the_exact_id_still_names_it_with_trailing_punctuation(self):
        self.two_asks(313, comment(5000003, OWNER, f'ACK: see {link(313)}{ID_A}.', created=T2))
        self.both_modes(313, [ID_B])

    # A5: a long line is hashed whole, never by its first 160 characters
    def test_a5_two_long_lines_that_differ_after_160_characters_are_different_lines(self):
        ask_a = ASK_A + '\n\n' + 'x' * 160 + ' alpha'
        self.open_list((314, 'product/CARD-T314'))
        self.issues(314, [comment(ID_A, OWNER, ask_a, created=T0), comment(ID_B, OWNER, ASK_B, created=T1), comment(5000003, OWNER, '> ' + 'x' * 160 + ' vendor\n\nACK: on it', created=T2)])
        self.pulls(314, [])
        self.both_modes(314, [ID_A, ID_B])

    # A6: a 304 reuses a cache only when owner, ack marker and ask detector are the ones that built it
    def raw_watch(self, *args, owner=OWNER):
        return self.run_watch('-FixtureDir', str(self.fx), *args, owner=owner)

    def inm_of(self, key):
        return [l.split('inm=', 1)[1] for l in self.requests() if l.startswith(f'GET {key} ')]

    def test_a6_a_changed_owner_login_drops_the_cache_before_a_304_is_trusted(self):
        self.open_list((320, 'product/CARD-T320'))
        self.issues(320, [comment(9001, OWNER, ASK)], etag='"i1"')
        self.pulls(320, [])
        code, out, err = self.raw_watch(owner='other-owner')
        self.assertEqual(code, 0, out + err)
        code, out, err = self.raw_watch()
        self.assertEqual(self.inm_of('issues-320'), ['-', '-'], 'the cache built for another owner must not be sent as If-None-Match')
        self.assertEqual(code, 10, out + err)

    def test_a6_a_changed_ack_marker_drops_the_cache_before_a_304_is_trusted(self):
        self.open_list((321, 'product/CARD-T321'))
        self.issues(321, [comment(9001, OWNER, ASK)], etag='"i1"')
        self.pulls(321, [])
        code, out, err = self.raw_watch()
        self.assertEqual(code, 10, out + err)
        code, out, err = self.raw_watch('-AckMarker', 'another-marker')
        self.assertEqual(self.inm_of('issues-321'), ['-', '-'], 'a cache built with another marker must not be sent as If-None-Match')

    def test_a6_the_same_settings_still_use_the_cache(self):
        self.open_list((322, 'product/CARD-T322'))
        self.issues(322, [comment(9001, OWNER, ASK)], etag='"i1"')
        self.pulls(322, [])
        self.raw_watch()
        self.raw_watch()
        self.assertEqual(self.inm_of('issues-322'), ['-', '"i1"'])

    # A7: cached rows that are not a list of well-formed rows are no cache at all
    def test_a7_unreadable_cached_rows_never_become_a_clean_result_after_a_304(self):
        binding = self.binding_for_current_settings()
        self.open_list((323, 'product/CARD-T323'))
        self.issues(323, None, status='304 Not Modified', etag='"i1"', raw_body='')
        self.pulls(323, [])
        self.state.parent.mkdir(parents=True, exist_ok=True)
        self.state.write_text(json.dumps({'schema': 'pr-ask-etag-state.v1', 'binding': binding, 'list': None, 'prs': {'323': {'issues': {'etag': '"i1"', 'multipage': False, 'rows': 'stale'}, 'pulls': None, 'emitted': {}}}}), encoding='utf-8')
        code, out, err = self.raw_watch()
        self.assertEqual(code, 20, out + err)
        self.assertRegex(out, r'(?m)^UNKNOWN pr=323 reason=not-modified-without-cache endpoint=issues')

    def binding_for_current_settings(self):
        # run once on a clean state to learn the binding the watcher writes for these settings
        self.open_list((399, 'product/CARD-T399'))
        self.issues(399, [])
        self.pulls(399, [])
        probe_state = self.state
        self.state = self.tmp / 'probe-state' / 'p.json'
        try:
            self.raw_watch()
            return json.loads(self.state.read_text(encoding='utf-8')).get('binding', 'missing-binding')
        finally:
            self.state = probe_state

    # A9: one watcher per state file; a wake is printed only after the state that records it is on disk
    def test_a9_a_second_watcher_on_the_same_state_file_refuses_instead_of_waking_twice(self):
        self.open_list((330, 'product/CARD-T330'))
        self.issues(330, [comment(9001, OWNER, ASK)])
        self.pulls(330, [])
        self.state.parent.mkdir(parents=True, exist_ok=True)
        lock = f'{self.state}.lock'
        holder = subprocess.Popen([*PWSH, '-Command', f"$f = [IO.File]::Open('{lock}', 'OpenOrCreate', 'ReadWrite', 'None'); Write-Output 'locked'; [Console]::Out.Flush(); Start-Sleep -Seconds 120"],
                                  stdout=subprocess.PIPE, text=True)
        self.addCleanup(holder.kill)
        self.assertEqual(holder.stdout.readline().strip(), 'locked')
        code, out, err = self.watch()
        self.assertEqual(self.newasks(out), [], out + err)
        self.assertEqual(code, 20, out + err)
        self.assertRegex(out, r'(?m)^UNKNOWN pr=- reason=state-locked')

    def test_a9_a_wake_is_withheld_when_its_state_cannot_be_saved_and_comes_again_on_the_retry(self):
        self.open_list((331, 'product/CARD-T331'))
        self.issues(331, [comment(9001, OWNER, ASK)])
        self.pulls(331, [])
        self.state.mkdir(parents=True)          # a directory where the state file belongs: the move cannot replace it
        code, out, err = self.watch()
        self.assertEqual(self.newasks(out), [], 'no wake may be printed that the state file does not record: ' + out + err)
        self.assertEqual(code, 20, out + err)
        self.assertRegex(out, r'(?m)^UNKNOWN pr=- reason=state-write-failed')
        shutil.rmtree(self.state)
        code, out, err = self.watch()
        self.assertEqual(len(self.newasks(out)), 1, out + err)

    # A10: a PR that closes and reopens does not wake again for a revision it already woke for
    def test_a10_a_reopened_pr_does_not_wake_again_for_the_same_revision(self):
        self.open_list((332, 'product/CARD-T332'))
        self.issues(332, [comment(9001, OWNER, ASK)])
        self.pulls(332, [])
        code, out, err = self.watch()
        self.assertEqual(len(self.newasks(out)), 1, out + err)
        self.open_list((777, 'product/CARD-OTHER'), etag='"L2"')
        self.issues(777, [])
        self.pulls(777, [])
        code, out, err = self.watch()
        self.assertEqual(self.newasks(out), [], out + err)
        self.open_list((332, 'product/CARD-T332'), etag='"L3"')
        code, out, err = self.watch()
        self.assertEqual(self.newasks(out), [], 'same comment id and updated_at: one wake only. ' + out + err)

    # A11: every gh call obeys -GhTimeoutSec, also when a descendant keeps the pipes open after its parent exited
    def test_a11_a_descendant_that_keeps_the_pipes_open_is_cut_at_the_call_bound(self):
        fake = self.tmp / 'gh-orphan.cmd'
        fake.write_text('@echo off\r\nstart /b ping -n 14 127.0.0.1 >nul\r\nexit /b 0\r\n', encoding='ascii', newline='')
        outp = self.tmp / 'orphan.out'
        with open(outp, 'w', encoding='utf-8') as fh:
            t = time.time()
            p = subprocess.Popen([*PWSH, '-File', str(WATCHER), '-Repo', REPO, '-OwnerLogin', OWNER, '-StateFile', str(self.state), '-GhExe', str(fake), '-GhTimeoutSec', '2'],
                                 stdout=fh, stderr=subprocess.STDOUT, text=True, cwd=str(self.tmp))
            code = p.wait(timeout=120)
            took = time.time() - t
        out = outp.read_text(encoding='utf-8')
        self.assertEqual(code, 20, out)
        self.assertRegex(out, r'(?m)^UNKNOWN pr=- reason=open-pr-list-.*TIMEOUT')
        self.assertLess(took, 9, f'a 2 s bound took {took:.1f}s: {out}')

    # A13: an empty ack marker would classify every owner comment as an answer
    def test_a13_an_empty_ack_marker_is_refused(self):
        self.open_list((333, 'product/CARD-T333'))
        self.issues(333, [comment(9001, OWNER, ASK)])
        self.pulls(333, [])
        code, out, err = self.watch('-AckMarker', '')
        self.assertNotEqual(code, 0, 'an empty marker must not read as a clean pass: ' + out + err)
        self.assertEqual(self.newasks(out), [])

    # A14: the state file is compared by its physical location, not by its spelling
    def test_a14_a_directory_junction_into_the_worktree_is_refused(self):
        alias = self.tmp / 'lane-alias'
        r = subprocess.run(['cmd', '/c', 'mklink', '/J', str(alias), str(ROOT)], capture_output=True, text=True)
        if r.returncode != 0:
            self.skipTest(f'cannot create a junction here: {r.stdout}{r.stderr}')
        self.addCleanup(os.rmdir, alias)
        probe_dir = ROOT / '.r4-junction-probe'
        self.addCleanup(shutil.rmtree, probe_dir, True)
        self.open_list((334, 'product/CARD-T334'))
        self.issues(334, [])
        self.pulls(334, [])
        cmd =[*PWSH, '-File', str(WATCHER), '-Repo', REPO, '-OwnerLogin', OWNER, '-FixtureDir', str(self.fx), '-StateFile', str(alias / '.r4-junction-probe' / 'w.json')]
        r = subprocess.run(cmd, text=True, capture_output=True, timeout=300, cwd=str(self.tmp))
        self.assertEqual(r.returncode, 2, r.stdout + r.stderr)
        self.assertRegex(r.stdout, r'ERROR state-file-inside-worktree')
        self.assertFalse((probe_dir / 'w.json').exists())


class TestAdversaryR5(WatchCase):
    """Adversary pass 2 on 8ffafcf0 (A1-A17, A19-A21): the class sweep of r4's DEFECT_CLASS. History is judged from what may have stood at the time
    (edited answers and deleted comments included, equal second stamps read as ambiguous); a cache is bound case-exactly and checked row by row;
    a response or cache row of the wrong shape is UNKNOWN; every gh call and every caller budget is bounded; matching is whole-id and whole-line."""
    woken = TestReplyTargeting.woken
    unhandled = TestReplyTargeting.unhandled
    two_asks = TestReplyTargeting.two_asks
    both_modes = TestReplyTargeting.both_modes
    inm_of = TestAdversaryR4.inm_of
    binding_for_current_settings = TestAdversaryR4.binding_for_current_settings
    raw_watch = TestAdversaryR4.raw_watch

    # A1: an answer edited after a bare ACK, or a comment deleted after it, may have been a standing ask when the ACK was posted
    def test_a1_an_ask_edited_into_an_answer_after_a_bare_ack_keeps_a_open_on_the_issue_endpoint(self):
        self.open_list((400, 'product/CARD-T400'))
        self.issues(400, [comment(ID_A, OWNER, ASK_A, created=T0), comment(ID_B, OWNER, 'ACK: unrelated comment 7777777', created=T1, updated=T4),
                          comment(5000003, OWNER, 'ACK: on it', created=T2)])
        self.pulls(400, [])
        self.both_modes(400, [ID_A])

    def test_a1_an_ask_edited_into_an_answer_after_a_bare_ack_keeps_a_open_on_the_review_endpoint(self):
        self.open_list((401, 'product/CARD-T401'))
        self.issues(401, [comment(ID_A, OWNER, ASK_A, created=T0), comment(5000003, OWNER, 'ACK: on it', created=T2)])
        self.pulls(401, [comment(ID_B, OWNER, 'ACK: unrelated comment 7777777', created=T1, updated=T4)])
        self.both_modes(401, [ID_A])

    def test_a1_a_quote_both_asks_carried_stays_ambiguous_after_b_is_edited_into_an_answer(self):
        self.open_list((402, 'product/CARD-T402'))
        self.issues(402, [comment(ID_A, OWNER, ASK_A + '\n\n' + SHARED, created=T0), comment(ID_B, OWNER, 'ACK: unrelated comment 7777777', created=T1, updated=T4),
                          comment(5000003, OWNER, f'> {SHARED}\n\nACK: on it', created=T2)])
        self.pulls(402, [])
        self.both_modes(402, [ID_A])

    def test_a1_a_comment_deleted_after_a_warm_pass_still_counts_among_the_asks_that_stood(self):
        self.two_asks(403, comment(5000003, OWNER, 'ACK: on it', created=T2))
        code, out, err = self.watch()
        self.assertEqual(self.woken(out), [str(ID_A), str(ID_B)], out + err)
        self.issues(403, [comment(ID_A, OWNER, ASK_A, created=T0), comment(5000003, OWNER, 'ACK: on it', created=T2)], etag='"e2"')
        code, out, err = self.watch('-AssertNoUnhandled', '403')
        self.assertEqual(self.unhandled(out), [str(ID_A)], 'B was deleted after the bare ACK: A was never the sole ask it saw. ' + out + err)
        self.assertEqual(code, 10, out + err)

    # A2: GitHub stamps whole seconds, so an ask stamped in the reply's own second may have stood before it
    def test_a2_an_ask_stamped_in_the_same_second_as_a_bare_ack_counts_as_standing(self):
        self.open_list((404, 'product/CARD-T404'))
        self.issues(404, [comment(ID_A, OWNER, ASK_A, created=T0), comment(ID_B, OWNER, ASK_B, created=T2), comment(5000003, OWNER, 'ACK: on it', created=T2)])
        self.pulls(404, [])
        self.both_modes(404, [ID_A, ID_B])

    def test_a2_the_same_on_the_review_endpoint(self):
        self.open_list((405, 'product/CARD-T405'))
        self.issues(405, [comment(ID_A, OWNER, ASK_A, created=T0), comment(5000003, OWNER, 'ACK: on it', created=T2)])
        self.pulls(405, [comment(ID_B, OWNER, ASK_B, created=T2)])
        self.both_modes(405, [ID_A, ID_B])

    def test_a2_a_quote_shared_with_an_ask_stamped_in_the_reply_second_is_ambiguous(self):
        self.open_list((406, 'product/CARD-T406'))
        self.issues(406, [comment(ID_A, OWNER, ASK_A + '\n\n' + SHARED, created=T0), comment(ID_B, OWNER, ASK_B + '\n\n' + SHARED, created=T2),
                          comment(5000003, OWNER, f'> {SHARED}\n\nACK: on it', created=T2)])
        self.pulls(406, [])
        self.both_modes(406, [ID_A, ID_B])

    # A3: a comment reference is a whole token, and a URL naming another PR or repo names nothing on this one
    def test_a3_a_partial_or_foreign_reference_names_nothing(self):
        texts = ['notissuecomment-5000001', 'notdiscussion_r5000001', 'comment5000001',
                 'https://github.com/SuperDimensionalSpaceFortress/MLV-App/pull/999#issuecomment-5000001',
                 'https://github.com/someone/else/pull/407#issuecomment-5000001']
        for k, text in enumerate(texts):
            with self.subTest(text=text):
                pr = 407 + k
                self.two_asks(pr, comment(5000003, OWNER, f'ACK: see {text}', created=T2))
                self.both_modes(pr, [ID_A, ID_B])

    def test_a3_a_reference_with_a_separator_still_names_it(self):
        for k, text in enumerate([f'comment {ID_A}', f'comment: {ID_A}', f'comment id {ID_A}', 'URL']):
            pr = 415 + k
            if text == 'URL':
                text = f'{link(pr)}{ID_A}'
            with self.subTest(text=text):
                self.two_asks(pr, comment(5000003, OWNER, f'ACK: see {text}', created=T2))
                self.both_modes(pr, [ID_B])

    # A4: no cap drops a line an ask carries; past the cap an ask is an unsure carrier of every quote
    def test_a4_a_shared_line_past_forty_lines_is_still_a_carrier(self):
        b = ASK_B + '\n' + '\n'.join(f'Unique beta context line number {i:02d}' for i in range(1, 41)) + '\n' + SHARED
        self.open_list((420, 'product/CARD-T420'))
        self.issues(420, [comment(ID_A, OWNER, ASK_A + '\n\n' + SHARED, created=T0), comment(ID_B, OWNER, b, created=T1),
                          comment(5000003, OWNER, f'> {SHARED}\n\nACK: on it', created=T2)])
        self.pulls(420, [])
        self.both_modes(420, [ID_A, ID_B])

    def test_a4_an_ask_past_the_line_cap_is_an_unsure_carrier(self):
        b = ASK_B + '\n' + '\n'.join(f'Unique beta context line number {i:04d}' for i in range(1, 700)) + '\n' + SHARED
        self.open_list((421, 'product/CARD-T421'))
        self.issues(421, [comment(ID_A, OWNER, ASK_A + '\n\n' + SHARED, created=T0), comment(ID_B, OWNER, b, created=T1),
                          comment(5000003, OWNER, f'> {SHARED}\n\nACK: on it', created=T2)])
        self.pulls(421, [])
        self.both_modes(421, [ID_A, ID_B])

    # A5: the binding is compared case-exactly, and the owner login is trimmed once for the cache and the classifier alike
    def test_a5_an_ack_marker_that_differs_only_in_case_drops_the_cache(self):
        self.open_list((422, 'product/CARD-T422'))
        self.issues(422, [comment(9001, OWNER, ASK + ' MARK')], etag='"i1"')
        self.pulls(422, [])
        code, out, err = self.raw_watch('-AckMarker', 'MARK')
        self.assertEqual(code, 0, 'the marker makes it an answer: ' + out + err)
        self.issues(422, None, status='304 Not Modified', etag='"i1"', raw_body='')
        code, out, err = self.raw_watch('-AckMarker', 'mark')
        self.assertEqual(self.inm_of('issues-422'), ['-', '-'], 'a cache built under MARK must not answer for mark')
        self.assertNotEqual(code, 0, out + err)

    def test_a5_a_padded_owner_login_classifies_the_owner_rows(self):
        self.open_list((423, 'product/CARD-T423'))
        self.issues(423, [comment(9001, OWNER, ASK)], etag='"i1"')
        self.pulls(423, [])
        code, out, err = self.raw_watch(owner=f' {OWNER} ')
        self.assertEqual(code, 10, out + err)
        self.assertEqual(self.woken(out), ['9001'], out + err)

    # A6: a 200 whose rows have the wrong shape is UNKNOWN, never zero asks
    def test_a6_a_comment_row_of_the_wrong_shape_is_unknown(self):
        good = {'id': 5000001, 'user': {'login': OWNER}, 'body': ASK, 'created_at': T0, 'updated_at': T0}
        variants = {'body-object': {**good, 'body': {'text': ASK}}, 'body-null': {**good, 'body': None},
                    'body-missing': {k: v for k, v in good.items() if k != 'body'}, 'user-empty': {**good, 'user': {}},
                    'user-null': {**good, 'user': None}, 'login-number': {**good, 'user': {'login': 7}}}
        for k, (name, row) in enumerate(variants.items()):
            for ep in ('issues', 'pulls'):
                with self.subTest(name=name, ep=ep):
                    pr = 430 + 2 * k + (ep == 'pulls')
                    self.open_list((pr, f'product/CARD-T{pr}'))
                    getattr(self, ep)(pr, [row])
                    getattr(self, 'pulls' if ep == 'issues' else 'issues')(pr, [])
                    code, out, err = self.watch('-AssertNoUnhandled', str(pr))
                    self.assertEqual(code, 20, out + err)
                    self.assertRegex(out, rf'(?m)^UNKNOWN pr={pr} reason=comments-unparsable endpoint={ep}')

    def test_a6_an_open_list_row_without_a_head_ref_is_unknown(self):
        self.put('open-prs', resp(None, raw_body='[{"number":200,"head":{}}]'))
        code, out, err = self.watch()
        self.assertEqual(code, 20, out + err)
        self.assertRegex(out, r'(?m)^UNKNOWN pr=- reason=open-pr-list-unparsable')

    def test_a6_a_four_digit_status_is_not_200(self):
        self.put('open-prs', resp([], status='2009'))
        code, out, err = self.watch()
        self.assertEqual(code, 20, out + err)

    # A7: a cache row must be well formed in every field, and the state root must be one object
    def test_a7_a_malformed_cache_row_is_no_cache(self):
        binding = self.binding_for_current_settings()
        ok_ask = {'id': '5000001', 'created': T0, 'updated': T0, 'kind': 'ask', 'ids': [], 'qh': [], 'qx': False, 'qr': False, 'bh': '0123456789abcdef', 'ed': False, 'sig': 'ask|1'}
        variants = {
            'control-well-formed': [ok_ask],
            'ids-null-element': [ok_ask, {'id': '5000003', 'created': T2, 'updated': T2, 'kind': 'answer', 'ids': [None], 'qh': [], 'qx': False, 'qr': False, 'lh': [], 'lx': False, 'ed': False, 'sig': 'answer|1'}],
            'qh-number-element': [{**ok_ask, 'qh': [5]}],
            'noncanonical-time': [{**ok_ask, 'created': '2026-12-12T01:00:00+00:00', 'updated': '2026-12-12T01:00:00+00:00'}],
            'reversed-times': [{**ok_ask, 'created': T1, 'updated': T0}],
            'id-not-digits': [{**ok_ask, 'id': 'abc'}],
        }
        for k, (name, rows) in enumerate(variants.items()):
            with self.subTest(name=name):
                pr = 445 + k
                self.open_list((pr, f'product/CARD-T{pr}'))
                self.issues(pr, None, status='304 Not Modified', etag='"i1"', raw_body='')
                self.pulls(pr, [])
                self.state.parent.mkdir(parents=True, exist_ok=True)
                self.state.write_text(json.dumps({'schema': 'pr-ask-etag-state.v1', 'binding': binding, 'list': None,
                                                  'prs': {str(pr): {'issues': {'etag': '"i1"', 'multipage': False, 'rows': rows}, 'pulls': None, 'emitted': {}}}}), encoding='utf-8')
                code, out, err = self.raw_watch()
                if name.startswith('control'):
                    self.assertEqual((code, self.woken(out)), (10, ['5000001']), 'a well-formed cache answers the 304: ' + out + err)
                    continue
                self.assertEqual(code, 20, out + err)
                self.assertRegex(out, rf'(?m)^UNKNOWN pr={pr} reason=not-modified-without-cache endpoint=issues')

    def test_a7_a_multipage_flag_that_is_not_a_bool_is_no_cache(self):
        binding = self.binding_for_current_settings()
        self.open_list((451, 'product/CARD-T451'))
        self.issues(451, None, status='304 Not Modified', etag='"i1"', raw_body='')
        self.pulls(451, [])
        self.state.parent.mkdir(parents=True, exist_ok=True)
        self.state.write_text(json.dumps({'schema': 'pr-ask-etag-state.v1', 'binding': binding, 'list': None,
                                          'prs': {'451': {'issues': {'etag': '"i1"', 'multipage': 'no', 'rows': []}, 'pulls': None, 'emitted': {}}}}), encoding='utf-8')
        code, out, err = self.raw_watch()
        self.assertEqual(code, 20, out + err)

    def test_a7_a_state_wrapped_in_a_one_element_array_is_not_a_state(self):
        binding = self.binding_for_current_settings()
        self.open_list((452, 'product/CARD-T452'))
        self.issues(452, None, status='304 Not Modified', etag='"i1"', raw_body='')
        self.pulls(452, [])
        self.state.parent.mkdir(parents=True, exist_ok=True)
        self.state.write_text(json.dumps([{'schema': 'pr-ask-etag-state.v1', 'binding': binding, 'list': None,
                                           'prs': {'452': {'issues': {'etag': '"i1"', 'multipage': False, 'rows': []}, 'pulls': None, 'emitted': {}}}}]), encoding='utf-8')
        code, out, err = self.raw_watch()
        self.assertEqual(code, 20, out + err)
        self.assertRegex(out, r'(?m)^UNKNOWN pr=- reason=state-unreadable')

    # A8: a 304 is trusted only for the etag this pass sent, and never with a next-page link
    def test_a8_a_304_with_a_next_link_is_not_trusted(self):
        self.open_list((453, 'product/CARD-T453'))
        self.issues(453, [], etag='"i1"')
        self.pulls(453, [])
        code, out, err = self.watch()
        self.assertEqual(code, 0, out + err)
        self.put('issues-453', 'HTTP/2.0 304 Not Modified\r\nLink: <https://api.github.com/repos/o/r/issues/453/comments?page=2>; rel="next"\r\n\r\n')
        self.put('issues-453.p2', resp([comment(9001, OWNER, ASK)]))
        code, out, err = self.watch('-AssertNoUnhandled', '453')
        self.assertNotEqual(code, 0, out + err)

    def test_a8_a_304_to_an_unconditional_request_is_not_trusted(self):
        self.open_list((454, 'product/CARD-T454'))
        nxt = '<https://api.github.com/repos/o/r/issues/454/comments?page=2>; rel="next"'
        self.issues(454, [], etag='"i1"', link=nxt)
        self.put('issues-454.p2', resp([]))
        self.pulls(454, [])
        code, out, err = self.watch()
        self.assertEqual(code, 0, out + err)
        self.issues(454, None, status='304 Not Modified', etag='"i1"', raw_body='')
        code, out, err = self.watch('-AssertNoUnhandled', '454')
        self.assertEqual(self.inm_of('issues-454')[-1], '-', 'a multipage endpoint is read unconditionally')
        self.assertEqual(code, 20, out + err)

    # A9: an answer that completed after the bound is refused, measured by the call's own stopwatch
    def test_a9_the_completed_branch_checks_the_call_stopwatch_first(self):
        src = WATCHER.read_text(encoding='utf-8')
        body = src[src.index('function Step-GhProcess'):src.index('# A raw `gh api -i` answer')]
        self.assertNotIn('ExitTime', body, 'the root process lifetime is not the answer time')
        done = body.index('IsCompleted')
        self.assertIn('$H.sw.Elapsed', body[done:done + 300], 'the completed branch must test the stopwatch before it accepts the answer')

    # A10: a timeout says plainly when a descendant may outlive the kill
    def test_a10_a_timeout_after_the_root_exited_reports_that_a_descendant_may_survive(self):
        fake = self.tmp / 'gh-orphan.cmd'
        fake.write_text('@echo off\r\nstart /b ping -n 8 127.0.0.1 >nul\r\nexit /b 0\r\n', encoding='ascii', newline='')
        t = time.time()
        r = subprocess.run([*PWSH, '-File', str(WATCHER), '-Repo', REPO, '-OwnerLogin', OWNER, '-StateFile', str(self.state), '-GhExe', str(fake), '-GhTimeoutSec', '2'],
                           text=True, capture_output=True, timeout=120, cwd=str(self.tmp))
        self.assertEqual(r.returncode, 20, r.stdout + r.stderr)
        self.assertRegex(r.stdout, r'(?m)^UNKNOWN pr=- reason=open-pr-list-.*TIMEOUT.*descendant-may-survive')

    # A11: the lock is taken on the physical state file, so an alias cannot run a second watcher on it
    def test_a11_a_symlink_alias_of_the_state_file_shares_its_lock(self):
        self.open_list((455, 'product/CARD-T455'))
        self.issues(455, [comment(9001, OWNER, ASK)])
        self.pulls(455, [])
        self.state.parent.mkdir(parents=True, exist_ok=True)
        self.state.write_text('{}', encoding='utf-8')
        alias = self.state.parent / 'alias.json'
        try:
            os.symlink(str(self.state), str(alias))
        except OSError as e:
            self.skipTest(f'cannot create a file symlink here: {e}')
        lock = f'{self.state}.lock'
        holder = subprocess.Popen([*PWSH, '-Command', f"$f = [IO.File]::Open('{lock}', 'OpenOrCreate', 'ReadWrite', 'None'); Write-Output 'locked'; [Console]::Out.Flush(); Start-Sleep -Seconds 120"],
                                  stdout=subprocess.PIPE, text=True)
        self.addCleanup(holder.kill)
        self.assertEqual(holder.stdout.readline().strip(), 'locked')
        cmd =[*PWSH, '-File', str(WATCHER), '-Repo', REPO, '-OwnerLogin', OWNER, '-FixtureDir', str(self.fx), '-StateFile', str(alias)]
        r = subprocess.run(cmd, text=True, capture_output=True, timeout=300, cwd=str(self.tmp))
        self.assertEqual(self.newasks(r.stdout), [], r.stdout + r.stderr)
        self.assertEqual(r.returncode, 20, r.stdout + r.stderr)
        self.assertRegex(r.stdout, r'(?m)^UNKNOWN pr=- reason=state-locked')

    # A12: a wake staged but not yet delivered is re-delivered (at least once), and a state file that cannot be read now is UNKNOWN, not empty
    def test_a12_a_wake_saved_as_pending_but_never_delivered_comes_again(self):
        self.open_list((456, 'product/CARD-T456'))
        self.issues(456, [comment(9001, OWNER, ASK)])
        self.pulls(456, [])
        code, out, err = self.watch()
        self.assertEqual(len(self.newasks(out)), 1, out + err)
        st = json.loads(self.state.read_text(encoding='utf-8'))
        em = st['prs']['456']['emitted']
        self.assertEqual(len(em), 1, st)
        for k in list(em):
            em[k] = 'pending'            # the state a crash between the first save and the print leaves behind
        self.state.write_text(json.dumps(st), encoding='utf-8')
        code, out, err = self.watch()
        self.assertEqual(len(self.newasks(out)), 1, 'a staged wake that was never printed must be printed: ' + out + err)
        code, out, err = self.watch()
        self.assertEqual(self.newasks(out), [], 'once delivered it is not printed again: ' + out + err)

    def test_a12_a_state_file_that_cannot_be_read_now_is_unknown_and_left_alone(self):
        self.open_list((457, 'product/CARD-T457'))
        self.issues(457, [comment(9001, OWNER, ASK)])
        self.pulls(457, [])
        self.state.parent.mkdir(parents=True, exist_ok=True)
        self.state.write_text('{"schema":"pr-ask-etag-state.v1"}', encoding='utf-8')
        holder = subprocess.Popen([*PWSH, '-Command', f"$f = [IO.File]::Open('{self.state}', 'Open', 'Read', 'None'); Write-Output 'locked'; [Console]::Out.Flush(); Start-Sleep -Seconds 120"],
                                  stdout=subprocess.PIPE, text=True)
        self.addCleanup(holder.kill)
        self.assertEqual(holder.stdout.readline().strip(), 'locked')
        code, out, err = self.watch()
        self.assertEqual(self.newasks(out), [], out + err)
        self.assertEqual(code, 20, out + err)
        self.assertRegex(out, r'(?m)^UNKNOWN pr=- reason=state-read-failed')

    # A14: the watcher itself runs the AST allowlist and refuses a scan file that does not parse cleanly
    def test_a14_a_detector_outside_the_allowlist_is_refused(self):
        bad = self.tmp / 'scan-copy.ps1'
        bad.write_text('function HasAskText([string]$Text) { Write-Output $false }\n', encoding='utf-8')
        self.open_list((458, 'product/CARD-T458'))
        self.issues(458, [comment(9001, OWNER, ASK)])
        self.pulls(458, [])
        code, out, err = self.watch('-ScanScript', str(bad))
        self.assertEqual(code, 20, out + err)
        self.assertRegex(out, r'(?m)^UNKNOWN pr=- reason=ask-detector-missing')

    def test_a14_a_scan_file_with_a_parse_error_is_refused(self):
        bad = self.tmp / 'scan-broken.ps1'
        bad.write_text(SCAN.read_text(encoding='utf-8') + '\nif (\n', encoding='utf-8')
        self.open_list((459, 'product/CARD-T459'))
        self.issues(459, [comment(9001, OWNER, ASK)])
        self.pulls(459, [])
        code, out, err = self.watch('-ScanScript', str(bad))
        self.assertEqual(code, 20, out + err)
        self.assertRegex(out, r'(?m)^UNKNOWN pr=- reason=ask-detector-missing')

    # A15: -DateKind needs PowerShell 7.5; an older host is refused by name, not read as unparsable responses
    def test_a15_the_watcher_refuses_a_powershell_older_than_7_5_by_name(self):
        src = WATCHER.read_text(encoding='utf-8')
        self.assertRegex(src, r"\$PSVersionTable\.PSVersion -lt \[version\]'7\.5'")
        self.assertIn('reason=powershell-7.5-required', src)

    # A16: every caller budget is range-checked before the first request
    def test_a16_out_of_range_budgets_are_refused_before_any_request(self):
        self.open_list((460, 'product/CARD-T460'))
        self.issues(460, [])
        self.pulls(460, [])
        for args in (['-MaxPages', '0'], ['-MaxPages', '-1'], ['-GhTimeoutSec', '0'], ['-GhTimeoutSec', '-1'], ['-Concurrency', '0'], ['-IntervalSec', '-1'], ['-MaxPasses', '-1']):
            with self.subTest(args=args):
                log = self.fx / 'requests.log'
                if log.exists():
                    log.unlink()
                code, out, err = self.watch(*args)
                self.assertNotEqual(code, 0, out + err)
                self.assertEqual(self.requests(), [], f'{args}: no request may be made under a refused budget')

    # A17: an open PR listed twice (offset pages shift) is polled and counted once
    def test_a17_a_pr_listed_on_two_pages_is_counted_once(self):
        nxt = '<https://api.github.com/repos/o/r/pulls?state=open&page=2>; rel="next"'
        rows = [{'number': 461, 'head': {'ref': 'product/CARD-T461'}}]
        self.put('open-prs', resp(rows, link=nxt))
        self.put('open-prs.p2', resp(rows))
        self.issues(461, [comment(9001, OWNER, ASK)])
        self.pulls(461, [])
        code, out, err = self.watch('-AssertNoUnhandled', '461')
        self.assertEqual(self.unhandled(out), ['9001'], out + err)
        self.assertRegex(out, r'(?m)^ASSERT pr=461 unhandled=1 ')
        self.assertEqual(len([l for l in self.requests() if l.startswith('GET issues-461 ')]), 1, self.requests())

    # A19: the typed summary agrees with the outcome, in each mode
    def test_a19_an_assert_that_cannot_read_the_open_list_ends_with_the_assert_summary(self):
        self.put('open-prs', 'FAIL')
        code, out, err = self.watch('-AssertNoUnhandled', '462')
        self.assertEqual(code, 20, out + err)
        self.assertRegex(out.strip().splitlines()[-1], r'^ASSERT pr=462 unhandled=0 unknown=1$')

    def test_a19_a_failed_save_is_counted_in_the_watch_summary(self):
        self.open_list((463, 'product/CARD-T463'))
        self.issues(463, [])
        self.pulls(463, [])
        self.state.mkdir(parents=True)
        code, out, err = self.watch()
        self.assertEqual(code, 20, out + err)
        self.assertRegex(out, r'(?m)^UNKNOWN pr=- reason=state-write-failed')
        self.assertRegex(out.strip().splitlines()[-1], r'^WATCH_DONE new=0 unknown=1 ')

    # A20: an edit inside the same second is a new revision: the wake key carries the ask's line digest
    def test_a20_a_same_second_edit_wakes_again(self):
        self.open_list((464, 'product/CARD-T464'))
        self.issues(464, [comment(9001, OWNER, 'Blocker alpha needs a decision.\n\nACK required: alpha blocker', created=T0, updated=T1)], etag='"i1"')
        self.pulls(464, [])
        code, out, err = self.watch()
        self.assertEqual(len(self.newasks(out)), 1, out + err)
        self.issues(464, [comment(9001, OWNER, 'Blocker beta needs a decision.\n\nACK required: beta blocker', created=T0, updated=T1)], etag='"i2"')
        code, out, err = self.watch()
        self.assertEqual(len(self.newasks(out)), 1, 'a new text under the same updated_at second is a new revision: ' + out + err)

    # A21: assert is read-only on its state file, also under the fixture seam
    def test_a21_a_state_file_that_is_the_fixture_request_log_is_refused(self):
        self.open_list((465, 'product/CARD-T465'))
        self.issues(465, [])
        self.pulls(465, [])
        self.state = self.fx / 'requests.log'
        code, out, err = self.watch('-AssertNoUnhandled', '465')
        self.assertEqual(code, 2, out + err)


class TestAdversaryR5Pass3(WatchCase):
    """Adversary pass 3 on d7502109 (A1-A15): the same-second, deletion and snapshot doubts closed class-wide; typed comment ids; strict cache and
    response validators (link list, entity tag, duplicate keys, revision times); the wake mark is honoured only in its delivered form."""
    woken = TestReplyTargeting.woken
    unhandled = TestReplyTargeting.unhandled
    two_asks = TestReplyTargeting.two_asks
    both_modes = TestReplyTargeting.both_modes
    inm_of = TestAdversaryR4.inm_of
    binding_for_current_settings = TestAdversaryR4.binding_for_current_settings
    raw_watch = TestAdversaryR4.raw_watch

    def now_iso(self, delta=0):
        return time.strftime('%Y-%m-%dT%H:%M:%SZ', time.gmtime(time.time() + delta))

    # A1: a tombstone is dated after the read that missed it, so a reply posted after the pass started still sees the deleted ask
    def test_p3_a1_a_reply_posted_just_before_the_deletion_still_sees_the_deleted_ask(self):
        self.two_asks(500)
        code, out, err = self.watch()
        self.assertEqual(self.woken(out), [str(ID_A), str(ID_B)], out + err)
        reply_at = self.now_iso(5)            # stamped after this pass started (a few seconds of skew either way)
        self.issues(500, [comment(ID_A, OWNER, ASK_A, created=T0), comment(5000003, OWNER, 'ACK: on it', created=reply_at)], etag='"e2"')
        code, out, err = self.watch('-AssertNoUnhandled', '500')
        self.assertEqual(self.unhandled(out), [str(ID_A)], out + err)

    # A2: an owner comment stamped in the reply's own second may have been an ask edited inside that second
    def test_p3_a2_a_same_second_comment_edited_into_an_answer_or_chatter_keeps_a_open(self):
        for k, body in enumerate(['ACK: comment 7777777', 'ordinary chatter']):
            for ep in ('issues', 'pulls'):
                with self.subTest(body=body, ep=ep):
                    pr = 501 + 2 * k + (ep == 'pulls')
                    self.open_list((pr, f'product/CARD-T{pr}'))
                    b = comment(ID_B, OWNER, body, created=T2)
                    issue_rows = [comment(ID_A, OWNER, ASK_A, created=T0), comment(5000003, OWNER, 'ACK: on it', created=T2)]
                    self.issues(pr, issue_rows + ([b] if ep == 'issues' else []))
                    self.pulls(pr, [b] if ep == 'pulls' else [])
                    self.both_modes(pr, [ID_A])

    # A3: closing a PR or changing the binding keeps the comment ids as history, so a deletion while closed is still seen
    def test_p3_a3_a_comment_deleted_while_the_pr_was_closed_is_still_seen_on_reopen(self):
        self.two_asks(510, comment(5000003, OWNER, 'ACK: on it', created=T2))
        code, out, err = self.watch()
        self.assertEqual(self.woken(out), [str(ID_A), str(ID_B)], out + err)
        self.open_list((777, 'product/CARD-OTHER'), etag='"L2"')
        self.issues(777, [])
        self.pulls(777, [])
        self.watch()
        self.open_list((510, 'product/CARD-T510'), etag='"L3"')
        self.issues(510, [comment(ID_A, OWNER, ASK_A, created=T0), comment(5000003, OWNER, 'ACK: on it', created=T2)], etag='"e9"')
        code, out, err = self.watch('-AssertNoUnhandled', '510')
        self.assertEqual(self.unhandled(out), [str(ID_A)], out + err)

    def test_p3_a3_a_binding_change_keeps_the_comment_ids_as_history(self):
        self.two_asks(511, comment(5000003, OWNER, 'ACK: on it', created=T2))
        self.watch()
        self.issues(511, [comment(ID_A, OWNER, ASK_A, created=T0), comment(5000003, OWNER, 'ACK: on it', created=T2)], etag='"e9"')
        code, out, err = self.watch('-AckMarker', 'factory-marker-v2')
        self.assertEqual(self.woken(out), [], 'A already woke for this revision: ' + out + err)
        code, out, err = self.watch('-AssertNoUnhandled', '511', '-AckMarker', 'factory-marker-v2')
        self.assertEqual(self.unhandled(out), [str(ID_A)], out + err)

    # A4: a reply that points at a comment on another PR or repo is targeted: it never falls back to the bare-ACK rule
    def test_p3_a4_a_foreign_comment_reference_never_resolves_the_sole_local_ask(self):
        for k, url in enumerate(['https://github.com/SuperDimensionalSpaceFortress/MLV-App/pull/999#issuecomment-5000001',
                                 'https://github.com/someone/else/pull/513#issuecomment-5000001']):
            with self.subTest(url=url):
                pr = 512 + k
                self.open_list((pr, f'product/CARD-T{pr}'))
                self.issues(pr, [comment(ID_A, OWNER, ASK_A, created=T0), comment(5000003, OWNER, f'ACK: see {url}', created=T2)])
                self.pulls(pr, [])
                self.both_modes(pr, [ID_A])

    # A5: a typed link names a comment in its own namespace only
    def test_p3_a5_a_typed_link_resolves_only_its_namespace(self):
        for k, (frag, expect_src) in enumerate([('issuecomment-', 'review'), ('discussion_r', 'issue')]):
            with self.subTest(frag=frag):
                pr = 514 + k
                self.open_list((pr, f'product/CARD-T{pr}'))
                url = f'https://github.com/{REPO}/pull/{pr}#{frag}{ID_A}'
                self.issues(pr, [comment(ID_A, OWNER, ASK_A, created=T0), comment(5000003, OWNER, f'ACK: only {url}', created=T2)])
                self.pulls(pr, [comment(ID_A, OWNER, ASK_B, created=T0)])
                code, out, err = self.watch('-AssertNoUnhandled', str(pr))
                self.assertEqual(re.findall(r'(?m)^UNHANDLED pr=\d+ src=(\w+) comment=', out), [expect_src], out + err)

    # A7: only the delivered form of a wake mark suppresses a wake
    def test_p3_a7_a_malformed_wake_mark_never_suppresses_a_wake(self):
        for k, mark in enumerate([None, False, 'garbage']):
            with self.subTest(mark=mark):
                pr = 516 + k
                self.open_list((pr, f'product/CARD-T{pr}'))
                self.issues(pr, [comment(9001, OWNER, ASK)])
                self.pulls(pr, [])
                self.watch()
                st = json.loads(self.state.read_text(encoding='utf-8'))
                em = st['prs'][str(pr)]['emitted']
                for key in list(em):
                    em[key] = mark
                self.state.write_text(json.dumps(st), encoding='utf-8')
                code, out, err = self.watch()
                self.assertEqual(self.woken(out), ['9001'], out + err)

    # A8: a cached list (or owner rows) with a repeated key is no cache
    def test_p3_a8_a_cached_list_with_a_repeated_pr_is_no_cache(self):
        binding = self.binding_for_current_settings()
        self.open_list((520, 'product/CARD-T520'), status='304 Not Modified', etag='"L1"')
        self.issues(520, [comment(9001, OWNER, ASK)])
        self.pulls(520, [])
        self.state.parent.mkdir(parents=True, exist_ok=True)
        rows = [{'n': 520, 'branch': 'product/CARD-T520'}, {'n': 520, 'branch': 'product/CARD-T520'}]
        self.state.write_text(json.dumps({'schema': 'pr-ask-etag-state.v1', 'binding': binding, 'list': {'etag': '"L1"', 'multipage': False, 'rows': rows}, 'prs': {}}), encoding='utf-8')
        code, out, err = self.watch('-AssertNoUnhandled', '520')
        self.assertNotRegex(out, r'unhandled=2', out + err)
        self.assertNotEqual(code, 0, out + err)

    # A9: a next link in any Link line or form keeps the endpoint multipage
    def test_p3_a9_every_next_link_form_is_followed(self):
        heads = ['Link: <https://api.github.com/x?page=2>; rel="next"\r\nLink: <https://api.github.com/x?page=2>; rel="last"',
                 'Link: <https://api.github.com/x?page=2>; rel=next',
                 'Link: <https://api.github.com/x?page=2>; title="Page 2"; rel="next"']
        for k, h in enumerate(heads):
            with self.subTest(head=h):
                pr = 521 + k
                self.open_list((pr, f'product/CARD-T{pr}'))
                self.put(f'issues-{pr}', f'HTTP/2.0 200 OK\r\nEtag: "i1"\r\n{h}\r\n\r\n[]')
                self.put(f'issues-{pr}.p2', resp([comment(9001, OWNER, ASK)]))
                self.pulls(pr, [])
                code, out, err = self.watch('-AssertNoUnhandled', str(pr))
                self.assertEqual(self.unhandled(out), ['9001'], out + err)

    # A10: a wildcard entity tag is never sent or trusted
    def test_p3_a10_a_wildcard_etag_is_never_a_validator(self):
        self.open_list((524, 'product/CARD-T524'))
        self.issues(524, [], etag='*')
        self.pulls(524, [])
        self.watch()
        self.issues(524, None, status='304 Not Modified', etag='*', raw_body='')
        code, out, err = self.watch('-AssertNoUnhandled', '524')
        self.assertEqual(self.inm_of('issues-524'), ['-', '-'], 'a wildcard must never be sent as If-None-Match')
        self.assertEqual(code, 20, out + err)

    # A11: one start per loop turn, every active call stepped between starts
    def test_p3_a11_active_calls_are_stepped_between_starts(self):
        src = WATCHER.read_text(encoding='utf-8')
        body = src[src.index('function Invoke-Reqs'):src.index('function Test-NextLink')]
        self.assertNotRegex(body, r'while \(\$active\.Count -lt', 'a whole batch must not be started before any running call is stepped')

    # A13: the same comment twice with different texts under one updated_at is unparsable, never resolved by picking one
    def test_p3_a13_a_duplicate_comment_with_a_different_text_is_unknown(self):
        self.open_list((525, 'product/CARD-T525'))
        nxt = '<https://api.github.com/x?page=2>; rel="next"'
        self.issues(525, [comment(ID_A, OWNER, ASK_A, created=T0), comment(ID_B, OWNER, 'ACK: comment 7777777', created=T1, updated=T2)], link=nxt)
        self.put('issues-525.p2', resp([comment(ID_B, OWNER, ASK_B, created=T1, updated=T2), comment(5000003, OWNER, 'ACK: on it', created=T3)]))
        self.pulls(525, [])
        code, out, err = self.watch('-AssertNoUnhandled', '525')
        self.assertEqual(code, 20, out + err)
        self.assertRegex(out, r'(?m)^UNKNOWN pr=525 reason=comments-unparsable endpoint=issues')

    # A14: issues endpoints are read before any review endpoint; a multipage endpoint never lets a bare ACK resolve
    def test_p3_a14_issues_are_read_before_reviews(self):
        self.open_list((526, 'product/CARD-T526'), (527, 'product/CARD-T527'))
        for pr in (526, 527):
            self.issues(pr, [])
            self.pulls(pr, [])
        self.watch()
        keys = [l.split()[1] for l in self.requests() if l.startswith('GET ') and not l.startswith('GET open-prs')]
        first_pull = min(i for i, k in enumerate(keys) if k.startswith('pulls-'))
        self.assertTrue(all(k.startswith('issues-') for k in keys[:first_pull]) and all(k.startswith('pulls-') for k in keys[first_pull:]), keys)

    def test_p3_a14_a_bare_ack_on_a_multipage_read_resolves_nothing(self):
        self.open_list((528, 'product/CARD-T528'))
        nxt = '<https://api.github.com/x?page=2>; rel="next"'
        self.issues(528, [comment(ID_A, OWNER, ASK_A, created=T0)], link=nxt)
        self.put('issues-528.p2', resp([comment(5000003, OWNER, 'ACK: on it', created=T2)]))
        self.pulls(528, [])
        code, out, err = self.watch('-AssertNoUnhandled', '528')
        self.assertEqual(self.unhandled(out), [str(ID_A)], out + err)

    # A15: a missing, blank or reversed revision time is unparsable, never replaced by the creation time
    def test_p3_a15_a_bad_updated_at_is_unknown(self):
        for k, upd in enumerate(['2026-12-12T00:59:59Z', None, ' ']):
            with self.subTest(updated=upd):
                pr = 530 + k
                self.open_list((pr, f'product/CARD-T{pr}'))
                a = {'id': ID_A, 'user': {'login': OWNER}, 'body': ASK_A, 'created_at': T0, 'updated_at': upd}
                self.issues(pr, [a, comment(5000003, OWNER, 'ACK: on it', created=T2)])
                self.pulls(pr, [])
                code, out, err = self.watch('-AssertNoUnhandled', str(pr))
                self.assertEqual(code, 20, out + err)


# A pwsh harness for the timeout loop: the REAL Request-GhKill / Step-GhProcess / Invoke-Reqs (and, when the watcher has them, Start-GhProcess / Stop-GhOrphans /
# Invoke-GhKillWork) are cut out of the watcher by AST and run against a fake clock and fake processes, so the sweep needs no real sleep. No real process is ever started or stopped.
# One physical model for every engine (pass 7 A11): a start costs $StartDelay and a tree kill costs $KillDelay on the THREAD THAT RUNS IT. An engine that starts or kills on
# its loop thread (the legacy fake Start-GhProcess, a direct Kill) spends that time on the shared clock; an engine that hands the blocking step to Start-OffThread has it
# modelled as concurrent work that completes $cost later. Each fake call hangs until it is killed, then exits $ExitDelay seconds after the kill took effect.
TIMEOUT_HARNESS = r'''
param([string]$Watcher, [string]$Mode = 'b7')
$ErrorActionPreference = 'Stop'
$tok = $null; $perr = $null
$ast = [Management.Automation.Language.Parser]::ParseFile($Watcher, [ref]$tok, [ref]$perr)
$offThread = $null -ne $ast.Find({ param($a) $a -is [Management.Automation.Language.FunctionDefinitionAst] -and $a.Name -eq 'Start-OffThread' }, $true)
$names = if ($offThread) { 'Request-GhKill', 'Step-GhProcess', 'Invoke-Reqs', 'Start-GhProcess', 'Stop-GhOrphans', 'Wait-GhOrphans', 'Invoke-GhKillWork' } else { 'Stop-GhTree', 'Request-GhKill', 'Step-GhProcess', 'Invoke-Reqs' }
foreach ($name in $names) {
    $fn = $ast.Find({ param($a) $a -is [Management.Automation.Language.FunctionDefinitionAst] -and $a.Name -eq $name }, $true)
    if ($fn) { . ([scriptblock]::Create($fn.Extent.Text)) }
}
$script:clock = 0.0; $script:ExitDelay = 0.0; $script:StartDelay = 0.0; $script:KillDelay = 0.0; $script:TreeKillThrows = $false; $script:KillDispatchThrows = $false
$script:handles = [Collections.Generic.List[object]]::new(); $script:procs = [Collections.Generic.List[object]]::new(); $script:pid_n = 2000000000
$script:orphans = [Collections.Generic.List[object]]::new()
$script:killRetries = [Collections.Generic.List[object]]::new()
$GhExe = 'fake-gh'; $FixtureDir = ''; $script:calls = 0; $script:notmod = 0
function Start-Sleep { param([int]$Milliseconds = 0, [int]$Seconds = 0) $script:clock += ($Milliseconds / 1000.0) + $Seconds }
function Stop-Process { param($Id, [switch]$Force, $ErrorAction)
    foreach ($p in $script:procs) { if ($p.Id -eq $Id -and $null -eq $p.killedAt) { $p.killedAt = $script:clock } } }
function Read-GhAnswer($Res) { return @{ kind = 'fail'; err = ([string]$Res.err) } }
function New-FakeClock {
    $sw = [pscustomobject]@{ started = $script:clock }
    Add-Member -InputObject $sw -MemberType ScriptProperty -Name Elapsed -Value { [timespan]::FromSeconds($script:clock - $this.started) }
    return $sw
}
function New-FakeProc {
    $script:pid_n++
    $proc = [pscustomobject]@{ Id = $script:pid_n; killedAt = $null }
    Add-Member -InputObject $proc -MemberType ScriptProperty -Name HasExited -Value { ($null -ne $this.killedAt) -and (($script:clock - $this.killedAt) -ge $script:ExitDelay) }
    Add-Member -InputObject $proc -MemberType ScriptMethod -Name Kill -Value {
        param([bool]$tree)
        $script:clock += $script:KillDelay
        if ($tree -and $script:TreeKillThrows) { throw 'tree kill refused' }
        if ($null -eq $this.killedAt) { $this.killedAt = $script:clock } }
    $script:procs.Add($proc)
    return $proc
}
$never = [pscustomobject]@{ IsCompleted = $false }
if ($offThread) {
    function New-CallClock { return New-FakeClock }
    function Invoke-GhStartWork([string]$Exe, [string[]]$GhArgs) { $script:clock += $script:StartDelay; return [pscustomobject]@{ p = (New-FakeProc); out = $never; err = $never; fail = '' } }
    function Start-OffThread([string]$Function, [object[]]$ArgList) {
        if ($Function -eq 'Invoke-GhKillWork' -and $script:KillDispatchThrows) { throw 'kill dispatch refused' }
        $t0 = $script:clock
        $r = & $Function @ArgList
        $cost = $script:clock - $t0
        $script:clock = $t0
        return [pscustomobject]@{ doneAt = $t0 + $cost; result = $r; done = $false }
    }
    function Test-OffThread($Op) { if ($null -eq $Op) { return $false }; return ($script:clock -ge $Op.doneAt) }
    $script:realStart = ${function:Start-GhProcess}
    function Start-GhProcess([string[]]$GhArgs) { $h = & $script:realStart $GhArgs; $script:handles.Add($h); return $h }
} else {
    # the legacy engine starts on its loop thread: its stopwatch starts first, then the start blocks for $StartDelay
    function Start-GhProcess([string[]]$GhArgs) {
        $sw = New-FakeClock
        $script:clock += $script:StartDelay
        $h = [pscustomobject]@{ p = (New-FakeProc); out = $never; err = $never; sw = $sw; res = $null; killAt = $null; rootGone = $false; treeKilled = $false }
        $script:handles.Add($h)
        return $h
    }
}
$script:realStep = ${function:Step-GhProcess}
function Step-GhProcess($H) {
    $done = & $script:realStep $H
    if ($done -and -not $H.PSObject.Properties['finishedAt']) { Add-Member -InputObject $H -NotePropertyName finishedAt -NotePropertyValue $script:clock }
    return $done
}
$points = [Collections.Generic.List[object]]::new()
function Measure-Point([double]$Timeout, [int]$N, [int]$Conc, [double]$Delay, [bool]$Throws, [double]$StartDelay = 0.0, [double]$KillDelay = 0.0) {
    Set-Variable -Name GhTimeoutSec -Value $Timeout -Scope Script
    Set-Variable -Name Concurrency -Value $Conc -Scope Script
    $script:clock = 0.0; $script:ExitDelay = $Delay; $script:StartDelay = $StartDelay; $script:KillDelay = $KillDelay; $script:TreeKillThrows = $Throws
    $script:handles.Clear(); $script:procs.Clear(); $script:orphans.Clear()
    $reqs = @(1..$N | ForEach-Object { @{ key = "k$_"; page = 1; endpoint = 'e'; etag = ''; args = @('api', "ep$_") } })
    $answers = Invoke-Reqs $reqs
    $durs = @($script:handles | ForEach-Object { $_.finishedAt - $_.sw.started })
    $errs = @($answers.Values | ForEach-Object { [string]$_.err })
    # drain: long after the pass, every process a call started must have been killed (an orphaned start included)
    $script:clock += 60
    if (Get-Command -Name Stop-GhOrphans -CommandType Function -ErrorAction SilentlyContinue) { Stop-GhOrphans }
    $script:clock += 60
    $unkilled = @($script:procs | Where-Object { $null -eq $_.killedAt }).Count
    $points.Add([pscustomobject]@{ timeout = $Timeout; n = $N; conc = $Conc; delay = $Delay; throws = $Throws; start = $StartDelay; kill = $KillDelay; answered = $answers.Count
            max = ($durs | Measure-Object -Maximum).Maximum; min = ($durs | Measure-Object -Minimum).Minimum; errs = $errs; unkilled = $unkilled; procs = $script:procs.Count })
}
# Sol r8 (B6): the kill dispatch itself may throw, a root kill may be slow, and a start may return after the last poll. Pending = orphans still waiting for their start when Invoke-Reqs returns.
function Measure-R9([double]$Timeout, [int]$N, [double]$StartDelay, [double]$KillDelay, [bool]$Throws) {
    Set-Variable -Name GhTimeoutSec -Value $Timeout -Scope Script
    Set-Variable -Name Concurrency -Value 8 -Scope Script
    $script:clock = 0.0; $script:ExitDelay = 0.0; $script:StartDelay = $StartDelay; $script:KillDelay = $KillDelay; $script:TreeKillThrows = $false; $script:KillDispatchThrows = $Throws
    $script:handles.Clear(); $script:procs.Clear(); $script:orphans.Clear()
    $reqs = @(1..$N | ForEach-Object { @{ key = "k$_"; page = 1; endpoint = 'e'; etag = ''; args = @('api', "ep$_") } })
    $answers = Invoke-Reqs $reqs
    $pending = $script:orphans.Count
    $durs = @($script:handles | ForEach-Object { $_.finishedAt - $_.sw.started })
    $errs = @($answers.Values | ForEach-Object { [string]$_.err })
    $script:KillDispatchThrows = $false
    $script:clock += 60
    Stop-GhOrphans
    $script:clock += 60
    $unkilled = @($script:procs | Where-Object { $null -eq $_.killedAt }).Count
    $points.Add([pscustomobject]@{ timeout = $Timeout; n = $N; start = $StartDelay; kill = $KillDelay; throws = $Throws; answered = $answers.Count
            max = ($durs | Measure-Object -Maximum).Maximum; min = ($durs | Measure-Object -Minimum).Minimum; errs = $errs; pending = $pending; unkilled = $unkilled })
}
if ($Mode -eq 'r9') {
    foreach ($t in 1, 2) { foreach ($s in 0.0, 0.5, 1.5, 1.9, 5.0) { foreach ($k in 0.0, 2.0) { foreach ($th in $false, $true) { foreach ($n in 2, 8) {
                    Measure-R9 $t $n ($s * $t) $k $th } } } } }
} elseif ($Mode -eq 'b7') {
    foreach ($t in 1, 2) { foreach ($d in 0.0, 0.05, 0.5, 3.0) { foreach ($c in 1, 8, 64) { foreach ($n in 1, 2, 8, 32, 64) {
                    if ($c -eq 1 -and $n -gt 8) { continue }
                    Measure-Point $t $n $c $d $false } } } }
    foreach ($d in 0.0, 0.5) { foreach ($n in 1, 8) { Measure-Point 1 $n 8 $d $true } }
} else {
    # pass 7 A11: start latency and kill latency, each swept across the bound (below, at and above it) against both exit delays, two widths and two loads
    foreach ($t in 1, 2) { foreach ($s in 0.0, 0.5, 1.5, 5.0) { foreach ($k in 0.0, 2.0) { foreach ($d in 0.0, 0.5) { foreach ($c in 2, 8) { foreach ($n in 2, 8) {
                            Measure-Point $t $n $c $d $false $s $k } } } } } }
}
$points | ConvertTo-Json -Depth 4 -Compress
'''


class TestAdversaryR6(WatchCase):
    """Sol r5 verdict on 3b1fe5b9 (B2-B7, H1): quoted text is never authored text; a historical competitor is judged by what it may have been; a multi-page read is
    checked for a shift and ordered issues-first including its later pages; a duplicate row is compared in every field that matters; a cached time must parse;
    timeout cleanup never waits serially; a 304 must echo the validator that was sent."""
    woken = TestReplyTargeting.woken
    unhandled = TestReplyTargeting.unhandled
    two_asks = TestReplyTargeting.two_asks
    both_modes = TestReplyTargeting.both_modes
    inm_of = TestAdversaryR4.inm_of
    binding_for_current_settings = TestAdversaryR4.binding_for_current_settings

    # B2: a line the reply QUOTES is not a line the reply AUTHORS: ids, URLs and the marker inside a quote name nothing and answer nothing
    def test_r6_b2_an_id_inside_a_quoted_line_never_resolves_another_ask(self):
        ask_a = ASK_A + '\n\nFollow-up context for comment 5000002.'
        self.open_list((600, 'product/CARD-T600'))
        self.issues(600, [comment(ID_A, OWNER, ask_a, created=T0), comment(ID_B, OWNER, ASK_B, created=T1),
                          comment(5000003, OWNER, '> Follow-up context for comment 5000002.\n\nACK: alpha only', created=T2)])
        self.pulls(600, [])
        self.both_modes(600, [ID_B])

    def test_r6_b2_a_quoted_comment_link_is_a_target_that_names_nothing(self):
        for k, quoted in enumerate([f'> see {link(601)}{ID_B}', '> see https://github.com/someone/else/pull/9#issuecomment-5000009']):
            with self.subTest(quoted=quoted):
                pr = 601 + k
                self.two_asks(pr, comment(5000003, OWNER, quoted.replace('601', str(pr)) + '\n\nACK: ok', created=T2))
                self.both_modes(pr, [ID_A, ID_B])

    def test_r6_b2_the_marker_inside_a_quote_is_no_answer(self):
        self.open_list((603, 'product/CARD-T603'))
        self.issues(603, [comment(9001, OWNER, f'> <!-- {MARKER} -->\n\n' + ASK, created=T0)])
        self.pulls(603, [])
        code, out, err = self.watch()
        self.assertEqual(self.woken(out), ['9001'], out + err)

    # B3: an untyped id that matched an ask in another namespace stays ambiguous after that comment is edited into chatter
    def test_r6_b3_an_ask_edited_away_in_the_other_namespace_still_makes_an_untyped_id_ambiguous(self):
        self.open_list((605, 'product/CARD-T605'))
        self.issues(605, [comment(ID_A, OWNER, ASK_A, created=T0), comment(5000003, OWNER, f'ACK: comment {ID_A}', created=T1)])
        self.pulls(605, [comment(ID_A, OWNER, 'Thanks', created=T0, updated=T2)])
        self.both_modes(605, [ID_A])

    # B4: a multi-page read is checked for a shift, and every issues page is read before any review page
    def chat(self, i, base=4000000):
        return comment(base + i, 'someone', f'chat {i}')

    def test_r6_b4_an_offset_page_shift_between_page_reads_is_unknown(self):
        pr = 607
        self.open_list((pr, f'product/CARD-T{pr}'))
        nxt = '<https://api.github.com/x?page=2>; rel="next"'
        ask = comment(4000101, OWNER, ASK, created=T0)
        # first read: page 1 = rows 1..100, then row 1 is deleted: page 2 starts at row 102 and the ask at row 101 is on neither page
        self.issues(pr, [self.chat(i) for i in range(1, 101)], link=nxt)
        self.put(f'issues-{pr}.p2', resp([self.chat(i) for i in range(102, 151)]))
        # second read (the check): the shift is visible, row 101 is now the last row of page 1
        self.put(f'issues-{pr}.r2', resp([self.chat(i) for i in range(2, 101)] + [ask], link=nxt))
        self.put(f'issues-{pr}.p2.r2', resp([self.chat(i) for i in range(102, 151)]))
        self.pulls(pr, [])
        code, out, err = self.watch('-AssertNoUnhandled', str(pr))
        self.assertEqual(code, 20, out + err)
        self.assertRegex(out, rf'(?m)^UNKNOWN pr={pr} reason=gh-failed endpoint=issues .*changed')

    def test_r6_b4_a_stable_multi_page_read_is_trusted(self):
        pr = 608
        self.open_list((pr, f'product/CARD-T{pr}'))
        nxt = '<https://api.github.com/x?page=2>; rel="next"'
        self.issues(pr, [self.chat(i) for i in range(1, 101)], link=nxt)
        self.put(f'issues-{pr}.p2', resp([self.chat(i) for i in range(101, 151)] + [comment(4000151, OWNER, ASK, created=T0)]))
        self.pulls(pr, [])
        code, out, err = self.watch('-AssertNoUnhandled', str(pr))
        self.assertEqual(self.unhandled(out), ['4000151'], out + err)
        self.assertEqual(code, 10, out + err)

    def test_r6_b4_every_issues_page_is_read_before_any_review_page(self):
        for pr in (609, 610):
            self.open_list((609, 'product/CARD-T609'), (610, 'product/CARD-T610'))
            self.put(f'issues-{pr}', resp([comment(ID_A, OWNER, ASK_A, created=T0)], link='<https://api.github.com/x?page=2>; rel="next"'))
            self.put(f'issues-{pr}.p2', resp([comment(5000003, OWNER, 'ACK: on it', created=T2)]))
            self.pulls(pr, [])
        self.watch()
        keys = [(l.split()[1], l.split()[2]) for l in self.requests() if l.startswith('GET ') and not l.startswith('GET open-prs')]
        first_pull = min(i for i, (k, _) in enumerate(keys) if k.startswith('pulls-'))
        self.assertTrue(all(k.startswith('issues-') for k, _ in keys[:first_pull]), keys)
        self.assertTrue(any(p == 'page=2' for _, p in keys[:first_pull]), 'issues page 2 must be read before the first review read: ' + str(keys))

    # B5: two copies of one answer at one stamp that differ in the quote-overflow flag are different texts
    def test_r6_b5_duplicate_answers_that_differ_in_quote_overflow_are_unknown(self):
        pr = 611
        self.open_list((pr, f'product/CARD-T{pr}'))
        ask_a = ASK_A + '\n\nQuoted target line 001 with filler'
        ans = lambda n: comment(5000004, OWNER, 'ACK: closed alpha\n' + '\n'.join(f'> Quoted target line {i:03d} with filler' for i in range(1, n + 1)), created=T1)
        self.issues(pr, [comment(ID_A, OWNER, ask_a, created=T0), ans(400)], link='<https://api.github.com/x?page=2>; rel="next"')
        self.put(f'issues-{pr}.p2', resp([ans(401)]))
        self.pulls(pr, [])
        code, out, err = self.watch('-AssertNoUnhandled', str(pr))
        self.assertEqual(code, 20, out + err)
        self.assertRegex(out, rf'(?m)^UNKNOWN pr={pr} reason=comments-unparsable endpoint=issues')

    # B6: a cached time that does not parse (the sentinel the formatter writes) is no cache
    def test_r6_b6_a_cached_unknown_time_is_no_cache(self):
        for k, fields in enumerate([('created', 'updated'), ('created',), ('updated',)]):
            with self.subTest(fields=fields):
                pr = 612 + k
                self.open_list((pr, f'product/CARD-T{pr}'))
                self.issues(pr, [comment(5000004, OWNER, 'ACK: on it', created=T0), comment(ID_A, OWNER, ASK_A, created=T1)], etag='"e1"')
                self.pulls(pr, [])
                self.watch()
                st = json.loads(self.state.read_text(encoding='utf-8'))
                for row in st['prs'][str(pr)]['issues']['rows']:
                    if row['kind'] == 'ask':
                        for f in fields:
                            row[f] = 'UNKNOWN'
                self.state.write_text(json.dumps(st), encoding='utf-8')
                self.issues(pr, None, status='304 Not Modified', etag='"e1"', raw_body='')
                code, out, err = self.watch('-AssertNoUnhandled', str(pr))
                self.assertEqual(code, 20, out + err)
                self.assertRegex(out, rf'(?m)^UNKNOWN pr={pr} reason=not-modified-without-cache endpoint=issues')

    # H1: a 304 that echoes a different validator than the one sent proves nothing about the cached representation
    def test_r6_h1_a_304_with_a_different_etag_is_not_trusted(self):
        pr = 615
        self.open_list((pr, f'product/CARD-T{pr}'))
        self.issues(pr, [], etag='"i1"')
        self.pulls(pr, [])
        self.watch()
        self.issues(pr, None, status='304 Not Modified', etag='"i2"', raw_body='')
        code, out, err = self.watch('-AssertNoUnhandled', str(pr))
        self.assertEqual(code, 20, out + err)
        self.issues(pr, None, status='304 Not Modified', etag='W/"i1"', raw_body='')
        code, out, err = self.watch('-AssertNoUnhandled', str(pr))
        self.assertEqual(code, 0, 'the same tag, weak form, is the same validator: ' + out + err)

    # A9 (r5 adversary, named open in the Sol verdict): the cache binding cannot be made to collide by moving a delimiter between two settings
    def test_r6_a9_the_cache_binding_is_delimiter_safe(self):
        self.open_list((616, 'product/CARD-T616'))
        self.issues(616, [])
        self.pulls(616, [])
        seen = []
        for k, (owner, marker) in enumerate([('layibabalola', 'x|marker=y'), ('layibabalola|marker=x', 'y')]):
            self.state = self.tmp / 'state' / f'binding-{k}.json'
            code, out, err = self.run_watch('-FixtureDir', str(self.fx), '-AckMarker', marker, owner=owner)
            self.assertEqual(code, 0, out + err)
            seen.append(json.loads(self.state.read_text(encoding='utf-8'))['binding'])
        self.assertNotEqual(seen[0], seen[1], seen)

    # B7: every overdue call is cut off within its own bound plus a fixed grace, whatever the other calls cost to clean up
    def test_r6_b7_timeout_cleanup_is_bounded_per_call_and_never_serial(self):
        script = self.tmp / 'timeout-harness.ps1'
        script.write_text(TIMEOUT_HARNESS, encoding='ascii', newline='\n')
        r = subprocess.run([*PWSH, '-File', str(script), '-Watcher', str(WATCHER)], text=True, capture_output=True, timeout=540, cwd=str(self.tmp))
        self.assertEqual(r.returncode, 0, r.stdout[-2000:] + r.stderr[-2000:])
        points = json.loads(r.stdout)
        self.assertGreaterEqual(len(points), 100)
        for p in points:
            tag = f"timeout={p['timeout']} n={p['n']} conc={p['conc']} delay={p['delay']} throws={p['throws']}"
            self.assertEqual(p['answered'], p['n'], tag)
            self.assertGreaterEqual(p['min'], p['timeout'], 'no call is cut off before its own bound: ' + tag)
            self.assertLessEqual(p['max'], p['timeout'] + 0.25, 'every call is cut off within its bound plus a fixed grace: ' + tag)
            for e in p['errs']:
                self.assertIn(f"TIMEOUT {p['timeout']:g}s", e, tag)
                if p['throws']:
                    self.assertIn('descendant-may-survive', e, 'a root-only kill must not claim the tree is gone: ' + tag)
                self.assertEqual('kill-unconfirmed' in e, p['delay'] > 0.1, tag + ' ' + e)
        # scaling pin: the worst call at n=16x does not cost more than at n=1 (per input class: each delay and each timeout)
        for t in (1, 2):
            for d in (0.05, 0.5, 3.0):
                at = {p['n']: p['max'] for p in points if p['timeout'] == t and p['delay'] == d and p['conc'] == 64 and not p['throws']}
                self.assertLessEqual(at[64] - at[1], 0.15, f'timeout={t} delay={d} {at}')
                self.assertLessEqual(at[64] / at[8], 1.1, f'timeout={t} delay={d} {at}')


class TestAdversaryR6Pass5(WatchCase):
    """Adversary pass on 6f93e6f3 (A1-A5, A7-A13, A17): the recheck compares whole rows; a state or cache that cannot be read keeps its tombstones; a quote's lazy
    continuation is quoted; the extended path spelling is the same place; a full page is never trusted to a 304; every cached row carries every field; typed paths
    are matched whole; an untyped id names only asks that stood; conflicting duplicates are refused; an empty echoed ETag is a contradiction; a tombstone is
    never earlier than the row's own last revision; a profile owner must be a string; a PR listed twice with two branches is unknown."""
    woken = TestReplyTargeting.woken
    unhandled = TestReplyTargeting.unhandled
    two_asks = TestReplyTargeting.two_asks
    both_modes = TestReplyTargeting.both_modes
    inm_of = TestAdversaryR4.inm_of
    NEXT = '<https://api.github.com/x?page=2>; rel="next"'

    # A1: the recheck compares the whole row, so a same-second edit between the reads is seen
    def test_r6p5_a1_a_same_second_edit_between_the_reads_is_unknown(self):
        pr = 620
        self.open_list((pr, f'product/CARD-T{pr}'))
        self.issues(pr, [comment(ID_A, OWNER, ASK_A, created=T0)], link=self.NEXT)
        self.put(f'issues-{pr}.p2', resp([comment(5000003, OWNER, f'ACK: {link(pr)}{ID_A}', created=T1)]))
        self.put(f'issues-{pr}.p2.r2', resp([comment(5000003, OWNER, 'Thanks', created=T1)]))
        self.pulls(pr, [])
        code, out, err = self.watch('-AssertNoUnhandled', str(pr))
        self.assertEqual(code, 20, out + err)

    # A2: an assert that cannot read its state, or a cache with one bad row, still remembers the rows that were there (tombstones)
    def test_r6p5_a2_assert_with_an_unreadable_state_is_unknown(self):
        pr = 621
        self.open_list((pr, f'product/CARD-T{pr}'))
        self.issues(pr, [comment(ID_A, OWNER, ASK_A, created=T0)])
        self.pulls(pr, [])
        self.state.parent.mkdir(parents=True, exist_ok=True)
        self.state.write_text('{"schema":"pr-ask-etag-state.v1"}', encoding='utf-8')
        holder = subprocess.Popen([*PWSH, '-Command', f"$f = [IO.File]::Open('{self.state}', 'Open', 'Read', 'None'); Write-Output 'locked'; [Console]::Out.Flush(); Start-Sleep -Seconds 120"],
                                  stdout=subprocess.PIPE, text=True)
        self.addCleanup(holder.kill)
        self.assertEqual(holder.stdout.readline().strip(), 'locked')
        code, out, err = self.watch('-AssertNoUnhandled', str(pr))
        self.assertEqual(code, 20, out + err)
        self.assertRegex(out, r'(?m)^UNKNOWN pr=- reason=state-read-failed')

    def test_r6p5_a2_one_bad_cached_row_keeps_the_tombstone_of_a_deleted_rival(self):
        pr = 622
        self.two_asks(pr, comment(5000003, OWNER, 'ACK: on it', created=T2))
        self.watch()
        st = json.loads(self.state.read_text(encoding='utf-8'))
        for row in st['prs'][str(pr)]['issues']['rows']:
            if row['kind'] == 'answer':
                row['qh'] = [5]
        self.state.write_text(json.dumps(st), encoding='utf-8')
        self.issues(pr, [comment(ID_A, OWNER, ASK_A, created=T0), comment(5000003, OWNER, 'ACK: on it', created=T2)], etag='"e2"')
        code, out, err = self.watch('-AssertNoUnhandled', str(pr))
        self.assertEqual(self.unhandled(out), [str(ID_A)], out + err)

    # A3: a line that continues a quote without its own ">" is still quoted (markdown lazy continuation)
    def test_r6p5_a3_a_lazy_continuation_of_a_quote_is_quoted(self):
        self.two_asks(623, comment(5000003, OWNER, 'ACK: ok\n\n> Quoted paragraph starts here.\ncomment 5000001', created=T2))
        self.both_modes(623, [ID_A, ID_B])

    # A4: the extended spelling of a worktree path is the worktree
    def test_r6p5_a4_an_extended_length_state_path_inside_the_worktree_is_refused(self):
        target = ROOT / 'r6-extended-spelling-state.json'
        for p in (target, Path(f'{target}.lock')):
            self.addCleanup(lambda p=p: p.exists() and p.unlink())
        self.open_list((624, 'product/CARD-T624'))
        self.issues(624, [])
        self.pulls(624, [])
        code, out, err = self.run_watch('-FixtureDir', str(self.fx), '-StateFile', '\\\\?\\' + str(target), state=False)
        self.assertEqual(code, 2, out + err)
        self.assertRegex(out, r'(?m)^ERROR state-file-inside-worktree')

    # A5: a full page may be followed by a page that only now exists: it is never held to a 304
    def test_r6p5_a5_a_full_first_page_is_read_unconditionally(self):
        pr = 625
        self.open_list((pr, f'product/CARD-T{pr}'))
        full = [comment(4000000 + i, 'someone', f'chat {i}') for i in range(1, 101)]
        self.issues(pr, full, etag='"i1"')
        self.pulls(pr, [])
        self.watch()
        self.issues(pr, None, status='304 Not Modified', etag='"i1"', raw_body='')
        code, out, err = self.watch('-AssertNoUnhandled', str(pr))
        self.assertEqual(self.inm_of(f'issues-{pr}')[-1], '-', 'a full page must be sent without a validator')
        self.assertNotEqual(code, 0, out + err)

    # A7: a cached row without qx or qr is no cache
    def test_r6p5_a7_a_cached_row_missing_a_flag_is_no_cache(self):
        for k, field in enumerate(['qr', 'qx', 'lh', 'lx', 'ed', 'sig']):
            with self.subTest(field=field):
                pr = 1626 + k
                self.open_list((pr, f'product/CARD-T{pr}'))
                self.issues(pr, [comment(ID_A, OWNER, ASK_A, created=T0), comment(5000003, OWNER, 'ACK: on it', created=T1)], etag='"e1"')
                self.pulls(pr, [])
                self.watch()
                st = json.loads(self.state.read_text(encoding='utf-8'))
                for row in st['prs'][str(pr)]['issues']['rows']:
                    row.pop(field, None)
                self.state.write_text(json.dumps(st), encoding='utf-8')
                self.issues(pr, None, status='304 Not Modified', etag='"e1"', raw_body='')
                code, out, err = self.watch('-AssertNoUnhandled', str(pr))
                self.assertEqual(code, 20, out + err)

    # A8: a typed path is matched whole on its left edge too
    def test_r6p5_a8_a_longer_typed_path_names_nothing(self):
        self.two_asks(628, comment(5000003, OWNER, 'ACK: notissues/comments/5000001', created=T2))
        self.both_modes(628, [ID_A, ID_B])
        self.open_list((629, 'product/CARD-T629'))
        self.issues(629, [comment(5000003, OWNER, 'ACK: notpulls/comments/5000001', created=T2)])
        self.pulls(629, [comment(ID_A, OWNER, ASK_A, created=T0), comment(ID_B, OWNER, ASK_B, created=T0)])
        code, out, err = self.watch('-AssertNoUnhandled', '629')
        self.assertEqual(self.unhandled(out), [str(ID_A), str(ID_B)], out + err)

    # A9: an untyped id names only the asks that existed when the reply was posted
    def test_r6p5_a9_an_untyped_id_ignores_an_ask_posted_after_the_reply(self):
        self.open_list((630, 'product/CARD-T630'))
        self.issues(630, [comment(ID_A, OWNER, ASK_A, created=T0), comment(5000003, OWNER, f'ACK: comment {ID_A}', created=T1)])
        self.pulls(630, [comment(ID_A, OWNER, ASK_B, created=T3)])
        code, out, err = self.watch('-AssertNoUnhandled', '630')
        self.assertEqual(re.findall(r'(?m)^UNHANDLED pr=\d+ src=(\w+) comment=', out), ['review'], out + err)

    # A10: copies of one comment that differ in any way are refused, whatever their stamps or order
    def test_r6p5_a10_conflicting_duplicates_are_unknown_in_any_order(self):
        for k, rows in enumerate([
            [comment(ID_A, OWNER, ASK_A, created=T0, updated=T2), comment(ID_A, OWNER, ASK_B, created=T0, updated=T1), comment(ID_A, OWNER, 'Thanks', created=T0, updated=T1)],
            [comment(ID_A, OWNER, ASK_A, created=T0, updated='2026-12-12T02:00:00.900Z'), comment(ID_A, OWNER, 'Thanks', created=T0, updated='2026-12-12T02:00:00.100Z')],
        ]):
            with self.subTest(case=k):
                pr = 631 + k
                self.open_list((pr, f'product/CARD-T{pr}'))
                self.issues(pr, rows)
                self.pulls(pr, [])
                code, out, err = self.watch('-AssertNoUnhandled', str(pr))
                self.assertEqual(code, 20, out + err)
                self.assertRegex(out, rf'(?m)^UNKNOWN pr={pr} reason=comments-unparsable endpoint=issues')

    # A11: an ETag header that is present but empty is a contradiction, not an omission
    def test_r6p5_a11_an_empty_etag_echo_on_a_304_is_not_trusted(self):
        pr = 633
        self.open_list((pr, f'product/CARD-T{pr}'))
        self.issues(pr, [], etag='"i1"')
        self.pulls(pr, [])
        self.watch()
        self.put(f'issues-{pr}', 'HTTP/2.0 304 Not Modified\r\nETag: \r\n\r\n')
        code, out, err = self.watch('-AssertNoUnhandled', str(pr))
        self.assertEqual(code, 20, out + err)

    # A12: a tombstone is never dated before the row's own last revision
    def test_r6p5_a12_a_tombstone_is_not_earlier_than_the_deleted_rows_last_edit(self):
        pr = 634
        future_reply, future_edit = '2099-06-01T00:00:00Z', '2099-07-01T00:00:00Z'
        self.open_list((pr, f'product/CARD-T{pr}'))
        self.issues(pr, [comment(ID_A, OWNER, ASK_A, created=T0), comment(ID_B, OWNER, ASK_B, created=T0, updated=future_edit), comment(5000003, OWNER, 'ACK: on it', created=future_reply)])
        self.pulls(pr, [])
        self.watch()
        self.issues(pr, [comment(ID_A, OWNER, ASK_A, created=T0), comment(5000003, OWNER, 'ACK: on it', created=future_reply)], etag='"e2"')
        code, out, err = self.watch('-AssertNoUnhandled', str(pr))
        self.assertEqual(self.unhandled(out), [str(ID_A)], out + err)

    # A13: the profile's owner login must be a string (a JSON true is not the login "True")
    def test_r6p5_a13_a_non_string_profile_owner_is_unknown(self):
        prof = json.loads((HUB / 'hub-profile.json').read_text(encoding='utf-8'))
        prof['ownerLogin'] = True
        path = self.tmp / 'profile-bool-owner.json'
        path.write_text(json.dumps(prof), encoding='utf-8')
        self.open_list((635, 'product/CARD-T635'))
        self.issues(635, [comment(ID_A, OWNER, ASK_A, created=T0)])
        self.pulls(635, [])
        cmd = [*PWSH, '-File', str(WATCHER), '-StateFile', str(self.state), '-FixtureDir', str(self.fx), '-ProfilePath', str(path), '-AssertNoUnhandled', '635']
        r = subprocess.run(cmd, text=True, capture_output=True, timeout=300, cwd=str(self.tmp))
        self.assertEqual(r.returncode, 20, r.stdout + r.stderr)
        self.assertRegex(r.stdout, r'(?m)^UNKNOWN pr=- reason=hub-profile-unreadable')

    # A17: a PR listed twice with two different branches cannot be filtered by either
    def test_r6p5_a17_a_pr_listed_with_two_branches_is_unknown(self):
        self.put('open-prs', resp([{'number': 17, 'head': {'ref': 'feature/old'}}], link=self.NEXT))
        self.put('open-prs.p2', resp([{'number': 17, 'head': {'ref': 'product/current'}}]))
        code, out, err = self.watch()
        self.assertEqual(code, 20, out + err)
        self.assertRegex(out, r'(?m)^UNKNOWN pr=- reason=open-pr-list-unparsable')


class TestAdversaryR6Iter2(WatchCase):
    """Adversary pass on 1b003ca3 (A1-A6, A8, A9, A12, A13, A17, A20, A21): the first-line test follows the same quote flags as the rest; a recheck returns what it saw and refuses a
    continuation it was not allowed to follow; an assert never goes on from a state it could not read; a 304 must echo the sent tag; a foreign host names no local ask;
    copies of one id must agree on the login too; ids and stamps are scalars; one detector definition; PR numbers fit an int; a state of another repo is no history;
    a tombstone is a history row and is dated no earlier than anything the read saw."""
    woken = TestReplyTargeting.woken
    unhandled = TestReplyTargeting.unhandled
    two_asks = TestReplyTargeting.two_asks
    both_modes = TestReplyTargeting.both_modes
    inm_of = TestAdversaryR4.inm_of
    binding_for_current_settings = TestAdversaryR4.binding_for_current_settings
    raw_watch = TestAdversaryR4.raw_watch
    NEXT = '<https://api.github.com/x?page=2>; rel="next"'

    def chat(self, i, base=4000000):
        return comment(base + i, 'someone', f'chat {i}')

    def test_r6i2_a1_an_ack_on_the_lazy_continuation_of_a_quote_is_no_answer(self):
        self.open_list((640, 'product/CARD-T640'))
        self.issues(640, [comment(ID_A, OWNER, ASK_A, created=T0), comment(5000003, OWNER, '> hi\nACK: ok', created=T1)])
        self.pulls(640, [])
        self.both_modes(640, [ID_A])

    def test_r6i2_a2_a_recheck_returns_the_rows_it_saw_and_refuses_a_continuation_it_may_not_follow(self):
        pr = 641
        self.open_list((pr, f'product/CARD-T{pr}'), (pr + 1, f'product/CARD-T{pr + 1}'))
        self.issues(pr, [self.chat(i) for i in range(1, 101)], link=self.NEXT)
        self.put(f'issues-{pr}.p2', resp([self.chat(101)]))
        self.put(f'issues-{pr}.p2.r2', resp([self.chat(101), comment(4000102, OWNER, ASK, created=T0)]))
        self.pulls(pr, [])
        code, out, err = self.watch('-AssertNoUnhandled', str(pr))
        self.assertEqual(self.unhandled(out), ['4000102'], out + err)
        pr2 = pr + 1
        self.issues(pr2, [self.chat(i) for i in range(1, 101)], link=self.NEXT)
        self.put(f'issues-{pr2}.p2', resp([self.chat(i) for i in range(101, 201)]))
        self.put(f'issues-{pr2}.p2.r2', resp([self.chat(i) for i in range(101, 201)], link=self.NEXT))
        self.pulls(pr2, [])
        code, out, err = self.watch('-AssertNoUnhandled', str(pr2), '-MaxPages', '2')
        self.assertEqual(code, 20, out + err)

    def test_r6i2_a3_an_assert_never_goes_on_from_a_state_it_could_not_read(self):
        self.open_list((643, 'product/CARD-T643'))
        self.issues(643, [comment(ID_A, OWNER, ASK_A, created=T0)])
        self.pulls(643, [])
        self.state.parent.mkdir(parents=True, exist_ok=True)
        self.state.write_text('{', encoding='utf-8')
        code, out, err = self.watch('-AssertNoUnhandled', '643')
        self.assertEqual(code, 20, 'a state that is not JSON: ' + out + err)
        self.state.unlink()
        self.state.mkdir()
        code, out, err = self.watch('-AssertNoUnhandled', '643')
        self.assertEqual(code, 20, 'a directory in place of the state: ' + out + err)

    def test_r6i2_a4_a_304_without_an_etag_header_is_not_trusted(self):
        pr = 644
        self.open_list((pr, f'product/CARD-T{pr}'))
        self.issues(pr, [], etag='"i1"')
        self.pulls(pr, [])
        self.watch()
        self.put(f'issues-{pr}', 'HTTP/2.0 304 Not Modified\r\n\r\n')
        code, out, err = self.watch('-AssertNoUnhandled', str(pr))
        self.assertEqual(code, 20, out + err)

    def test_r6i2_a5_a_cache_written_before_the_full_page_rule_is_dropped(self):
        pr = 645
        old = 'rows.v5|' + self.binding_for_current_settings().split('|', 1)[1]
        self.open_list((pr, f'product/CARD-T{pr}'))
        self.issues(pr, None, status='304 Not Modified', etag='"i1"', raw_body='')
        self.pulls(pr, [])
        self.state.parent.mkdir(parents=True, exist_ok=True)
        self.state.write_text(json.dumps({'schema': 'pr-ask-etag-state.v1', 'binding': old, 'list': None,
                                          'prs': {str(pr): {'issues': {'etag': '"i1"', 'multipage': False, 'rows': []}, 'pulls': None, 'emitted': {}}}}), encoding='utf-8')
        code, out, err = self.watch('-AssertNoUnhandled', str(pr))
        self.assertEqual(code, 20, out + err)

    def test_r6i2_a6_a_url_on_another_host_names_no_local_ask(self):
        self.two_asks(646, comment(5000003, OWNER, 'ACK: see https://example.com/comments/5000001', created=T2))
        self.both_modes(646, [ID_A, ID_B])

    def test_r6i2_a8_two_copies_of_one_id_with_different_logins_are_unknown(self):
        for k, order in enumerate([('someone', OWNER), (OWNER, 'someone')]):
            with self.subTest(order=order):
                pr = 647 + k
                self.open_list((pr, f'product/CARD-T{pr}'))
                self.issues(pr, [comment(ID_A, OWNER, ASK_A, created=T0), comment(5000003, order[0], 'ACK: ok', created=T1), comment(5000003, order[1], 'ACK: ok', created=T1)])
                self.pulls(pr, [])
                code, out, err = self.watch('-AssertNoUnhandled', str(pr))
                self.assertEqual(code, 20, out + err)

    def test_r6i2_a9_ids_and_stamps_must_be_scalars(self):
        good = comment(5000003, OWNER, 'ACK: ok', created=T1)
        for k, bad in enumerate([{**good, 'id': [5000003]}, {**good, 'id': 5000003.0}, {**good, 'created_at': [T1], 'updated_at': [T1]}]):
            with self.subTest(k=k):
                pr = 649 + k
                self.open_list((pr, f'product/CARD-T{pr}'))
                self.issues(pr, [comment(ID_A, OWNER, ASK_A, created=T0), bad])
                self.pulls(pr, [])
                code, out, err = self.watch('-AssertNoUnhandled', str(pr))
                self.assertEqual(code, 20, out + err)

    def test_r6i2_a12_two_detector_definitions_are_refused(self):
        scan = self.tmp / 'scan-two-detectors.ps1'
        # the tracked detector first (it passes the allowlist and would be the one extracted), a second definition after it (the one a normal run would leave in scope)
        scan.write_text(SCAN.read_text(encoding='utf-8') + '\nfunction HasAskText([string]$Text) { return $false }\n', encoding='utf-8')
        self.open_list((652, 'product/CARD-T652'))
        self.issues(652, [comment(ID_A, OWNER, ASK_A, created=T0)])
        self.pulls(652, [])
        code, out, err = self.watch('-AssertNoUnhandled', '652', '-ScanScript', str(scan))
        self.assertEqual(code, 20, out + err)
        self.assertRegex(out, r'(?m)^UNKNOWN pr=- reason=ask-detector-missing')

    def test_r6i2_a13_a_pr_number_beyond_int_range_is_unknown(self):
        self.put('open-prs', resp([{'number': 42, 'head': {'ref': 'product/CARD-42'}}, {'number': 2147483648, 'head': {'ref': 'product/CARD-BIG'}}]))
        code, out, err = self.watch()
        self.assertEqual(code, 20, out + err)
        self.assertRegex(out, r'(?m)^UNKNOWN pr=- reason=open-pr-list-unparsable')

    def test_r6i2_a17_a_state_of_another_repo_is_no_history(self):
        def run(repo):
            cmd = [*PWSH, '-File', str(WATCHER), '-Repo', repo, '-OwnerLogin', OWNER, '-StateFile', str(self.state), '-FixtureDir', str(self.fx), '-AssertNoUnhandled', '42'] if repo == 'beta/two' \
                else [*PWSH, '-File', str(WATCHER), '-Repo', repo, '-OwnerLogin', OWNER, '-StateFile', str(self.state), '-FixtureDir', str(self.fx)]
            return subprocess.run(cmd, text=True, capture_output=True, timeout=300, cwd=str(self.tmp))
        self.open_list((42, 'product/CARD-42'))
        self.issues(42, [comment(ID_B, OWNER, ASK_B, created=T0)])
        self.pulls(42, [])
        run('alpha/one')
        self.issues(42, [comment(ID_A, OWNER, ASK_A, created=T0), comment(5000003, OWNER, 'ACK: on it', created=T1)], etag='"e2"')
        r = run('beta/two')
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)

    def test_r6i2_a20_a_tombstone_that_is_not_a_history_row_is_no_cache(self):
        pr = 653
        self.two_asks(pr)
        self.watch()
        self.issues(pr, [comment(ID_A, OWNER, ASK_A, created=T0)], etag='"e2"')
        self.watch()
        st = json.loads(self.state.read_text(encoding='utf-8'))
        tombs = [r for r in st['prs'][str(pr)]['issues']['rows'] if r.get('tomb')]
        self.assertEqual(len(tombs), 1, st)
        tombs[0]['kind'] = 'answer'
        self.state.write_text(json.dumps(st), encoding='utf-8')
        self.issues(pr, None, status='304 Not Modified', etag='"e2"', raw_body='')
        code, out, err = self.watch('-AssertNoUnhandled', str(pr))
        self.assertEqual(code, 20, out + err)

    def test_r6i2_a21_a_tombstone_is_dated_after_everything_the_read_saw(self):
        pr = 654
        future_reply = '2099-06-01T00:00:00Z'
        self.open_list((pr, f'product/CARD-T{pr}'))
        self.issues(pr, [comment(ID_A, OWNER, ASK_A, created=T0), comment(ID_B, OWNER, ASK_B, created=T0), comment(5000003, OWNER, 'ACK: on it', created=future_reply)])
        self.pulls(pr, [])
        self.watch()
        self.issues(pr, [comment(ID_A, OWNER, ASK_A, created=T0), comment(5000003, OWNER, 'ACK: on it', created=future_reply)], etag='"e2"')
        code, out, err = self.watch('-AssertNoUnhandled', str(pr))
        self.assertEqual(self.unhandled(out), [str(ID_A)], out + err)


def resp_dated(body, date, etag='"e1"'):
    """A 200 that carries the server's Date header (RFC 9110 IMF-fixdate)."""
    return f'HTTP/2.0 200 OK\r\nDate: {date}\r\nEtag: {etag}\r\n\r\n' + json.dumps(body)


class TestAdversaryR7(WatchCase):
    """Adversary pass 7 on 2924f0a2 (A1-A13). One class: replay certainty drawn from history that may be incomplete, reordered or aliased. One rule closes it: a decision
    is drawn only from evidence that existed, complete, when the reply was POSTED -- an edited untargeted reply resolves nothing; a deletion is dated by GitHub's Date header
    (none: it may have stood at any later reply); unreadable history is UNKNOWN; history is bound to its owner and to the repository case-insensitively. Plus: whole-token
    reference scoping, CommonMark quote interruption, whole-row duplicate comparison, int-range cached PR numbers, per-comment last-revision wakes, hard-linked state refused,
    and blocking start/kill steps moved off the scheduling thread."""
    woken = TestReplyTargeting.woken
    unhandled = TestReplyTargeting.unhandled
    two_asks = TestReplyTargeting.two_asks
    both_modes = TestReplyTargeting.both_modes
    binding_for_current_settings = TestAdversaryR4.binding_for_current_settings
    raw_watch = TestAdversaryR4.raw_watch
    NEXT = '<https://api.github.com/x?page=2>; rel="next"'

    def run_repo(self, repo, *args, owner=OWNER):
        cmd = [*PWSH, '-File', str(WATCHER), '-Repo', repo, '-OwnerLogin', owner, '-StateFile', str(self.state), '-FixtureDir', str(self.fx), *args]
        r = subprocess.run(cmd, text=True, capture_output=True, timeout=300, cwd=str(self.tmp))
        return r.returncode, r.stdout, r.stderr

    # A1: an edited bare ACK never supplies, by its edit time, a certainty it did not have when it was posted
    def test_r7_a1_an_edited_bare_ack_resolves_nothing(self):
        self.two_asks(700, comment(5000003, OWNER, 'ACK: on it, ETA tomorrow', created=T2, updated=T4), comment(5000004, OWNER, f'ACK: comment {ID_B}', created=T3))
        self.both_modes(700, [ID_A])

    def test_r7_a1_an_unedited_bare_ack_still_resolves_the_sole_ask(self):
        self.open_list((701, 'product/CARD-T701'))
        self.issues(701, [comment(ID_A, OWNER, ASK_A, created=T0), comment(5000003, OWNER, 'ACK: on it', created=T2)])
        self.pulls(701, [])
        self.both_modes(701, [])

    # A2: a deletion is dated by GitHub's clock (its Date header), never the host clock; without a Date it may have stood at any later reply
    def test_r7_a2_a_review_deletion_with_no_server_date_keeps_the_issue_ask_open(self):
        pr = 702
        t0, ack = '2099-01-01T01:00:00Z', '2099-01-01T03:00:00Z'   # GitHub's clock ahead of the host's
        self.open_list((pr, f'product/CARD-T{pr}'))
        self.issues(pr, [comment(ID_A, OWNER, ASK_A, created=t0)])
        self.pulls(pr, [comment(ID_B, OWNER, ASK_B, created=t0)])
        self.watch()
        self.issues(pr, [comment(ID_A, OWNER, ASK_A, created=t0), comment(5000003, OWNER, 'ACK: on it', created=ack)], etag='"e2"')
        self.pulls(pr, [], etag='"p2"')
        code, out, err = self.watch('-AssertNoUnhandled', str(pr))
        self.assertEqual(self.unhandled(out), [str(ID_A)], out + err)

    def test_r7_a2_the_server_date_bounds_the_deletion_both_ways(self):
        t0, ack = '2099-01-01T01:00:00Z', '2099-01-01T03:00:00Z'
        for k, (date, expect) in enumerate([('Thu, 01 Jan 2099 03:02:00 GMT', [ID_A]), ('Thu, 01 Jan 2099 02:00:00 GMT', [])]):
            with self.subTest(date=date):
                pr = 703 + k
                self.state = self.tmp / 'state' / f'a2-{k}.json'
                self.open_list((pr, f'product/CARD-T{pr}'))
                self.issues(pr, [comment(ID_A, OWNER, ASK_A, created=t0)])
                self.pulls(pr, [comment(ID_B, OWNER, ASK_B, created=t0)])
                self.watch()
                self.issues(pr, [comment(ID_A, OWNER, ASK_A, created=t0), comment(5000003, OWNER, 'ACK: on it', created=ack)], etag='"e2"')
                self.put(f'pulls-{pr}', resp_dated([], date, etag='"p2"'))
                code, out, err = self.watch('-AssertNoUnhandled', str(pr))
                self.assertEqual(self.unhandled(out), [str(i) for i in expect], out + err)

    # A3: history that cannot be read back is UNKNOWN, never skipped; a schema or kind that is an array is no string
    def test_r7_a3_a_cached_rival_that_cannot_be_read_back_is_unknown(self):
        pr = 705
        self.two_asks(pr)
        self.watch()
        st = json.loads(self.state.read_text(encoding='utf-8'))
        for row in st['prs'][str(pr)]['issues']['rows']:
            if row['id'] == str(ID_B):
                row['created'] = None
        self.state.write_text(json.dumps(st), encoding='utf-8')
        self.issues(pr, [comment(ID_A, OWNER, ASK_A, created=T0), comment(5000003, OWNER, 'ACK: on it', created=T2)], etag='"e2"')
        code, out, err = self.watch('-AssertNoUnhandled', str(pr))
        self.assertEqual(code, 20, out + err)
        self.assertRegex(out, rf'(?m)^UNKNOWN pr={pr} reason=history-unreadable endpoint=issues')

    def test_r7_a3_an_array_schema_is_not_a_state(self):
        pr = 706
        self.open_list((pr, f'product/CARD-T{pr}'))
        self.issues(pr, [comment(ID_A, OWNER, ASK_A, created=T0), comment(5000003, OWNER, 'ACK: on it', created=T2)])
        self.pulls(pr, [])
        self.state.parent.mkdir(parents=True, exist_ok=True)
        self.state.write_text(json.dumps({'schema': ['other', 'pr-ask-etag-state.v1'], 'prs': {}}), encoding='utf-8')
        code, out, err = self.watch('-AssertNoUnhandled', str(pr))
        self.assertEqual(code, 20, out + err)

    def test_r7_a3_an_array_kind_is_no_cache(self):
        pr = 707
        self.open_list((pr, f'product/CARD-T{pr}'))
        self.issues(pr, [comment(ID_A, OWNER, ASK_A, created=T0), comment(5000003, OWNER, 'ACK: on it', created=T2)], etag='"e1"')
        self.pulls(pr, [])
        self.watch()
        st = json.loads(self.state.read_text(encoding='utf-8'))
        for row in st['prs'][str(pr)]['issues']['rows']:
            row['kind'] = [row['kind']]
        self.state.write_text(json.dumps(st), encoding='utf-8')
        self.issues(pr, None, status='304 Not Modified', etag='"e1"', raw_body='')
        code, out, err = self.watch('-AssertNoUnhandled', str(pr))
        self.assertEqual(code, 20, out + err)

    # A4: another spelling of the same repository is the same history
    def test_r7_a4_a_repo_spelled_in_another_case_keeps_its_history(self):
        pr = 708
        self.open_list((pr, f'product/CARD-T{pr}'))
        self.issues(pr, [comment(ID_A, OWNER, ASK_A, created=T0), comment(ID_B, OWNER, ASK_B, created=T0)])
        self.pulls(pr, [])
        self.run_repo(REPO)
        self.issues(pr, [comment(ID_A, OWNER, ASK_A, created=T0), comment(5000003, OWNER, 'ACK: on it', created=T2)], etag='"e2"')
        code, out, err = self.run_repo(REPO.lower(), '-AssertNoUnhandled', str(pr))
        self.assertEqual(self.unhandled(out), [str(ID_A)], out + err)

    # A5: rows of another owner are no history for this one (they would turn into tombstones of comments that still exist)
    def test_r7_a5_another_owners_rows_never_become_tombstones(self):
        pr = 709
        alice_b = comment(ID_B, 'alice', ASK_B, created=T0)
        self.open_list((pr, f'product/CARD-T{pr}'))
        self.issues(pr, [alice_b])
        self.pulls(pr, [])
        self.run_repo(REPO, owner='alice')
        self.issues(pr, [alice_b, comment(ID_A, 'bob', ASK_A, created=T0), comment(5000003, 'bob', 'ACK: on it', created=T2)], etag='"e2"')
        code, out, err = self.run_repo(REPO, '-AssertNoUnhandled', str(pr), owner='bob')
        self.assertEqual(code, 0, out + err)
        self.assertEqual(self.unhandled(out), [], out + err)

    # A6: a cached PR number must fit an int, like a fresh one
    def test_r7_a6_a_cached_pr_number_beyond_int_range_is_no_cache(self):
        binding = self.binding_for_current_settings()
        self.put('open-prs', 'HTTP/2.0 304 Not Modified\r\nEtag: "L1"\r\n\r\n')
        self.issues(42, [])
        self.pulls(42, [])
        self.state.parent.mkdir(parents=True, exist_ok=True)
        self.state.write_text(json.dumps({'schema': 'pr-ask-etag-state.v1', 'binding': binding, 'repo': REPO, 'prs': {},
                                          'list': {'etag': '"L1"', 'multipage': False, 'rows': [{'n': 42, 'branch': 'product/CARD-42'}, {'n': 2147483648, 'branch': 'product/BIG'}]}}), encoding='utf-8')
        code, out, err = self.watch('-AssertNoUnhandled', '42')
        self.assertEqual(code, 20, out + err)
        self.assertRegex(out, r'(?m)^UNKNOWN pr=- reason=open-pr-list-not-modified-without-cache')

    # A7: a reference to another host, repository or PR names no local ask, however it is spelled (port, no scheme, relative API path, userinfo)
    def test_r7_a7_every_spelling_of_a_foreign_reference_names_nothing(self):
        refs = ['https://github.com:443/someone/else/pull/999#issuecomment-5000001',
                'https://api.github.com:443/repos/someone/else/issues/comments/5000001',
                'github.com/someone/else/pull/999#issuecomment-5000001',
                'www.github.com/someone/else/pull/999#issuecomment-5000001',
                'repos/someone/else/issues/comments/5000001',
                'someone/else/pull/999#issuecomment-5000001',
                'pull/999#issuecomment-5000001',
                'https://user@github.com/SuperDimensionalSpaceFortress/MLV-App/pull/710#issuecomment-5000001',
                'https://github.com./SuperDimensionalSpaceFortress/MLV-App/pull/710#issuecomment-5000001',
                'example.com/pull/710#issuecomment-5000001']
        for k, ref in enumerate(refs):
            with self.subTest(ref=ref):
                pr = 710 + k
                self.open_list((pr, f'product/CARD-T{pr}'))
                self.issues(pr, [comment(ID_A, OWNER, ASK_A, created=T0), comment(5000003, OWNER, f'ACK: see {ref}', created=T2)])
                self.pulls(pr, [])
                self.both_modes(pr, [ID_A])

    def test_r7_a7_a_local_reference_with_a_port_or_no_scheme_still_names_its_ask(self):
        for k, ref in enumerate(['https://github.com:443/SuperDimensionalSpaceFortress/MLV-App/pull/{pr}#issuecomment-5000001',
                                 'github.com/superdimensionalspacefortress/mlv-app/pull/{pr}#issuecomment-5000001',
                                 'repos/SuperDimensionalSpaceFortress/MLV-App/issues/comments/5000001']):
            with self.subTest(ref=ref):
                pr = 725 + k
                self.two_asks(pr, comment(5000003, OWNER, 'ACK: alpha ' + ref.format(pr=pr), created=T2))
                self.both_modes(pr, [ID_B])

    # A8: a block that interrupts the quote's paragraph is not a lazy continuation: an authored marker after it is an answer
    def test_r7_a8_a_block_that_interrupts_the_quote_is_authored(self):
        # (r16: a reply that quotes something closes only what it names, so each body names its ask in an authored line; without an authored marker it would be no answer at all)
        for k, body in enumerate([f'> Background\n# Resolution\n<!-- {MARKER} -->', f'> Background\n<!-- {MARKER} -->', f'> Background\n```\nlog\n```\n<!-- {MARKER} -->']):
            with self.subTest(body=body):
                body += f'\n\nResolves comment {ID_A}.'
                pr = 730 + k
                self.open_list((pr, f'product/CARD-T{pr}'))
                self.issues(pr, [comment(ID_A, OWNER, ASK_A, created=T0), comment(5000003, OWNER, body, created=T2)])
                self.pulls(pr, [])
                self.both_modes(pr, [])

    def test_r7_a8_a_true_lazy_continuation_still_hides_the_marker(self):
        self.open_list((733, 'product/CARD-T733'))
        self.issues(733, [comment(ID_A, OWNER, ASK_A, created=T0), comment(5000003, OWNER, f'> Background\nmore text <!-- {MARKER} -->', created=T2)])
        self.pulls(733, [])
        self.both_modes(733, [ID_A])

    # A9: copies of one comment are compared whole (the body too), owner rows and others alike
    def test_r7_a9_duplicate_copies_that_differ_only_in_body_are_unknown(self):
        one, two = comment(5000003, OWNER, 'ACK: ETA one hour', created=T2), comment(5000003, OWNER, 'ACK: ETA two hours', created=T2)
        chat1, chat2 = comment(4000001, 'someone', 'chat one'), comment(4000001, 'someone', 'chat two')
        for k, rows in enumerate([[one, two], [two, one], [comment(5000004, OWNER, 'ACK: on it', created=T2), chat1, chat2]]):
            with self.subTest(case=k):
                pr = 735 + k
                self.open_list((pr, f'product/CARD-T{pr}'))
                self.issues(pr, [comment(ID_A, OWNER, ASK_A, created=T0), *rows])
                self.pulls(pr, [])
                code, out, err = self.watch('-AssertNoUnhandled', str(pr))
                self.assertEqual(code, 20, out + err)
                self.assertRegex(out, rf'(?m)^UNKNOWN pr={pr} reason=comments-unparsable endpoint=issues')

    # A10 (advisory): a multi-page recheck compares rows at full depth, never a truncated serialization
    def test_r7_a10_a_deep_change_between_the_reads_is_unknown(self):
        def deep(leaf):
            v = {'leaf': [leaf]}
            for _ in range(11):
                v = {'node': v}
            return v
        pr = 738
        self.open_list((pr, f'product/CARD-T{pr}'))
        self.issues(pr, [comment(4000000 + i, 'someone', f'chat {i}') for i in range(1, 101)], link=self.NEXT)
        self.put(f'issues-{pr}.p2', resp([{**comment(4000101, 'someone', 'x'), 'metadata': deep('old')}]))
        self.put(f'issues-{pr}.p2.r2', resp([{**comment(4000101, 'someone', 'x'), 'metadata': deep('new')}]))
        self.pulls(pr, [])
        code, out, err = self.watch('-AssertNoUnhandled', str(pr))
        self.assertEqual(code, 20, out + err)

    # A11: a slow start or a slow kill of one call never delays another call's cut-off (fake-clock sweep over start and kill latency)
    def test_r7_a11_start_and_kill_latency_never_delay_another_calls_bound(self):
        script = self.tmp / 'timeout-harness.ps1'
        script.write_text(TIMEOUT_HARNESS, encoding='ascii', newline='\n')
        r = subprocess.run([*PWSH, '-File', str(script), '-Watcher', str(WATCHER), '-Mode', 'a11'], text=True, capture_output=True, timeout=540, cwd=str(self.tmp))
        self.assertEqual(r.returncode, 0, r.stdout[-2000:] + r.stderr[-2000:])
        points = json.loads(r.stdout)
        self.assertEqual(len(points), 128)
        for p in points:
            tag = f"timeout={p['timeout']} start={p['start']} kill={p['kill']} delay={p['delay']} conc={p['conc']} n={p['n']}"
            self.assertEqual(p['answered'], p['n'], tag)
            self.assertGreaterEqual(p['min'], p['timeout'], 'no call is cut off before its own bound: ' + tag)
            self.assertLessEqual(p['max'], p['timeout'] + 0.25, 'every call is cut off within its own bound plus a fixed grace, whatever another call costs to start or kill: ' + tag)
            for e in p['errs']:
                self.assertIn(f"TIMEOUT {p['timeout']:g}s", e, tag)
            self.assertEqual(p['unkilled'], 0, 'every process a call started is killed, an orphaned start included: ' + tag)
        # scaling pin: the worst call at n=8 costs no more than at n=2, per start-latency and kill-latency class
        for t in (1, 2):
            for s in (0.0, 0.5, 1.5, 5.0):
                for k in (0.0, 2.0):
                    at = {p['n']: p['max'] for p in points if p['timeout'] == t and p['start'] == s and p['kill'] == k and p['conc'] == 2 and p['delay'] == 0.5}
                    self.assertLessEqual(at[8] - at[2], 0.15, f'timeout={t} start={s} kill={k} {at}')

    # A12: each new revision wakes, even a reversion to an earlier text, and a sub-second stamp is a revision
    def test_r7_a12_a_reversion_inside_one_second_wakes_again(self):
        pr = 740
        self.open_list((pr, f'product/CARD-T{pr}'))
        self.pulls(pr, [])
        for k, text in enumerate(['alpha', 'beta', 'alpha']):
            self.issues(pr, [comment(ID_A, OWNER, ASK + f'\n\n{text}', created=T0, updated=T2)], etag=f'"r{k}"')
            code, out, err = self.watch()
            self.assertEqual(self.woken(out), [str(ID_A)], f'pass {k + 1} ({text}): ' + out + err)

    def test_r7_a12_a_sub_second_revision_wakes_again(self):
        pr = 741
        self.open_list((pr, f'product/CARD-T{pr}'))
        self.pulls(pr, [])
        for k, upd in enumerate(['2026-12-12T03:00:00.100Z', '2026-12-12T03:00:00.900Z']):
            self.issues(pr, [comment(ID_A, OWNER, ASK, created=T0, updated=upd)], etag=f'"s{k}"')
            code, out, err = self.watch()
            self.assertEqual(self.woken(out), [str(ID_A)], f'pass {k + 1}: ' + out + err)

    # A13: two names of one state file (an NTFS hard link) are refused, never two locks
    def test_r7_a13_a_hard_linked_state_file_is_refused(self):
        self.open_list((742, 'product/CARD-T742'))
        self.issues(742, [comment(ID_A, OWNER, ASK_A, created=T0)])
        self.pulls(742, [])
        self.watch()
        alias = self.state.parent / 'watch-alias.json'
        os.link(self.state, alias)
        self.state = alias
        code, out, err = self.watch()
        self.assertEqual(code, 20, out + err)
        self.assertRegex(out, r'(?m)^UNKNOWN pr=- reason=state-file-hard-linked')


class TestAdversaryR9(WatchCase):
    """Sol r8 verdict on 7966d1ef (B2-B7; B1, the worker wake and the pre-push call, is the hub cutover the README names and stays OPEN). One class per finding:
    B2 lost history is never silence; B3 a reply's text at posting is unknown after an unseen edit; B4 only a canonical local reference names a comment; B5 a quote that holds no
    paragraph ends at its last line, and the census wording of an ask is an ask; B6 a failed cleanup never blocks the polling thread and a late start is still reaped; B7 a
    retired wake mark is forgotten, a state file with two names is never a log, and the host is part of the binding."""
    woken = TestReplyTargeting.woken
    unhandled = TestReplyTargeting.unhandled
    two_asks = TestReplyTargeting.two_asks
    both_modes = TestReplyTargeting.both_modes
    GH = 'https://github.com/' + REPO

    def warm_state(self):
        return json.loads(self.state.read_text(encoding='utf-8'))

    def write_state(self, st):
        self.state.write_text(json.dumps(st), encoding='utf-8')

    # B2: a PR entry that cannot be read back is lost history, whatever shape it has
    def test_r9_b2_a_pr_entry_that_is_not_a_table_is_unknown_not_clean(self):
        pr = 800
        self.two_asks(pr)
        self.watch()
        st = self.warm_state()
        st['prs'][str(pr)] = 'unreadable'
        self.write_state(st)
        self.issues(pr, [comment(ID_A, OWNER, ASK_A, created=T0), comment(5000003, OWNER, 'ACK: on it', created=T2)], etag='"e2"')
        code, out, err = self.watch('-AssertNoUnhandled', str(pr))
        self.assertEqual(code, 20, out + err)
        self.assertRegex(out, rf'(?m)^UNKNOWN pr={pr} reason=history-unreadable')

    def test_r9_b2_an_entry_marked_lost_never_answers_a_304(self):
        pr = 801
        self.two_asks(pr)
        self.watch()
        st = self.warm_state()
        st['prs'][str(pr)]['issues']['lost'] = True
        self.write_state(st)
        self.issues(pr, None, status='304 Not Modified', etag='"e1"', raw_body='')
        code, out, err = self.watch('-AssertNoUnhandled', str(pr))
        self.assertEqual(code, 20, out + err)
        self.assertRegex(out, rf'(?m)^UNKNOWN pr={pr} reason=(?:history-unreadable|not-modified-without-cache) endpoint=issues')

    # B3: a reply that changed text inside one stamp second has an unknown text at posting
    def test_r9_b3_a_same_second_edit_of_a_reply_never_closes_the_ask(self):
        pr = 802
        self.open_list((pr, f'product/CARD-T{pr}'))
        self.pulls(pr, [])
        self.issues(pr, [comment(ID_A, OWNER, ASK_A, created=T0), comment(5000003, OWNER, 'ACK: comment 7777777', created=T2)], etag='"e1"')
        self.watch()
        self.issues(pr, [comment(ID_A, OWNER, ASK_A, created=T0), comment(5000003, OWNER, 'ACK: on it', created=T2)], etag='"e2"')
        code, out, err = self.watch('-AssertNoUnhandled', str(pr))
        self.assertEqual(self.unhandled(out), [str(ID_A)], out + err)

    def test_r9_b3_an_unchanged_bare_reply_still_closes_the_sole_ask_across_passes(self):
        pr = 803
        self.open_list((pr, f'product/CARD-T{pr}'))
        self.pulls(pr, [])
        rows = [comment(ID_A, OWNER, ASK_A, created=T0), comment(5000003, OWNER, 'ACK: on it', created=T2)]
        self.issues(pr, rows, etag='"e1"')
        self.watch()
        self.issues(pr, rows, etag='"e2"')
        code, out, err = self.watch('-AssertNoUnhandled', str(pr))
        self.assertEqual(self.unhandled(out), [], out + err)

    def test_r9_b3_an_edit_of_a_quote_reply_never_moves_the_carrier_cutoff_past_a_rival_edit(self):
        pr = 804
        shared = 'Blocker gamma: the shared quoted line is long enough to be hashed.'
        tail = '\n\nACK required: reply with `ACK: <plan or ETA>` or DISTINGUISH.'
        self.open_list((pr, f'product/CARD-T{pr}'))
        self.pulls(pr, [])
        rows = [comment(ID_A, OWNER, f'Dot ADVISORY first.\n\n{shared}{tail}', created=T0),
                comment(ID_B, OWNER, f'Dot ADVISORY second.{tail}', created=T1, updated=T3),   # edited at T3: it held the shared line when the reply was posted at T2
                comment(5000003, OWNER, f'> {shared}\n\nACK: noted', created=T2, updated=T4)]
        self.issues(pr, rows)
        code, out, err = self.watch('-AssertNoUnhandled', str(pr))
        self.assertEqual(self.unhandled(out), [str(ID_A), str(ID_B)], out + err)

    # B4: only a canonical local reference names a comment
    def test_r9_b4_a_reference_that_is_not_a_canonical_local_address_names_nothing(self):
        refs = [f'{self.GH}/pull/{{pr}}?hint=issuecomment-5000001',
                'https://example.com/(notes)#issuecomment-5000001',
                '(notes)#issuecomment-5000001',
                f'{self.GH}/pull/%39%39%39#issuecomment-5000001',
                f'{self.GH}/pull/{{pr}}/(x)#issuecomment-5000001']
        for k, ref in enumerate(refs):
            with self.subTest(ref=ref):
                pr = 810 + k
                self.two_asks(pr, comment(5000003, OWNER, 'ACK: notes ' + ref.format(pr=pr), created=T2))
                self.both_modes(pr, [ID_A, ID_B])

    def test_r9_b4_a_canonical_local_reference_still_names_its_ask(self):
        refs = [f'{self.GH}/pull/{{pr}}?notification_referrer_id=NT_1#issuecomment-5000001',
                f'[alpha]({self.GH}/pull/{{pr}}#issuecomment-5000001)',
                f'<{self.GH}/pull/{{pr}}#issuecomment-5000001>',
                f'(see {self.GH}/pull/{{pr}}#issuecomment-5000001)']
        for k, ref in enumerate(refs):
            with self.subTest(ref=ref):
                pr = 820 + k
                self.two_asks(pr, comment(5000003, OWNER, 'ACK: alpha ' + ref.format(pr=pr), created=T2))
                self.both_modes(pr, [ID_B])

    # B5: a quote that ends in no paragraph has nothing to continue; an authored ACK after it is an answer
    def test_r9_b5_a_quote_that_holds_no_paragraph_does_not_swallow_the_next_line(self):
        bodies = ['>\nACK: comment 5000001', '> # Heading\nACK: comment 5000001', '> ---\nACK: comment 5000001',
                  '> ```\n> code\n> ```\nACK: comment 5000001']
        for k, body in enumerate(bodies):
            with self.subTest(body=body):
                pr = 830 + k
                self.two_asks(pr, comment(5000003, OWNER, body, created=T2))
                self.both_modes(pr, [ID_B])

    def test_r9_b5_a_true_lazy_continuation_is_still_quoted(self):
        pr = 835
        self.two_asks(pr, comment(5000003, OWNER, f'> hi there\nACK: comment {ID_A}', created=T2))
        self.both_modes(pr, [ID_A, ID_B])

    def test_r9_b5_a_cos_ask_heading_is_an_ask_and_a_publication_is_not(self):
        pr = 836
        self.open_list((pr, f'product/CARD-T{pr}'))
        self.pulls(pr, [])
        self.issues(pr, [comment(ID_A, OWNER, '## CoS ask\n\nPlease reconsider the retry bound.', created=T0),
                         comment(ID_B, OWNER, '## Adversary verdict, pass 3, head `c1c92dd5` (published for CoS ask G1)\n\nCLEAN', created=T0),
                         comment(5000003, OWNER, '## CARD r4: head abcdef12 (answers the CoS ask G3)\n\nfixed', created=T0)])
        code, out, err = self.watch()
        self.assertEqual(self.woken(out), [str(ID_A)], out + err)

    # B7: a wake mark is forgotten once its comment stops being an unhandled ask
    def test_r9_b7_an_ask_that_became_chatter_and_came_back_wakes_again(self):
        pr = 840
        self.open_list((pr, f'product/CARD-T{pr}'))
        self.pulls(pr, [])
        for k, (text, expect) in enumerate([('alpha', [ID_A]), ('Thanks', []), ('alpha', [ID_A])]):
            body = (ASK + f'\n\n{text}') if text == 'alpha' else text
            self.issues(pr, [comment(ID_A, OWNER, body, created=T0, updated=T2)], etag=f'"w{k}"')
            code, out, err = self.watch()
            self.assertEqual(self.woken(out), [str(i) for i in expect], f'pass {k + 1} ({text}): ' + out + err)

    def test_r9_b7_a_state_file_with_a_second_name_is_never_a_fixture_log(self):
        pr = 841
        self.open_list((pr, f'product/CARD-T{pr}'))
        self.issues(pr, [comment(ID_A, OWNER, ASK_A, created=T0)])
        self.pulls(pr, [])
        self.watch()
        log = self.fx / 'requests.log'
        log.unlink()
        os.link(self.state, log)
        before = self.state.read_bytes()
        code, out, err = self.watch('-AssertNoUnhandled', str(pr))
        self.assertEqual(self.state.read_bytes(), before, 'the fixture request log appended to the state file through its second name')
        self.assertEqual(code, 20, out + err)

    def test_r9_b7_a_cache_built_on_one_host_never_answers_for_another(self):
        pr = 842
        self.two_asks(pr)
        self.watch()
        self.issues(pr, None, status='304 Not Modified', etag='"e1"', raw_body='')
        code, out, err = self.watch('-AssertNoUnhandled', str(pr), extra_env={'GH_HOST': 'github.example.com'})
        self.assertEqual(code, 20, out + err)
        self.assertRegex(out, rf'(?m)^UNKNOWN pr={pr} reason=not-modified-without-cache endpoint=issues')
        code, out, err = self.watch('-AssertNoUnhandled', str(pr))
        self.assertEqual(code, 10, 'the same host keeps its cache: ' + out + err)

    # r11: a link on the state path whose target cannot be resolved (a junction loop) has no known physical place: the start is refused, never run on the unresolved spelling
    def test_r11_a_state_path_link_that_cannot_be_resolved_refuses_the_start(self):
        l1, l2 = self.tmp / 'loop1', self.tmp / 'loop2'
        for a, b in ((l1, l2), (l2, l1)):
            r = subprocess.run(['cmd', '/c', 'mklink', '/J', str(a), str(b)], capture_output=True, text=True)
            if r.returncode != 0:
                self.skipTest(f'cannot create a junction here: {r.stdout}{r.stderr}')
            self.addCleanup(os.rmdir, a)
        self.open_list((843, 'product/CARD-T843'))
        self.issues(843, [comment(ID_A, OWNER, ASK_A, created=T0)])
        self.pulls(843, [])
        cmd = [*PWSH, '-File', str(WATCHER), '-Repo', REPO, '-OwnerLogin', OWNER, '-FixtureDir', str(self.fx), '-StateFile', str(l1 / 'w.json')]
        r = subprocess.run(cmd, text=True, capture_output=True, timeout=300, cwd=str(self.tmp))
        self.assertEqual(r.returncode, 2, r.stdout + r.stderr)
        self.assertRegex(r.stdout, r'(?m)^ERROR state-path-link-unresolved ')

    # r11: the wake-mark forget is per comment: an ask that stays an ask keeps its mark (no second wake), one that turned into an answer loses it
    def test_r11_a_standing_ask_keeps_its_mark_while_a_retired_one_is_forgotten(self):
        pr = 844
        self.open_list((pr, f'product/CARD-T{pr}'))
        self.pulls(pr, [])
        self.issues(pr, [comment(ID_A, OWNER, ASK_A, created=T0), comment(ID_B, OWNER, ASK_B, created=T1)], etag='"m1"')
        code, out, err = self.watch()
        self.assertEqual(self.woken(out), [str(ID_A), str(ID_B)], out + err)
        self.issues(pr, [comment(ID_A, OWNER, ASK_A, created=T0), comment(ID_B, OWNER, 'ACK: retracted, no ask here', created=T1)], etag='"m2"')
        code, out, err = self.watch()
        self.assertEqual(self.woken(out), [], out + err)
        st = self.warm_state()['prs'][str(pr)]['emitted']
        self.assertIn(f'issue:{ID_A}', st)
        self.assertNotIn(f'issue:{ID_B}', st)

    # B6: the timing sweep (fake clock): a start stalled past the bound, a kill dispatch that throws and a root kill that is slow, each swept across the bound
    def test_r9_b6_cleanup_failures_never_delay_another_call_and_a_late_start_is_reaped(self):
        script = self.tmp / 'timeout-harness.ps1'
        script.write_text(TIMEOUT_HARNESS, encoding='ascii', newline='\n')
        r = subprocess.run([*PWSH, '-File', str(script), '-Watcher', str(WATCHER), '-Mode', 'r9'], text=True, capture_output=True, timeout=540, cwd=str(self.tmp))
        self.assertEqual(r.returncode, 0, r.stdout[-2000:] + r.stderr[-2000:])
        points = json.loads(r.stdout)
        self.assertEqual(len(points), 80)
        for p in points:
            tag = f"timeout={p['timeout']} start={p['start']} kill={p['kill']} throws={p['throws']} n={p['n']}"
            self.assertEqual(p['answered'], p['n'], tag)
            self.assertGreaterEqual(p['min'], p['timeout'], 'no call is cut off before its own bound: ' + tag)
            self.assertLessEqual(p['max'], p['timeout'] + 0.25, 'a failed or slow cleanup never holds the polling thread past a call bound: ' + tag)
            for e in p['errs']:
                self.assertTrue(e.startswith(f"TIMEOUT {p['timeout']:g}s"), f'{e} {tag}')
            if not p['throws']:
                self.assertEqual(p['unkilled'], 0, 'every process a call started is killed: ' + tag)
                if p['start'] <= 1.9 * p['timeout']:
                    self.assertEqual(p['pending'], 0, 'a start that returns within twice the bound has its process reaped before Invoke-Reqs returns: ' + tag)
        for t in (1, 2):
            for s in (0.0, 0.5, 1.5, 1.9, 5.0):
                for k in (0.0, 2.0):
                    for th in (False, True):
                        at = {p['n']: p['max'] for p in points if p['timeout'] == t and p['start'] == s * t and p['kill'] == k and p['throws'] == th}
                        self.assertLessEqual(at[8] - at[2], 0.15, f'timeout={t} start={s * t} kill={k} throws={th} {at}')


# r12 (B4 oracle, FIX-ROUND-CLASS-SWEEP-1 item 4): the watcher's own reference parser, lifted out of the script by its AST, run over generated inputs in ONE process.
URL_ORACLE_HARNESS = r'''
param([string]$Watcher, [string]$InFile, [string]$Repo)
$ErrorActionPreference = 'Stop'
$tok = $null; $perr = $null
$ast = [Management.Automation.Language.Parser]::ParseFile($Watcher, [ref]$tok, [ref]$perr)
foreach ($name in 'Get-DecodedToken', 'Test-ForeignToken', 'Remove-ForeignRefs', 'Get-NamedCommentIds', 'Set-RefHost') {
    $fn = $ast.Find({ param($a) $a -is [Management.Automation.Language.FunctionDefinitionAst] -and $a.Name -eq $name }, $true)
    if ($fn) { . ([scriptblock]::Create($fn.Extent.Text)) }
}
$hasHost = [bool](Get-Command Set-RefHost -ErrorAction SilentlyContinue)
foreach ($as in $ast.EndBlock.Statements) {
    if ($as -is [Management.Automation.Language.AssignmentStatementAst] -and $as.Left.Extent.Text -in '$script:CommentIdRx', '$script:ProseIdRx', '$script:ProseRefRx', '$script:CanonWebPath', '$script:CanonApiPath') { . ([scriptblock]::Create($as.Extent.Text)) }
}
$res = [Collections.Generic.List[object]]::new()
foreach ($c in (Get-Content -Raw -LiteralPath $InFile | ConvertFrom-Json)) {
    if ($hasHost) { Set-RefHost ([string]$c.host) }
    $res.Add(@(Get-NamedCommentIds ([string]$c.body) ([long]$c.pr)))
}
ConvertTo-Json -InputObject $res.ToArray() -Depth 4 -Compress
'''


def oracle_ref_cases(seed=1072, n=640):
    """Generated reply references with the EXACT answer computed from their parts (not from the watcher): a reference names its comment (typed i:/r:) only when it is a
    complete canonical address of a comment of this PR on the repository's own host; anything else is targeted and names nothing (c:0). Wrapping and trailing sentence
    punctuation never change the target."""
    rng = random.Random(seed)
    pr = 1072
    cases = []

    def part(good, bad):
        # each part is a good value three times in four, so a quarter of the cases or so are canonical and the rest break one or more parts
        return rng.choice(good) if rng.random() < 0.75 else rng.choice(bad)

    for _ in range(n):
        env = rng.choice(['github.com', 'github.example.test'])
        kind = rng.choice(['web-pull-ic', 'web-issues-ic', 'web-pull-disc', 'web-odd', 'api-issue', 'api-pull'])
        hosts = ['github.com', 'www.github.com', 'api.github.com', 'GitHub.com', 'github.example.test', 'example.com']
        if env == 'github.com':
            url_host = part(['github.com', 'www.github.com', 'GitHub.com'] if kind.startswith('web') else ['api.github.com', 'API.GitHub.com'], hosts)
        else:
            url_host = part(['github.example.test'], hosts)
        scheme = part(['https://', 'http://', '//', ''], ['ftp://', 'https:/', 'mailto:'])
        repo = part([REPO, REPO.lower()], ['other-owner/MLV-App', REPO.split('/')[0] + '/other'])
        num = part([pr], [pr + 1, 72])
        cid = rng.choice([5000001, 5000002, 123456789])
        junk = part([''], ['/notes', 'abc', '-x', '_1'] + (['#frag', '/', '?x=1'] if kind.startswith('web') else []))
        trail = rng.choice(['', '', '.', ',', ')', ';'])
        wrap = rng.choice(['plain', 'md', 'angle', 'paren'])
        h = url_host.lower()
        if kind == 'web-odd':
            odd = rng.choice(['#notes/comments/{}', '#issues/comments/{}', '#pulls/comments/{}', '#comment={}', '#comment:{}', '?comment={}', '?x=1#comment={}', '#comment%20{}'])
            path = f'/{repo}/pull/{num}' + odd.format(cid) + junk
        elif kind.startswith('web'):
            page = 'issues' if kind == 'web-issues-ic' else 'pull'
            frag = f'discussion_r{cid}' if kind == 'web-pull-disc' else f'issuecomment-{cid}'
            path = f'/{repo}/{page}/{num}#{frag}{junk}'
        else:
            prefix = '/api/v3' if h == 'github.example.test' else ''
            path = f'{prefix}/repos/{repo}/{"issues" if kind == "api-issue" else "pulls"}/comments/{cid}{junk}'
        url = f'{scheme}{url_host}{path}'
        ref = {'plain': url, 'md': f'[alpha]({url})', 'angle': f'<{url}>', 'paren': f'(see {url})'}[wrap] + trail
        if env == 'github.com':
            local = (h in ('github.com', 'www.github.com')) if kind.startswith('web') else (h == 'api.github.com')
        else:
            local = h == 'github.example.test'
        ok = (kind != 'web-odd' and scheme in ('https://', 'http://', '//', '') and local and repo.lower() == REPO.lower()
              and (num == pr or not kind.startswith('web')) and junk == '')
        want = [(('r' if kind in ('web-pull-disc', 'api-pull') else 'i') + f':{cid}')] if ok else ['c:0']
        cases.append({'body': f'ACK: alpha {ref}', 'pr': pr, 'host': env, 'want': want})
    return cases


class TestAdversaryR12(WatchCase):
    """Adversary pass 12 on 8747d4ce (introduced blockers A1-A4, A7-A9; A5, A6 and A10 are majors the hub ruling leaves OPEN). One class per finding: A1 an answer's
    edit is seen whatever part of its text changed; A2 edit evidence survives history conversion; A3 only a complete canonical address names a comment, whatever wraps it;
    A4 only the repository's own host is local; A7 a census heading after a publication header is an ask; A8 lost history stays lost for the replies it could have
    held a rival for; A9 a missing or mistyped history field is lost history, never a cold start."""
    woken = TestReplyTargeting.woken
    unhandled = TestReplyTargeting.unhandled
    two_asks = TestReplyTargeting.two_asks
    both_modes = TestReplyTargeting.both_modes
    GH = 'https://github.com/' + REPO

    def warm_state(self):
        return json.loads(self.state.read_text(encoding='utf-8'))

    def write_state(self, st):
        self.state.write_text(json.dumps(st), encoding='utf-8')

    def test_r12_a1_an_answer_edited_inside_its_stamp_second_never_closes_by_the_bare_rule(self):
        pr = 850
        self.open_list((pr, f'product/CARD-T{pr}'))
        self.pulls(pr, [])
        self.issues(pr, [comment(ID_A, OWNER, ASK_A, created=T0), comment(5000003, OWNER, 'ACK: investigating', created=T2)], etag='"e1"')
        self.watch()
        self.issues(pr, [comment(ID_A, OWNER, ASK_A, created=T0), comment(5000003, OWNER, 'ACK: ready', created=T2)], etag='"e2"')
        code, out, err = self.watch('-AssertNoUnhandled', str(pr))
        self.assertEqual(self.unhandled(out), [str(ID_A)], out + err)

    def test_r12_a2_edit_evidence_survives_a_close_and_reopen(self):
        pr = 851
        self.open_list((pr, f'product/CARD-T{pr}'))
        self.pulls(pr, [])
        self.issues(pr, [comment(ID_A, OWNER, ASK_A, created=T0), comment(5000003, OWNER, 'ACK: comment 7777777', created=T2)], etag='"e1"')
        self.watch()
        self.issues(pr, [comment(ID_A, OWNER, ASK_A, created=T0), comment(5000003, OWNER, 'ACK: on it', created=T2)], etag='"e2"')
        self.watch()
        self.open_list(etag='"L2"')
        self.watch()
        self.open_list((pr, f'product/CARD-T{pr}'), etag='"L3"')
        self.issues(pr, [comment(ID_A, OWNER, ASK_A, created=T0), comment(5000003, OWNER, 'ACK: on it', created=T2)], etag='"e3"')
        code, out, err = self.watch('-AssertNoUnhandled', str(pr))
        self.assertEqual(self.unhandled(out), [str(ID_A)], out + err)

    def test_r12_a3_trailing_text_after_the_id_names_nothing_and_a_wrapped_api_link_names_its_ask(self):
        for k, (ref, expect) in enumerate([(f'{self.GH}/pull/{{pr}}#issuecomment-5000001/notes', [ID_A, ID_B]),
                                           (f'[alpha](https://api.github.com/repos/{REPO}/issues/comments/5000001)', [ID_B])]):
            with self.subTest(ref=ref):
                pr = 852 + k
                self.two_asks(pr, comment(5000003, OWNER, 'ACK: ' + ref.format(pr=pr), created=T2))
                self.both_modes(pr, expect)

    def test_r12_a4_only_the_repository_host_is_local(self):
        env = {'GH_HOST': 'github.example.test'}
        for k, (base, expect) in enumerate([('https://github.example.test/', [ID_B]), ('https://github.com/', [ID_A, ID_B])]):
            with self.subTest(base=base):
                pr = 854 + k
                self.two_asks(pr, comment(5000003, OWNER, f'ACK: {base}{REPO}/pull/{pr}#issuecomment-5000001', created=T2))
                code, out, err = self.watch('-AssertNoUnhandled', str(pr), extra_env=env)
                self.assertEqual(self.unhandled(out), [str(i) for i in expect], out + err)
                self.assertEqual(code, 10, out + err)

    def test_r12_a7_a_census_heading_after_a_publication_header_is_an_ask(self):
        pr = 856
        self.open_list((pr, f'product/CARD-T{pr}'))
        self.pulls(pr, [])
        self.issues(pr, [comment(ID_A, OWNER, '## CARD r4: head abcdef12\n\n## CoS ask\n\nPlease reconsider the retry bound.', created=T0)])
        code, out, err = self.watch()
        self.assertEqual(self.woken(out), [str(ID_A)], out + err)

    def test_r12_a8_a_rebuilt_entry_never_lets_an_older_reply_close_by_the_bare_rule(self):
        pr = 857
        self.two_asks(pr, comment(5000003, OWNER, 'ACK: on it', created=T2))
        self.watch()
        st = self.warm_state()
        for r in st['prs'][str(pr)]['issues']['rows']:
            if r['id'] == str(ID_B):
                r['id'] = None
        self.write_state(st)
        self.issues(pr, [comment(ID_A, OWNER, ASK_A, created=T0), comment(5000003, OWNER, 'ACK: on it', created=T2)], etag='"e2"')
        code, out, err = self.watch()
        self.assertRegex(out, rf'(?m)^UNKNOWN pr={pr} reason=history-unreadable endpoint=issues', out + err)
        self.issues(pr, None, status='304 Not Modified', etag='"e2"', raw_body='')
        code, out, err = self.watch('-AssertNoUnhandled', str(pr))
        self.assertNotEqual(code, 0, out + err)

    def test_r12_a9_a_missing_or_mistyped_history_field_is_lost_history(self):
        pr = 858
        self.two_asks(pr, comment(5000003, OWNER, 'ACK: on it', created=T2))
        self.watch()
        st = self.warm_state()
        del st['prs'][str(pr)]['issues']
        self.write_state(st)
        self.issues(pr, [comment(ID_A, OWNER, ASK_A, created=T0), comment(5000003, OWNER, 'ACK: on it', created=T2)], etag='"e2"')
        code, out, err = self.watch('-AssertNoUnhandled', str(pr))
        self.assertEqual(code, 20, 'a missing endpoint key: ' + out + err)
        pr = 859
        self.two_asks(pr)
        self.watch()
        st = self.warm_state()
        st['prs'][str(pr)]['issues'] = {'etag': '"e1"', 'multipage': False, 'rows': [], 'lost': 'true'}
        self.write_state(st)
        self.issues(pr, None, status='304 Not Modified', etag='"e1"', raw_body='')
        code, out, err = self.watch('-AssertNoUnhandled', str(pr))
        self.assertEqual(code, 20, 'a string lost flag: ' + out + err)

    def test_r12_b4_oracle_generated_references_match_the_exact_target(self):
        cases = oracle_ref_cases()
        inp = self.tmp / 'refs.json'
        inp.write_text(json.dumps([{k: c[k] for k in ('body', 'pr', 'host')} for c in cases]), encoding='utf-8')
        script = self.tmp / 'url-oracle.ps1'
        script.write_text(URL_ORACLE_HARNESS, encoding='ascii', newline='\n')
        r = subprocess.run([*PWSH, '-File', str(script), '-Watcher', str(WATCHER), '-InFile', str(inp), '-Repo', REPO],
                           text=True, capture_output=True, timeout=540, cwd=str(self.tmp))
        self.assertEqual(r.returncode, 0, r.stdout[-2000:] + r.stderr[-2000:])
        got = json.loads(r.stdout)
        self.assertEqual(len(got), len(cases))
        valid = sum(1 for c in cases if c['want'] != ['c:0'])
        self.assertGreater(valid, 40, 'the generator must reach enough canonical references to test both answers')
        bad = [(c['host'], c['body'], c['want'], g) for c, g in zip(cases, got) if (g if isinstance(g, list) else [g]) != c['want']]
        self.assertEqual(bad[:12], [], f'{len(bad)} of {len(cases)} generated references disagree with the oracle')


# The oracle is what CommonMark RENDERS (ConvertFrom-Markdown): is the authored-looking last line inside a <blockquote>? Every 1-3 line quote prefix built from the atoms is tried.
QUOTE_ORACLE_HARNESS = r'''
param([string]$Watcher)
$ErrorActionPreference = 'Stop'
$tok = $null; $perr = $null
$ast = [Management.Automation.Language.Parser]::ParseFile($Watcher, [ref]$tok, [ref]$perr)
foreach ($a in $ast.FindAll({ param($n) $n -is [Management.Automation.Language.AssignmentStatementAst] -and $n.Left.Extent.Text -like '$script:Quote*' }, $true)) { . ([scriptblock]::Create($a.Extent.Text)) }
foreach ($fn in $ast.FindAll({ param($n) $n -is [Management.Automation.Language.FunctionDefinitionAst] -and $n.Name -in 'Get-QuoteFlags', 'Get-QuoteSpans' }, $true)) { . ([scriptblock]::Create($fn.Extent.Text)) }
$atoms = @('a', '> a', '', '# h', '```', '~~~', '````', '<!-- c -->', '<!--', 'c -->', '<div>', '<span>', '<pre>', '</pre>', '<?p', '?>', '<![CDATA[', ']]>', '    code', '===', '---', '- item', '-', '1. one', '2. two', '[a]: http://x.example')
$prefixes = [Collections.Generic.List[object]]::new()
foreach ($a in $atoms) { $prefixes.Add(@($a)); foreach ($b in $atoms) { $prefixes.Add(@($a, $b)); foreach ($c in $atoms) { $prefixes.Add(@($a, $b, $c)) } } }
$bad = [Collections.Generic.List[string]]::new(); $quoted = 0
foreach ($p in $prefixes) {
    $lines = [string[]](@($p | ForEach-Object { "> $_" }) + 'ZZACK tail')
    $html = (ConvertFrom-Markdown -InputObject ($lines -join "`n")).Html
    $before = $html.Substring(0, $html.IndexOf('ZZACK'))
    $want = ([regex]::Matches($before, '<blockquote').Count -gt [regex]::Matches($before, '</blockquote>').Count)
    $got = [bool](Get-QuoteFlags $lines)[$lines.Count - 1]
    if ($want) { $quoted++ }
    if ($got -ne $want) { $bad.Add("want=$want " + ($lines -join '\n')) }
}
"POINTS $($prefixes.Count) QUOTED $quoted BAD $($bad.Count)"
$bad | Select-Object -First 15
'''

# The REAL Wait-GhOrphans on a fake clock: every budget, scan cost, sleep overshoot and moment at which the cut-off start returns, in 1 ms steps around the bound.
DRAIN_HARNESS = r'''
param([string]$Watcher)
$ErrorActionPreference = 'Stop'
$tok = $null; $perr = $null
$ast = [Management.Automation.Language.Parser]::ParseFile($Watcher, [ref]$tok, [ref]$perr)
$fn = $ast.Find({ param($n) $n -is [Management.Automation.Language.FunctionDefinitionAst] -and $n.Name -eq 'Wait-GhOrphans' }, $true)
. ([scriptblock]::Create($fn.Extent.Text))
function New-CallClock {
    $sw = [pscustomobject]@{ started = $script:ms }
    Add-Member -InputObject $sw -MemberType ScriptProperty -Name Elapsed -Value { [timespan]::FromMilliseconds($script:ms - $this.started) }
    return $sw
}
function Stop-GhOrphans {
    if ($script:orphans.Count -eq 0) { return }
    $script:lastScan = $script:ms
    if ($script:ms -ge $script:readyAt) { $script:orphans.Clear() }
    $script:ms += $script:scanCost
}
function Start-Sleep { param([int]$Milliseconds = 0)
    if ($Milliseconds -lt 1 -or $Milliseconds -gt $script:budgetMs - $script:ms) { $script:overSleeps++ }
    $script:ms += $Milliseconds + $script:overshoot }
$bad = [Collections.Generic.List[string]]::new(); $points = 0
$script:killRetries = [Collections.Generic.List[object]]::new()
foreach ($GhTimeoutSec in 1, 2) {
    # fractional costs put the clock between two whole milliseconds, on both sides of the bound (r16, pass 13 A7)
    foreach ($cost in 0, 0.25, 0.75, 1, 7) {
        foreach ($over in 0, 6) {
            $script:budgetMs = $GhTimeoutSec * 1000
            foreach ($ready in @(0, 1, 500) + @(($script:budgetMs - 40)..($script:budgetMs + 40)) + @(10000000)) {
                $points++
                $script:ms = 0.0; $script:scanCost = $cost; $script:overshoot = $over; $script:readyAt = $ready; $script:overSleeps = 0; $script:lastScan = -1.0
                $script:orphans = [Collections.Generic.List[object]]::new(); $script:orphans.Add(1)
                Wait-GhOrphans
                $why = ''
                if ($script:overSleeps) { $why += " sleep-past-budget=$($script:overSleeps)" }
                # no scan starts later than the budget plus the one sleep's own overshoot; the drain ends no later than that scan
                if ($script:lastScan -gt $script:budgetMs + $over) { $why += " scan-at=$($script:lastScan)" }
                if ($script:ms -gt $script:budgetMs + $over + $cost) { $why += " ended-at=$($script:ms)" }
                # a start that returns in time (a whole scan and sleep before the bound) is always reaped
                if ($ready -le $script:budgetMs - 16 - $over - $cost -and $script:orphans.Count -gt 0) { $why += ' not-reaped' }
                if ($why) { $bad.Add("budget=$($script:budgetMs) cost=$cost over=$over ready=$ready$why") }
            }
        }
    }
}
"POINTS $points BAD $($bad.Count)"
$bad | Select-Object -First 10
'''


class TestAdversaryR13(WatchCase):
    """Fable key on 38e0c7c0: whole-file state damage is lost history like a damaged entry (blocker), a quote line without paragraph text takes no lazy line (A6), and the
    orphan drain stays inside its budget (A10)."""
    woken = TestReplyTargeting.woken
    unhandled = TestReplyTargeting.unhandled
    two_asks = TestReplyTargeting.two_asks
    both_modes = TestReplyTargeting.both_modes
    DAMAGE = ['{not json', '{"schema":"other","prs":{}}', '[]', '']

    def dated(self, name, body, date='Sat, 12 Dec 2026 00:00:00 GMT', etag='"d1"'):
        self.put(name, f'HTTP/2.0 200 OK\r\nEtag: {etag}\r\nDate: {date}\r\n\r\n' + json.dumps(body))

    def warm_then_delete_b(self, pr):
        ack = comment(5000003, OWNER, 'ACK: on it', created=T2)
        self.two_asks(pr, ack)
        self.watch()
        self.issues(pr, [comment(ID_A, OWNER, ASK_A, created=T0), ack], etag='"e2"')

    def test_r13_whole_file_state_damage_never_lets_an_old_bare_ack_close(self):
        for k, damage in enumerate(self.DAMAGE):
            with self.subTest(damage=damage):
                pr = 860 + k
                self.warm_then_delete_b(pr)
                self.state.write_text(damage, encoding='utf-8')
                code, out, err = self.watch()
                self.assertEqual(code, 20, out + err)
                self.assertRegex(out, r'(?m)^UNKNOWN pr=- reason=state-unreadable')
                code, out, err = self.watch('-AssertNoUnhandled', str(pr))
                self.assertEqual(self.unhandled(out), [str(ID_A)], out + err)
                self.assertEqual(code, 10, out + err)

    def test_r13_damage_seen_by_a_run_whose_pr_list_failed_is_still_remembered(self):
        pr = 865
        self.warm_then_delete_b(pr)
        self.state.write_text('{not json', encoding='utf-8')
        self.put('open-prs', 'FAIL')
        code, out, err = self.watch()
        self.assertEqual(code, 20, out + err)
        self.open_list((pr, f'product/CARD-T{pr}'))
        self.watch()
        code, out, err = self.watch('-AssertNoUnhandled', str(pr))
        self.assertEqual(self.unhandled(out), [str(ID_A)], out + err)

    def test_r13_a_reply_posted_after_the_damage_still_closes_by_the_bare_rule(self):
        pr = 866
        self.state.parent.mkdir(parents=True, exist_ok=True)
        self.state.write_text('{not json', encoding='utf-8')
        self.dated('open-prs', [{'number': pr, 'head': {'ref': f'product/CARD-T{pr}'}}])
        self.issues(pr, [comment(ID_A, OWNER, ASK_A, created=T0), comment(5000003, OWNER, 'ACK: on it', created=T2)])
        self.pulls(pr, [])
        self.watch()
        code, out, err = self.watch('-AssertNoUnhandled', str(pr))
        self.assertEqual(self.unhandled(out), [], out + err)
        self.assertEqual(code, 0, out + err)

    def test_r13_a6_a_quote_without_paragraph_text_takes_no_lazy_line(self):
        ref = f'ACK: comment {ID_A}'
        for k, quote in enumerate(['> <!-- note -->', '> ```\n> sample', '> <div>\n> text', '> text\n> ===', '>     code']):
            with self.subTest(quote=quote):
                pr = 870 + k
                self.two_asks(pr, comment(5000003, OWNER, f'{quote}\n{ref}', created=T2))
                self.both_modes(pr, [ID_B])

    def test_r13_a6_oracle_quote_flags_match_the_rendered_blockquote(self):
        script = self.tmp / 'quote-oracle.ps1'
        script.write_text(QUOTE_ORACLE_HARNESS, encoding='ascii', newline='\n')
        r = subprocess.run([*PWSH, '-File', str(script), '-Watcher', str(WATCHER)], text=True, capture_output=True, timeout=540, cwd=str(self.tmp))
        self.assertEqual(r.returncode, 0, r.stdout[-2000:] + r.stderr[-2000:])
        m = re.search(r'POINTS (\d+) QUOTED (\d+) BAD (\d+)', r.stdout)
        self.assertIsNotNone(m, r.stdout + r.stderr)
        self.assertGreater(int(m.group(1)), 10000)
        self.assertGreater(int(m.group(2)), 1000, 'the atoms must also build quotes that DO take the lazy line')
        self.assertEqual(int(m.group(3)), 0, r.stdout)

    def test_r13_a_body_the_parser_refuses_is_an_ask(self):
        pr = 876
        self.open_list((pr, f'product/CARD-T{pr}'))
        self.pulls(pr, [])
        self.issues(pr, [comment(ID_A, OWNER, '>' * 200 + ' deep', created=T0)])
        code, out, err = self.watch()
        self.assertEqual(self.woken(out), [str(ID_A)], out + err)

    def test_r13_a10_the_orphan_drain_never_sleeps_or_scans_past_its_budget(self):
        script = self.tmp / 'drain-sweep.ps1'
        script.write_text(DRAIN_HARNESS, encoding='ascii', newline='\n')
        r = subprocess.run([*PWSH, '-File', str(script), '-Watcher', str(WATCHER)], text=True, capture_output=True, timeout=300, cwd=str(self.tmp))
        self.assertEqual(r.returncode, 0, r.stdout[-2000:] + r.stderr[-2000:])
        m = re.search(r'POINTS (\d+) BAD (\d+)', r.stdout)
        self.assertIsNotNone(m, r.stdout + r.stderr)
        self.assertGreater(int(m.group(1)), 900)
        self.assertEqual(int(m.group(2)), 0, r.stdout)


# Same oracle for quotes that do not start their line: every token line (ZZ...) is quoted exactly when the renderer has a <blockquote> open where it prints the token.
NESTED_QUOTE_ORACLE_HARNESS = r'''
param([string]$Watcher)
$ErrorActionPreference = 'Stop'
$tok = $null; $perr = $null
$ast = [Management.Automation.Language.Parser]::ParseFile($Watcher, [ref]$tok, [ref]$perr)
foreach ($fn in $ast.FindAll({ param($n) $n -is [Management.Automation.Language.FunctionDefinitionAst] -and $n.Name -in 'Get-QuoteFlags', 'Get-QuoteSpans' }, $true)) { . ([scriptblock]::Create($fn.Extent.Text)) }
$before = @(@(), @('a'), @('a', ''), @('- item'), @('- item', ''), @('> q', ''), @('```', 'x', '```'), @('# h'))
$heads = @('', '- ', '* ', '+ ', '1. ', '12) ', "-`t", '- - ', '1. - ', '  - ', '   * ', '- a ', '-', '- `', '- \', '# ', '1.5 ', 'a -')
$quotes = @('> ', '>', '>> ', '> > ')
$after = @(@(), @('ZZTWO lazy'), @('', 'ZZTWO apart'))
$bad = [Collections.Generic.List[string]]::new(); $points = 0; $quoted = 0; $nested = 0
foreach ($b in $before) { foreach ($h in $heads) { foreach ($q in $quotes) { foreach ($t in $after) {
    $lines = [string[]](@($b) + "$h${q}ZZONE" + @($t))
    $html = (ConvertFrom-Markdown -InputObject ($lines -join "`n")).Html
    $flags = Get-QuoteFlags $lines
    for ($i = 0; $i -lt $lines.Count; $i++) {
        $m = [regex]::Match($lines[$i], 'ZZ(ONE|TWO)')
        if (-not $m.Success) { continue }
        $at = $html.IndexOf($m.Value)
        if ($at -lt 0) { continue }
        $pre = $html.Substring(0, $at)
        $want = ([regex]::Matches($pre, '<blockquote').Count -gt [regex]::Matches($pre, '</blockquote>').Count)
        $points++
        if ($want) { $quoted++; if (-not $lines[$i].TrimStart().StartsWith('>') -and $m.Value -eq 'ZZONE') { $nested++ } }
        if ([bool]$flags[$i] -ne $want) { $bad.Add("want=$want line=$i " + ($lines -join '\n')) }
    }
} } } }
"POINTS $points QUOTED $quoted NESTED $nested BAD $($bad.Count)"
$bad | Select-Object -First 15
'''


class TestAdversaryR15(WatchCase):
    """Adversary pass on b14656933 (A1): a quote nested in a list item ("- > ...") is a quote, so a comment link or a line inside it is not authored text."""
    woken = TestReplyTargeting.woken
    unhandled = TestReplyTargeting.unhandled
    two_asks = TestReplyTargeting.two_asks
    both_modes = TestReplyTargeting.both_modes

    def test_r15_a1_a_link_quoted_inside_a_list_item_names_no_ask(self):
        for k, head in enumerate(['- ', '* ', '1. ', '- - ']):
            with self.subTest(head=head):
                pr = 880 + k
                link = f'https://github.com/{REPO}/pull/{pr}#issuecomment-{ID_A}'
                self.open_list((pr, f'product/CARD-T{pr}'))
                self.pulls(pr, [])
                self.issues(pr, [comment(ID_A, OWNER, ASK_A, created=T0),
                                 comment(5000003, OWNER, f'ACK: see the quoted context.\n\n{head}> {link}', created=T2)])
                self.both_modes(pr, [ID_A])

    def test_r15_a1_a_line_quoted_inside_a_list_item_names_its_ask(self):
        pr = 885
        line = ASK_B.split('\n\n')[1]
        self.two_asks(pr, comment(5000003, OWNER, f'ACK: fixing this one.\n\n- > {line}', created=T2))
        self.both_modes(pr, [ID_A])

    def test_r15_a1_oracle_nested_quote_flags_match_the_rendered_blockquote(self):
        script = self.tmp / 'nested-quote-oracle.ps1'
        script.write_text(NESTED_QUOTE_ORACLE_HARNESS, encoding='ascii', newline='\n')
        r = subprocess.run([*PWSH, '-File', str(script), '-Watcher', str(WATCHER)], text=True, capture_output=True, timeout=540, cwd=str(self.tmp))
        self.assertEqual(r.returncode, 0, r.stdout[-2000:] + r.stderr[-2000:])
        m = re.search(r'POINTS (\d+) QUOTED (\d+) NESTED (\d+) BAD (\d+)', r.stdout)
        self.assertIsNotNone(m, r.stdout + r.stderr)
        self.assertGreater(int(m.group(1)), 2000)
        self.assertGreater(int(m.group(3)), 200, 'the generator must build quotes that do not start their line')
        self.assertEqual(int(m.group(4)), 0, r.stdout)


def quote_cases(seed=1072, n=260):
    """Generated comment sets with an exact oracle: which asks stay open when a reply quotes lines that asks, chatter, review chatter, earlier replies or nobody carry?"""
    rng = random.Random(seed)
    lines = [f'Generated evidence line {w} about the nightly build.' for w in ('one', 'two', 'three', 'four')]
    short = ['Looks fine now.', 'Rebased today.']
    pick = lambda: [l for l in lines if rng.random() < 0.35]
    cases = []
    for k in range(n):
        pr = 2000 + k
        text = lambda head, own: '\n\n'.join([head, *own])
        asks = {ID_A: pick()}
        issues = [comment(ID_A, OWNER, text(ASK_A, asks[ID_A]), created=T0)]
        pulls, others = [], []
        if rng.random() < 0.4:
            asks[ID_B] = pick()
            (issues if rng.random() < 0.5 else pulls).append(comment(ID_B, OWNER, text(ASK_B, asks[ID_B]), created=T1))
        for cid, kind in ((5000005, 'issue'), (5000006, 'review'), (5000007, 'answer')):
            if rng.random() < 0.3:
                own = pick()
                others.append(own)
                # the earlier answer names a comment that is no ask, so it closes nothing itself
                head = 'ACK: comment 7777777' if kind == 'answer' else 'Status note.'
                (pulls if kind == 'review' else issues).append(comment(cid, OWNER, text(head, own + short[:1]), created=T1))
        quoted = rng.sample(lines + short, rng.choice([0, 1, 1, 1, 2]))
        issues.append(comment(5000009, OWNER, '\n\n'.join(['ACK: noted.', *(f'> {q}' for q in quoted)]), created=T3))
        closed = set()
        if not quoted:
            closed = set(asks) if len(asks) == 1 else set()
        for q in quoted:
            carriers = [a for a, own in asks.items() if q in own]
            if q in lines and len(carriers) == 1 and not any(q in own for own in others):
                closed.add(carriers[0])
        cases.append({'pr': pr, 'issues': issues, 'pulls': pulls, 'quoted': quoted, 'open': sorted(str(a) for a in asks if a not in closed)})
    return cases


# A stand-in for gh, run as `python api -i ... <endpoint>` (cwd = the test's temp dir): it answers from files, and before one named answer it does what a watcher's save does.
FAKE_GH_API = r'''
import os, pathlib, sys
fx = pathlib.Path(os.environ['FAKE_FX'])
url = sys.argv[-1]
name = 'open-prs' if '/pulls?' in url else 'issues' if '/issues/' in url else 'pulls'
if name == os.environ['FAKE_WRITE_AT']:
    state, new = pathlib.Path(os.environ['FAKE_STATE']), pathlib.Path(os.environ['FAKE_NEW'])
    if new.exists():
        state.parent.mkdir(parents=True, exist_ok=True)
        os.replace(new, state)
    else:
        state.unlink()
if name == os.environ.get('FAKE_RESTORE_AT'):
    pathlib.Path(os.environ['FAKE_STATE']).write_bytes(pathlib.Path(os.environ['FAKE_OLD']).read_bytes())
sys.stdout.buffer.write((fx / f'{name}.resp.txt').read_bytes())
'''


# Every token line starts with a quote mark somewhere; the watcher may hash it as quoted exactly when the renderer has a <blockquote> open around it, and then without any mark.
LINE_HASH_ORACLE_HARNESS = r'''
param([string]$Watcher)
$ErrorActionPreference = 'Stop'
$tok = $null; $perr = $null
$ast = [Management.Automation.Language.Parser]::ParseFile($Watcher, [ref]$tok, [ref]$perr)
foreach ($a in $ast.FindAll({ param($n) $n -is [Management.Automation.Language.AssignmentStatementAst] -and $n.Left.Extent.Text -in '$script:QuoteMarkRx', '$script:LineCap' }, $true)) { . ([scriptblock]::Create($a.Extent.Text)) }
foreach ($fn in $ast.FindAll({ param($n) $n -is [Management.Automation.Language.FunctionDefinitionAst] -and $n.Name -in 'Get-QuoteFlags', 'Get-QuoteSpans', 'Get-BlockquoteFlags', 'Get-LineHashes' }, $true)) { . ([scriptblock]::Create($fn.Extent.Text)) }
$token = 'ZZONE generated token line'
$want1 = (Get-LineHashes "> $token" $true).h[0]
$before = @(@(), @('a'), @('a', ''), @('```'), @('~~~'), @('```', 'x', '```'), @('<!--'), @('<div>'), @('- item'), @('- item', ''), @('- ```'), @('> ```'), @('> q'), @('> q', ''), @('# h'), @('    code'))
$heads = @('', ' ', '  ', '    ', "`t", '- ', '1. ', '- - ', '> - ', '> 1. - ')
$quotes = @('> ', '>', '>> ', '> > ')
$after = @(@(), @('```'), @('', 'tail'))
$bad = [Collections.Generic.List[string]]::new(); $points = 0; $quoted = 0; $code = 0
foreach ($b in $before) { foreach ($h in $heads) { foreach ($q in $quotes) { foreach ($t in $after) {
    $lines = [string[]](@($b) + "$h$q$token" + @($t))
    $html = (ConvertFrom-Markdown -InputObject ($lines -join "`n")).Html
    $at = $html.IndexOf('ZZONE'); if ($at -lt 0) { continue }
    $pre = $html.Substring(0, $at)
    $want = ([regex]::Matches($pre, '<blockquote').Count -gt [regex]::Matches($pre, '</blockquote>').Count)
    # inside a fence or an indented block of the quote, a further mark is text of the code: the line is quoted, but its words are not the bare token
    if ($want -and $pre.TrimEnd() -match '&gt;$') { continue }
    $points++; if ($want) { $quoted++ } else { $code++ }
    $got = @((Get-LineHashes ($lines -join "`n") $true).h) -contains $want1
    if ($got -ne $want) { $bad.Add("want=$want " + ($lines -join '\n')) }
} } } }
"POINTS $points QUOTED $quoted CODE $code BAD $($bad.Count)"
$bad | Select-Object -First 15
'''


class TestAdversaryR16(WatchCase):
    """Adversary pass on b14656933 (A2, A4, A7, A8): a quote of a line that is not the ask's alone closes nothing; an assert whose state was replaced while it read is no
    clean result; the drain keeps its budget at fractions of a millisecond; a failed save leaves at most one temporary file. The p14 rows are the pass on 8e923dd5."""
    woken = TestReplyTargeting.woken
    unhandled = TestReplyTargeting.unhandled
    both_modes = TestReplyTargeting.both_modes
    LINE = 'The dashboard review is completed.'

    def one_ask(self, pr, reply, chatter=(), review=(), ask=ASK_A, **kw):
        self.open_list((pr, f'product/CARD-T{pr}'))
        self.pulls(pr, list(review), etag='"p1"')
        self.issues(pr, [comment(ID_A, OWNER, ask, created=T0), *chatter, comment(5000009, OWNER, reply, created=T3)], **kw)

    # A2: only a quoted line that the ask ALONE carries names it; any other quote was pointed at something else, so it never closes the ask by the bare rule either
    def test_r16_a2_a_quote_of_a_line_that_is_not_the_asks_alone_closes_nothing(self):
        line, both = self.LINE, f'{ASK_A}\n{self.LINE}'
        quote = f'ACK: completed.\n\n> {line}'
        chat = comment(5000003, OWNER, line, created=T1)
        cases = {
            'chatter': dict(reply=quote, chatter=[chat]),
            'chatter-and-ask': dict(reply=quote, chatter=[chat], ask=both),
            'review-chatter': dict(reply=quote, review=[chat]),
            'review-chatter-and-ask': dict(reply=quote, review=[chat], ask=both),
            'earlier-answer-and-ask': dict(reply=quote, chatter=[comment(5000003, OWNER, f'ACK: comment 7777777\n\n{line}', created=T1)], ask=both),
            'long-chatter-and-ask': dict(reply=quote, chatter=[comment(5000003, OWNER, '\n'.join(f'Filler line number {i:04d} of the log' for i in range(401)) + f'\n{line}', created=T1)], ask=both),
            'another-account': dict(reply=quote, chatter=[comment(5000003, 'someone-else', line, created=T1)]),
            'nobody': dict(reply=quote),
            'short-chatter': dict(reply='ACK: completed.\n\n> Looks fine now.', chatter=[comment(5000003, OWNER, 'Looks fine now.', created=T1)]),
        }
        for k, (name, kw) in enumerate(cases.items()):
            with self.subTest(name=name):
                self.one_ask(901 + k, **kw)
                self.both_modes(901 + k, [ID_A])

    def test_r16_a2_the_asks_own_line_and_a_bare_ack_still_close_beside_chatter(self):
        chat = comment(5000003, OWNER, self.LINE, created=T1)
        own = ASK_A.split('\n\n')[1]
        for k, reply in enumerate([f'ACK: completed.\n\n> {own}', 'ACK: completed.', f'ACK: completed.\n\n> {own}\n> {self.LINE}']):
            with self.subTest(reply=reply):
                self.one_ask(911 + k, reply, chatter=[chat])
                self.both_modes(911 + k, [])

    def test_r16_a2_the_lines_of_chatter_survive_the_state_cache_on_a_304(self):
        pr = 915
        chat = comment(5000003, OWNER, self.LINE, created=T1)
        self.one_ask(pr, 'ACK: comment 7777777', review=[chat], ask=f'{ASK_A}\n{self.LINE}')
        self.watch()
        self.one_ask(pr, f'ACK: completed.\n\n> {self.LINE}', ask=f'{ASK_A}\n{self.LINE}', etag='"e2"')
        self.pulls(pr, None, status='304 Not Modified', etag='"p1"')
        code, out, err = self.watch('-AssertNoUnhandled', str(pr))
        self.assertEqual(self.unhandled(out), [str(ID_A)], out + err)
        self.assertEqual(code, 10, out + err)

    def test_r16_a2_generated_quotes_match_the_oracle(self):
        cases = quote_cases()
        self.open_list(*((c['pr'], f"product/CARD-T{c['pr']}") for c in cases))
        for c in cases:
            self.issues(c['pr'], c['issues'])
            self.pulls(c['pr'], c['pulls'])
        code, out, err = self.watch(timeout=540)
        self.assertRegex(out, r'(?m)^WATCH_DONE new=\d+ unknown=0 ', out[-1500:] + err)
        got = {}
        for pr, cid in re.findall(r'(?m)^NEWASK pr=(\d+) .*?comment=(\d+)', out):
            got.setdefault(int(pr), []).append(cid)
        self.assertGreater(sum(1 for c in cases if c['quoted'] and not c['open']), 10, 'the generator must also build quotes that close every ask')
        bad = [(c['pr'], c['quoted'], c['open'], sorted(got.get(c['pr'], []))) for c in cases if sorted(got.get(c['pr'], [])) != c['open']]
        self.assertEqual(bad[:8], [], f'{len(bad)} of {len(cases)} generated replies disagree with the oracle')

    # A4: the state is read before the comments; a watcher save in between holds a deleted rival this assert would never know about
    def race(self, pr, write_at, seen_by_watcher, start_state=True, restore_at=''):
        """Assert on A plus a bare ACK, while a watcher save that saw <seen_by_watcher> lands just before the answer named <write_at>. None = the state file goes away."""
        old, new, ack = self.tmp / 'old.json', self.tmp / 'new.json', comment(5000009, OWNER, 'ACK: on it', created=T3)
        ask = comment(ID_A, OWNER, ASK_A, created=T0)
        self.open_list((pr, f'product/CARD-T{pr}'))
        self.pulls(pr, [])
        for path, rows in ((old, [ask]), (new, seen_by_watcher)):
            path.unlink(missing_ok=True)
            self.state.unlink(missing_ok=True)
            if rows is not None:
                self.issues(pr, rows)
                self.watch()
                os.replace(self.state, path)
        if start_state:
            shutil.copyfile(old, self.state)
        live = self.tmp / 'live'
        live.mkdir(exist_ok=True)
        for name, body in (('open-prs', [{'number': pr, 'head': {'ref': f'product/CARD-T{pr}'}}]), ('issues', [ask, ack]), ('pulls', [])):
            (live / f'{name}.resp.txt').write_text(resp(body, etag=f'"live-{name}"'), encoding='utf-8', newline='')
        (self.tmp / 'api').write_text(FAKE_GH_API, encoding='utf-8')
        env = {'FAKE_FX': str(live), 'FAKE_WRITE_AT': write_at, 'FAKE_STATE': str(self.state), 'FAKE_NEW': str(new), 'FAKE_OLD': str(old), 'FAKE_RESTORE_AT': restore_at}
        return self.run_watch('-GhExe', sys.executable, '-AssertNoUnhandled', str(pr), extra_env=env)

    def test_r16_a4_a_state_saved_between_the_reads_of_an_assert_is_never_a_clean_result(self):
        both = [comment(ID_A, OWNER, ASK_A, created=T0), comment(ID_B, OWNER, ASK_B, created=T1), comment(5000009, OWNER, 'ACK: on it', created=T3)]
        cases = [(at, both, True) for at in ('open-prs', 'issues', 'pulls')] + [('issues', both, False), ('issues', None, True)]
        for k, (at, rows, start) in enumerate(cases):
            with self.subTest(write_at=at, start_state=start, removed=rows is None):
                code, out, err = self.race(920 + k, at, rows, start)
                self.assertEqual(code, 20, out + err)
                self.assertRegex(out, rf'(?m)^UNKNOWN pr={920 + k} reason=state-changed-during-assert ')
                self.assertRegex(out.strip().splitlines()[-1], rf'^ASSERT pr={920 + k} unhandled=\d+ unknown=1$')

    def test_r16_p14_a2_a_state_that_was_replaced_and_put_back_is_still_a_replaced_state(self):
        both = [comment(ID_A, OWNER, ASK_A, created=T0), comment(ID_B, OWNER, ASK_B, created=T1), comment(5000009, OWNER, 'ACK: on it', created=T3)]
        for k, (at, back) in enumerate([('open-prs', 'issues'), ('open-prs', 'pulls'), ('issues', 'pulls'), ('issues', 'issues')]):
            with self.subTest(write_at=at, restore_at=back):
                code, out, err = self.race(931 + k, at, both, restore_at=back)
                self.assertEqual(code, 20, out + err)
                self.assertRegex(out, r'(?m)^UNKNOWN pr=\d+ reason=state-changed-during-assert ')

    def test_r16_p14_a2_a_pass_that_changes_nothing_leaves_the_state_file_alone(self):
        # so an assert is not refused for every pass of an idle watcher
        self.open_list((936, 'product/CARD-T936'))
        self.issues(936, [comment(ID_A, OWNER, ASK_A, created=T0)], etag='"i1"')
        self.pulls(936, [], etag='"p1"')
        self.watch()
        self.open_list((936, 'product/CARD-T936'), status='304 Not Modified', etag='"L1"')
        self.issues(936, None, status='304 Not Modified', etag='"i1"')
        self.pulls(936, None, status='304 Not Modified', etag='"p1"')
        before = self.state.stat().st_mtime_ns, self.state.read_bytes()
        code, out, err = self.watch()
        self.assertRegex(out, r'(?m)^WATCH_DONE new=0 unknown=0 ', out + err)
        self.assertEqual((self.state.stat().st_mtime_ns, self.state.read_bytes()), before)

    def test_r16_an_idle_pass_leaves_the_state_alone_beside_a_closed_pr_and_after_a_full_read(self):
        # a closed PR's rows are rebuilt on every pass, and a full read rebuilds the rows of an open one: neither is a change when it says the same
        rows = [comment(ID_A, OWNER, ASK_A, created=T0), comment(5000003, OWNER, 'chat text', created=T1)]
        for pr in (971, 972):
            self.open_list((pr, f'product/CARD-T{pr}'), etag=f'"L{pr}"')
            self.issues(pr, rows, etag='"i1"')
            self.pulls(pr, [], etag='"p1"')
            self.watch()
        self.open_list((972, 'product/CARD-T972'), status='304 Not Modified', etag='"L972"')
        for full_read in (False, True, False):
            with self.subTest(full_read=full_read):
                self.issues(972, rows, etag='"i1"') if full_read else self.issues(972, None, status='304 Not Modified', etag='"i1"')
                self.pulls(972, None, status='304 Not Modified', etag='"p1"')
                before = self.state.stat().st_mtime_ns, self.state.read_bytes()
                code, out, err = self.watch()
                self.assertRegex(out, r'(?m)^WATCH_DONE new=0 unknown=0 ', out + err)
                self.assertEqual((self.state.stat().st_mtime_ns, self.state.read_bytes()), before)

    def test_r16_an_id_in_a_query_or_fragment_without_a_slash_names_no_ask(self):
        for k, ref in enumerate(['[x](?comment=5000001)', '[x](#comment=5000001)', '[x](notes#comment=5000001)', 'x?q=comment%205000001', 'mailto:a@example.com?subject=comment:5000001']):
            with self.subTest(ref=ref):
                self.one_ask(981 + k, f'ACK: see {ref}')
                self.both_modes(981 + k, [ID_A])
        for k, ref in enumerate(['comment 5000001', 'comment:5000001', '(comment #5000001).', '**comment=5000001**']):
            with self.subTest(ref=ref):
                self.one_ask(991 + k, f'ACK: see {ref}')
                self.both_modes(991 + k, [])

    # pass 14 A1: the temporary file and the lock have fixed names beside the state file, so no state file may carry such a name
    def test_r16_p14_a1_a_state_file_named_like_a_temporary_or_lock_file_is_refused(self):
        self.open_list((937, 'product/CARD-T937'))
        self.issues(937, [])
        self.pulls(937, [])
        base = self.state
        for suffix in ('.tmp', '.TMP', '.lock', '.tmp::$DATA'):
            for mode in ([], ['-AssertNoUnhandled', '937']):
                with self.subTest(suffix=suffix, mode=mode):
                    self.state = Path(f'{base}{suffix}')
                    code, out, err = self.watch(*mode)
                    self.assertEqual(code, 2, out + err)
                    self.assertRegex(out, r'(?m)^ERROR state-file-name-reserved ')

    # pass 14 A4 / A5: a quoted line names an ask only when CommonMark renders it inside a blockquote, whatever list markers stand between the quote marks
    def test_r16_p14_a4_a_line_that_only_looks_quoted_names_no_ask(self):
        line, ask = self.LINE, f'{ASK_A}\n{self.LINE}'
        cases = [f'```\n> {line}\n```', f'~~~\n> {line}\n~~~', f'    > {line}', f'<!--\n> {line}\n-->', f'- ```\n  > {line}\n  ```']
        for k, body in enumerate(cases):
            with self.subTest(body=body):
                self.one_ask(941 + k, f'ACK: see example.\n\n{body}', ask=ask)
                self.both_modes(941 + k, [ID_A])

    def test_r16_p14_a5_a_real_quote_names_its_ask_through_lists_and_fences(self):
        line, bullet = self.LINE, '- The bullet of the ask keeps its marker.'
        ask = f'{ASK_A}\n\n{bullet}\n\n{line}'
        for k, body in enumerate([f'> - > {line}', f'> 1. > - > {line}', f'> ```\n> {line}\n> ```', f'> {bullet}']):
            with self.subTest(body=body):
                self.one_ask(951 + k, f'ACK: completed.\n\n{body}', ask=ask)
                self.both_modes(951 + k, [])

    def test_r16_p14_oracle_a_quoted_line_is_hashed_exactly_when_it_renders_in_a_blockquote(self):
        script = self.tmp / 'line-hash-oracle.ps1'
        script.write_text(LINE_HASH_ORACLE_HARNESS, encoding='ascii', newline='\n')
        r = subprocess.run([*PWSH, '-File', str(script), '-Watcher', str(WATCHER)], text=True, capture_output=True, timeout=540, cwd=str(self.tmp))
        self.assertEqual(r.returncode, 0, r.stdout[-2000:] + r.stderr[-2000:])
        m = re.search(r'POINTS (\d+) QUOTED (\d+) CODE (\d+) BAD (\d+)', r.stdout)
        self.assertIsNotNone(m, r.stdout + r.stderr)
        self.assertGreater(int(m.group(2)), 300)
        self.assertGreater(int(m.group(3)), 300, 'the generator must build lines that only look quoted')
        self.assertEqual(int(m.group(4)), 0, r.stdout)

    # pass 14 A7: a row that lost its edit evidence is lost history on a full read too, not only no cache on a 304
    def test_r16_p14_a7_a_reply_whose_edit_evidence_is_gone_never_closes(self):
        for k, field in enumerate(['ed', 'sig']):
            with self.subTest(field=field):
                pr = 961 + k
                ask = comment(ID_A, OWNER, ASK_A, created=T0)
                self.open_list((pr, f'product/CARD-T{pr}'))
                self.pulls(pr, [])
                self.issues(pr, [ask, comment(5000009, OWNER, 'ACK: comment 7777777', created=T2)], etag='"e1"')
                self.watch()
                last = [ask, comment(5000009, OWNER, 'ACK: on it', created=T2)]
                if field == 'ed':
                    self.issues(pr, last, etag='"e2"')
                    self.watch()
                st = json.loads(self.state.read_text(encoding='utf-8'))
                for row in st['prs'][str(pr)]['issues']['rows']:
                    row.pop(field)
                self.state.write_text(json.dumps(st), encoding='utf-8')
                self.issues(pr, last, etag='"e3"')
                code, out, err = self.watch()
                self.assertRegex(out, rf'(?m)^UNKNOWN pr={pr} reason=history-unreadable endpoint=issues', out + err)
                code, out, err = self.watch('-AssertNoUnhandled', str(pr))
                self.assertEqual(self.unhandled(out), [str(ID_A)], out + err)

    def test_r16_a4_an_assert_whose_state_stays_the_same_is_clean(self):
        both = [comment(ID_A, OWNER, ASK_A, created=T0), comment(5000009, OWNER, 'ACK: on it', created=T3)]
        code, out, err = self.race(930, 'never', both)
        self.assertEqual(code, 0, out + err)
        self.assertRegex(out, r'(?m)^ASSERT pr=930 unhandled=0 unknown=0$')

    # A8: a reader that holds the state file makes the replacement fail; however many watchers try, one temporary file is left, and the next good save takes it away
    def test_r16_a8_failed_saves_leave_one_temporary_file_and_the_next_save_removes_it(self):
        self.open_list((940, 'product/CARD-T940'))
        self.issues(940, [comment(ID_A, OWNER, ASK_A, created=T0)])
        self.pulls(940, [])
        self.watch()
        holder = subprocess.Popen([*PWSH, '-Command', f"$f = [IO.File]::Open('{self.state}', 'Open', 'Read', 'Read'); Write-Output 'held'; [Console]::Out.Flush(); Start-Sleep -Seconds 240"],
                                  stdout=subprocess.PIPE, text=True)
        self.addCleanup(holder.stdout.close)
        self.addCleanup(holder.kill)
        self.assertEqual(holder.stdout.readline().strip(), 'held')
        for k in range(3):
            self.issues(940, [comment(ID_A, OWNER, ASK_A, created=T0)], etag=f'"new-{k}"')
            code, out, err = self.watch()
            self.assertRegex(out, r'(?m)^UNKNOWN pr=- reason=state-write-failed', out + err)
        temps = lambda: [p.name for p in self.state.parent.iterdir() if '.tmp' in p.name]
        self.assertLessEqual(len(temps()), 1, temps())
        holder.kill()
        holder.wait()
        code, out, err = self.watch()
        self.assertNotIn('state-write-failed', out)
        self.assertEqual(temps(), [])


if __name__ == '__main__':
    unittest.main()
