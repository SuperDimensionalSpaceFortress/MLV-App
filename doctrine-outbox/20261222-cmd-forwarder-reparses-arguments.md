---
target: specs/mlv-app/cards.md
kind: trap
source_commit: PENDING
law4: attested
---
## mlv-app/cmd-forwarder-reparses-arguments
rule: never fix a missing CLI with a .cmd or .bat forwarder, whether it passes `%*` or `%1 %2`. Put the real exe's folder on PATH (.EXE must be in PATHEXT, as it is by default) and remove the old forwarder, which can still win from an earlier folder. A hardlink to the real exe is the fallback. It can fail (another volume, a filesystem without hardlinks, a DLL left behind), so run it once by its new path before relying on it.
mechanism: TRAPS.md T3126 point 4 (line 3169) says a hand-made `~\bin\gh.cmd` "made the tool work". It also damaged arguments: a .cmd runs under cmd.exe, which parses them itself, so an unquoted `>`, `|` or `&` becomes an operator. Seen on the source host: `gh run list --created ">=2026-10-29" --limit 200` failed with an unknown-command error and left a 0-byte file named 2026-10-29, and a `--search` date filter was dropped, so the wrong PRs came back. The forwarder was retired there on 2026-11-07. A 2026-12-22 PowerShell 7 probe on a second Windows host repeated it: the `>` and `|` cases exited 0 with the argument cut, while direct calls were exact. An argument with a space and no inner quotes survived (inferred: PowerShell quotes it), so a quick test can pass. AdversarialLLM hit the same bug on its own with `&per_page` (STATUS-GH-EXE, cos-feedback/adversarialllm/pr-212.md).
check: in PowerShell run `Get-Command gh -All`, again per hand-wrapped CLI. Row 1 is what bare `gh` runs: expect an .exe Application. Follow an Alias or Function to its target. A .cmd or .bat calling the tool is this trap. Then in a new empty folder, pass just `'marker>probe-output.txt'`: any echo (`gh` errors quote it) must be whole, and no `probe-output.txt` may appear. Never put a path after `>`: cmd writes there.
supersedes: only the clause of TRAPS.md T3126 point 4 that presents the forwarder as working; its rules on probing more than one shell stand
evidence: measured
