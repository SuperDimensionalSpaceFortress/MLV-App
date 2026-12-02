# MLV App marketing guide

`MLV-App-Marketing-Guide.pdf` is a 16-page, designed, Letter-size product guide for new users. It
is built from `guide.html` and `guide.css`.

## Rebuild

```powershell
pwsh -NoProfile -File marketing/build.ps1 -Python <python with pypdfium2 and Pillow>
```

`build.ps1` prints the guide with headless Microsoft Edge. It fails if the in-page layout check
finds a page whose content overflows or runs into the footer. With `-Python` it also renders every
page plus a contact sheet into `marketing/.render/` (git-ignored) for visual review.

## Sources and claims

Every claim traces to `master` (c72a247): `README.md`, `CHANGELOG.md`, `docs/01-user-guide.md`,
`claude/batch-cli-spec.md`, `platform/qt/MainWindow.ui`, `platform/qt/ExportSettingsDialog.*`,
`platform/qt/main.cpp`. Features that ship only in this fork are tagged "This fork". The CUDA
route is tagged "Experimental".

## Screenshots (`assets/`)

- `app-*.png`, `viewer-*.png`, `detail-grade-panel.png`, `dialog-*.png`, `dualiso-split.png`: window
  captures made on **Ultra-Magnus** on 2026-12-02 (UTC), in the venue agent's interactive desktop session
  (session 1, not Session 0). App: the packaged master c72a247b build at
  `G:\MLVApp-builds\20261202-master-c72a247b` (MLVApp.exe SHA-256 `469B9023...DE3D`). Clip: the repository
  fixture `tests/fixtures/clips/large_dual_iso` (SHA-256 checked against this repo before every run). Window
  2560x1440 at 150 % scaling, playback resolution Full res (1x). `tools/crop_assets.py <capture-dir>`
  crops them and scales them to at most 1800 px wide. The raw captures are not committed.
- `help-gradient.png`: a copy of the in-app help image `platform/qt/help/gradient.png`.

**Never run MLVApp on PC-MINI3 (the hub machine).** Owner rule: the app runs only on Bachelor or
Ultra-Magnus. The capture is driven from the hub but runs on the venue:

- `tools/venue/Submit-VenueJob.ps1` takes the venue claim (`tools/profiling/dual-venue/VenueChain.psm1`),
  submits one job through `tools/profiling/um-run.ps1` to the venue's file-drop agent, and releases the claim.
- `tools/venue/Build-Job.ps1 -Step <name> -Tag <id>` joins `capture-lib.ps1` (UI Automation, PrintWindow,
  settings backup) with `step-<name>.ps1` into one job under `.capture/` (git-ignored). The lib refuses to run
  on any host other than ULTRA-MAGNUS or BACHELOR.
- `step-shots.ps1` is the shot list. It exports the app's settings key
  (`HKCU\Software\magiclantern.MLVApp\MLVApp`) before the launch and re-imports it after. The run checks that
  the restored key is byte-identical (`SETTINGS_RESTORED ... identical=True`).
- `tools/grab_window.ps1`, `uia.ps1`, `set_sliders.ps1` are the earlier local helpers. Do not use them on PC-MINI3.
## Reviews

`reviews/` holds the brief, the three champion reviews verbatim (Fable, Sol, Astra) and
`DECISIONS.md`, which lists every adopted and rejected change.
