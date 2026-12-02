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

- `app-*.png`, `viewer-*.png`, `detail-grade-panel.png`, `dialog-*.png`: window captures of a
  packaged build of master c72a247, made 2026-12-01 on the repository fixture
  `tests/fixtures/clips/large_dual_iso.mlv`, cropped by `tools/crop_assets.py`. The raw captures
  are not committed, because their title bars carry a local path. The viewer was at quarter-resolution
  preview.
- `help-gradient.png`: a copy of the in-app help image `platform/qt/help/gradient.png`.

**Never run MLVApp on PC-MINI3 (the hub machine).** Owner rule: the app runs only on Bachelor or
Ultra-Magnus. The capture helpers in `tools/` (`grab_window.ps1`, `uia.ps1`, `set_sliders.ps1`)
drive an app window that is already running. Use them only on those venues. New screenshots
(Dual ISO Off/On, Look Assist flavours, full-resolution frames) are deferred to a venue session.
See `reviews/DECISIONS.md` R2.

## Reviews

`reviews/` holds the brief, the three champion reviews verbatim (Fable, Sol, Astra) and
`DECISIONS.md`, which lists every adopted and rejected change.
