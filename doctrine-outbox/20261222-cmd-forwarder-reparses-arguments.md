---
target: specs/mlv-app/cards.md
kind: trap
source_commit: PENDING
law4: attested
---
## mlv-app/cmd-forwarder-reparses-arguments
rule: never fix a missing CLI with a .cmd or .bat forwarder that passes `%*` on. Put the real exe's folder on PATH and remove any old forwarder, which still wins if its folder comes first. A hardlink to the real exe also works, but only for an exe that needs no DLL or other file beside it.
mechanism: TRAPS.md T3126 point 4 (line 3169) says a hand-made `~\bin\gh.cmd` "made the tool work". It also damaged arguments: cmd.exe parses `%*` again, so an unquoted `>`, `|` or `&` becomes an operator. Seen on the source host: `gh run list --created ">=2026-10-29" --limit 200` failed with an unknown-command error and left a 0-byte file named 2026-10-29, and a `--search` date filter was dropped, so the wrong PRs came back. The forwarder was retired there on 2026-11-07. A 2026-12-22 PowerShell 7 probe on a second Windows host repeated it: the `>` and `|` cases exited 0 with the argument cut, while direct calls were exact. An argument with a space and no inner quotes survived (inferred: PowerShell quotes it), so a quick test can pass. AdversarialLLM hit the same bug on its own with `&per_page` (STATUS-GH-EXE, cos-feedback/adversarialllm/pr-212.md). Inferred, not tested: any `%*` shim, such as npm's, does the same.
check: in PowerShell run `Get-Command gh -All -CommandType Application`, and repeat for each CLI you wrapped by hand. The first Source must end in .exe; a .cmd or .bat there is this trap. Then pass an argument holding `>` and no space: the filter must apply and no new file may appear in the current folder.
supersedes: only the clause of TRAPS.md T3126 point 4 that presents the forwarder as working; its rules on probing more than one shell stand
evidence: measured
