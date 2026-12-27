---
target: specs/mlv-app/cards.md
kind: trap
source_commit: PENDING
law4: attested
---
## mlv-app/cmd-forwarder-reparses-arguments
rule: never fix a missing CLI with a .cmd or .bat forwarder, whether it passes `%*` or `%1 %2`. Put the real exe's folder on PATH (PATHEXT must list .EXE, as by default) and remove the old forwarder, which can win from an earlier folder. Fallback: a hardlink to the real exe. It can fail (another volume, no support) or miss a DLL only some commands load, so first try those you need via the link.
mechanism: TRAPS.md T3126 point 4 (line 3169) says a hand-made `~\bin\gh.cmd` "made the tool work". It also damaged arguments: a .cmd runs under cmd.exe, which parses them itself, so an unprotected `>`, `|` or `&` becomes an operator. Seen on the source host: `gh run list --created ">=2026-10-29" --limit 200` failed with an unknown-command error and left a 0-byte file named 2026-10-29, and a `--search` date filter was dropped, so the wrong PRs came back. The forwarder was retired there on 2026-11-07. A 2026-12-22 PowerShell 7 probe on a second Windows host repeated it: the `>` and `|` cases exited 0 with the argument cut, while direct calls were exact. An argument with a space and no inner quotes survived (inferred: PowerShell quotes it), so a quick test can pass. AdversarialLLM hit the same bug on its own with `&per_page` (STATUS-GH-EXE, cos-feedback/adversarialllm/pr-212.md).
check: where you work, for each hand-wrapped CLI run `$ExecutionContext.InvokeCommand.GetCommands('gh','All',$false)` in PowerShell, its name in place of `gh`, apostrophes doubled. Expect row 1: a full-path .exe Application; an error or no row means unknown. A .cmd or .bat as row 1, or handed the arguments on any branch, is this trap. Read, never run or remove. A pass does not prove the tool works, or see session hooks or what an .exe launches.
supersedes: only the clause of TRAPS.md T3126 point 4 that presents the forwarder as working; its rules on probing more than one shell stand
evidence: measured
