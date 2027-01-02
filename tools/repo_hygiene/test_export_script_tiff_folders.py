"""Three bundled post-export scripts work only on the TIFF folders of the export that started them.

No row starts a script a second time while its first run still works. The second start replaces the shared lists in /tmp. When both
exports wrote TIFF folders, the first run then goes on in those of the second (EXPORT-SCRIPT-MARKER-PER-LAUNCH-1).

EXPORT-SCRIPT-TIFF-MARKER-LIFETIME-1 and EXPORT-SCRIPT-DELETES-OLDER-TIFF-FOLDERS-1.

The scripts are for macOS. These rows run COPIES of them on Linux in one temporary folder per row: every fixed path is moved
into that folder, and ffmpeg, Hugin, Terminal and the other macOS programs are stubs. So a row proves which folder a script
enters and which files it moves, replaces or deletes. It proves nothing about macOS, bash 3.2 or the real programs.
"""

import os
import re
import shutil
import signal
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

SCRIPTS = Path(__file__).resolve().parents[2] / "platform" / "qt" / "bash_scripts"
BASH = "/bin/bash"
TIMEOUT_SECONDS = 120
HUGIN = "Applications/Hugin/Hugin.app/Contents/MacOS/align_image_stack"

# macOS find has -s (sorted output), GNU find has not.
FIND = """#!/bin/bash
if [ "$1" != -s ]; then exec /usr/bin/find "$@"; fi
shift
case " $* " in
*" -print0 "*) /usr/bin/find "$@" | sort -z ;;
*) /usr/bin/find "$@" | sort ;;
esac
"""

# Fails without its input or without an output, else writes the output. An output pattern becomes five frames.
FFMPEG = """#!/bin/bash
printf '%s\\n' "$PWD" >> "@T@/ffmpeg_ran"
before= ; last=
for argument in "$@"; do
  if [ "$last" = -i ]; then
    case "$argument" in
    *%06d*) ls ${argument/\\%06d/*} >/dev/null 2>&1 || exit 1 ;;
    *) [ -f "$argument" ] || exit 1 ;;
    esac
  fi
  before="$last" ; last="$argument"
done
if [ $# -lt 2 ] || [ "$before" = -i ]; then exit 1; fi
case "$last" in
*%06d.tif) for n in 1 2 3 4 5; do echo "frame $n of a movie" > "${last/\\%06d/00000$n}"; done ;;
*) echo "made by ffmpeg" > "$last" ;;
esac
"""

ALIGN = """#!/bin/bash
prefix= ; count=0
while [ $# -gt 0 ]; do
  case "$1" in
  -a) prefix="$2" ; shift ;;
  -*) ;;
  *) [ -f "$1" ] || exit 1
     echo "aligned" > "$prefix$(printf %04d $count).tif" ; count=$((count + 1)) ;;
  esac
  shift
done
[ $count -gt 0 ]
"""

ENFUSE = """#!/bin/bash
output= ; count=0
while [ $# -gt 0 ]; do
  case "$1" in
  -o) output="$2" ; shift ;;
  -*) ;;
  *) [ -f "$1" ] || exit 1
     count=$((count + 1)) ;;
  esac
  shift
done
[ $count -gt 0 ] && echo "enfused" > "$output"
"""

SILENT_STUBS = ("sleep", "open", "osascript", "afplay", "killall", "tput", "clear", "brew", "exiftool")


def shell_path(path):
    return str(path)


def base_environment():
    return {"LC_ALL": "C", "TERM": "dumb"}


def write(path, text):
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_bytes(text.encode("utf-8"))


def tree(*paths):
    """Every file with its bytes and every folder below the paths."""
    found = {}
    for path in paths:
        for item in [path, *path.rglob("*")]:
            found[item.as_posix()] = item.read_bytes() if item.is_file() else None
    return found


class ScriptCase(unittest.TestCase):
    script = ""
    workers = ""

    def setUp(self):
        self.root = Path(os.path.realpath(tempfile.mkdtemp(prefix="export-script-")))
        self.addCleanup(shutil.rmtree, self.root, ignore_errors=True)
        self.app = self.root / "app"
        self.tmp = self.root / "tmp"
        self.handoff = self.tmp / "mlvapp_path"
        self.handoff.mkdir(parents=True)
        (self.root / "home").mkdir()
        self.set_output(self.root / "out")

        top = shell_path(self.root)
        moved = {"/tmp/": f"{top}/tmp/", "/Applications/": f"{top}/Applications/", "/usr/local/bin/": f"{top}/usr-local-bin/"}
        for source in SCRIPTS.glob("*.command"):
            text = source.read_bytes().decode("utf-8").replace("\r\n", "\n")
            text = re.sub("|".join(map(re.escape, moved)), lambda match: moved[match.group()], text)
            rest = text.replace(top, "@")
            for old in moved:
                self.assertEqual(rest.count(old), rest.count("@" + old), f"{source.name} still uses {old}")
            write(self.app / source.name, text)
        hugin = self.root / "Applications" / "Hugin"
        self.program(self.root / "stubs" / "find", FIND)
        self.program(self.app / "ffmpeg", FFMPEG)
        self.program(hugin / "Hugin.app" / "Contents" / "MacOS" / "align_image_stack", ALIGN)
        self.program(hugin / "tools_mac" / "enfuse", ENFUSE)
        for name in SILENT_STUBS:
            self.program(self.root / "stubs" / name, "#!/bin/bash\nexit 0\n")
        self.program(self.root / "stubs" / "bc", "#!/bin/bash\necho 98\n")

    def program(self, path, text):
        write(path, text.replace("@T@", shell_path(self.root)))
        path.chmod(0o755)

    def set_output(self, folder):
        self.out = folder
        self.out.mkdir(parents=True, exist_ok=True)

    # ---- what the user has on disk
    def frames(self, name, ending="tif", folder=None):
        """A sequence export of five frames."""
        target = (folder or self.out) / name
        for number in range(5):
            write(target / f"{name}_{number:06d}.{ending}", f"{target.as_posix()} frame {number}")
        write(target / "fps", "24")
        return target

    def finished_movie(self, name):
        """A movie that HDR_MOV has worked on: the folder of the clip holds the movie and the numbered finished frames."""
        write(self.out / name / f"{name}.MOV", "older movie")
        for number in range(1, 6):
            write(self.out / name / f"{number:06d}.tiff", f"finished frame {number}")
        return self.out / name

    # ---- what the app does when an export ends (Scripting::executePostExportScript)
    def export_ends(self, kind, clips, tiff_folders=()):
        """Writes the shared files as the app does and returns the variables that only the started script gets."""
        write(self.handoff / "app_path.txt", shell_path(self.app))
        write(self.handoff / "output_folder.txt", shell_path(self.out))
        write(self.handoff / "file_names.txt", "".join(f"/footage/{clip}.MLV\n" for clip in clips))
        marker = self.handoff / "tif_creation"
        if kind == "sequence":
            write(marker, "")
        elif marker.exists():
            marker.unlink()
        return {"MLVAPP_EXPORT_KIND": kind, "MLVAPP_OUTPUT_FOLDER": shell_path(self.out),
                "MLVAPP_TIFF_FOLDERS": "\n".join(map(shell_path, tiff_folders))}

    def a_later_export_goes_to_another_folder(self):
        """Only the shared file names the other folder, as when its export ends before this script starts."""
        another = self.root / "another"
        write(another / "OLD.MOV", "movie of another export")
        write(another / self.log, "log of another export")
        write(self.handoff / "output_folder.txt", shell_path(another))
        return another

    def bash(self, arguments, variables, folder, keys=None):
        environment = {
            **base_environment(),
            "PATH": f"{shell_path(self.root / 'stubs')}:/usr/bin:/bin",
            "HOME": shell_path(self.root / "home"),
            **variables,
        }
        process = subprocess.Popen(
            [BASH, *arguments], cwd=folder, env=environment, stdin=subprocess.PIPE if keys else subprocess.DEVNULL,
            stdout=subprocess.PIPE, stderr=subprocess.STDOUT, start_new_session=True)
        try:
            output, _ = process.communicate(keys, timeout=TIMEOUT_SECONDS)
        except subprocess.TimeoutExpired:
            if hasattr(os, "killpg"):
                os.killpg(process.pid, signal.SIGKILL)
            process.kill()
            raise RuntimeError(f"timeout, which is no result of the row: {arguments}")
        return process.returncode, output.decode("utf-8", "replace")

    def run_script(self, variables):
        return self.bash([self.script], variables, self.app)

    def run_workers(self, variables=None, expected=True):
        """Runs the generated scripts as Terminal does: later, and without the variables that the app set.

        A row that looks for unchanged files would pass without any generated script too, so their presence is part of it."""
        (self.tmp / "HDRMOV_LOGS").mkdir(exist_ok=True)
        output = ""
        workers = sorted(self.tmp.glob(self.workers))
        self.assertEqual(expected, bool(workers), "was a script generated?")
        for worker in workers:
            code, message = self.bash(["-n", shell_path(worker)], {}, self.root / "home")
            self.assertEqual((0, ""), (code, message), worker.name)
            code, message = self.bash([shell_path(worker)], variables or {}, self.root / "home")
            self.assertEqual(0, code, f"{worker.name}: {message[-2000:]}")
            output += message
        return output

    def launch(self, variables):
        """A script that stops with an error can leave every file alone too, so only a start without one proves a row."""
        code, output = self.run_script(variables)
        self.assertEqual(0, code, output)
        return output

    def run_all(self, variables):
        return self.launch(variables) + self.run_workers()

    def assert_unchanged(self, before, *paths):
        after = tree(*paths)
        changed = sorted(name for name in before.keys() | after.keys() if before.get(name, 0) != after.get(name, 0))
        self.assertEqual([], [name.replace(self.root.as_posix(), "") for name in changed], "added, changed or missing")

    def assert_holds(self, path, text):
        self.assertEqual(text, path.read_text(encoding="utf-8") if path.is_file() else "no such file", path.name)

    def folders_of_ffmpeg(self):
        record = self.root / "ffmpeg_ran"
        return set(record.read_text(encoding="utf-8").splitlines()) if record.exists() else set()


class BranchRows:
    """The rows of the two scripts that have a TIFF branch and a movie branch."""

    log = ""
    prefix = ""
    worker_without_a_folder = True

    def read_log(self):
        return (self.out / self.log).read_text(encoding="utf-8", errors="replace")

    def run_without_a_folder(self, variables):
        """For a sequence export without a folder to work on. HDR_MOV then generates no script, so the log has to say why."""
        self.launch(variables)
        self.assertIn("this export wrote no tif folder that can be processed, nothing was done", self.read_log())
        self.run_workers(expected=self.worker_without_a_folder)

    def make_link(self, target, name):
        code, output = self.bash(["-c", 'ln -s "$1" "$2"', "-", shell_path(target), shell_path(name)], {}, self.root)
        self.assertEqual(0, code, output)

    def assert_worked_on(self, folder):
        self.assertEqual([], sorted(path.name for path in folder.glob("*.tif")))
        self.assert_holds(folder.parent / f"{self.prefix}{folder.name}.mov", "made by ffmpeg\n")

    def test_a_tiff_export_leaves_everything_else_alone(self):
        others = [self.frames(f"OLD{number}") for number in range(1, 5)]
        write(self.out / "loose.tif", "loose")
        write(self.out / "DONE" / "DONE_000001.tiff", "finished")
        others += [self.out / "loose.tif", self.out / "DONE"]
        new = self.frames("NEW")
        before = tree(*others)
        self.run_all(self.export_ends("sequence", ["NEW"], [new]))
        self.assert_unchanged(before, *others)
        self.assertEqual(set(), self.folders_of_ffmpeg() & {shell_path(path) for path in [self.out, *others]})
        self.assert_worked_on(new)

    def test_a_png_export_leaves_every_tiff_frame_alone(self):
        kept = [self.frames("OLD1"), self.frames("OLD2"), self.frames("NEW", "png")]
        before = tree(*kept)
        self.run_without_a_folder(self.export_ends("sequence", ["NEW"]))
        self.assert_unchanged(before, *kept)

    def test_a_movie_whose_folder_holds_older_tiff_frames_stays_where_it_is(self):
        older = self.frames("CLIP1")
        write(self.out / "CLIP1.MOV", "movie")
        before = tree(older, self.out / "CLIP1.MOV")
        self.run_all(self.export_ends("plain", ["CLIP1"]))
        self.assert_unchanged(before, older, self.out / "CLIP1.MOV")

    def test_a_folder_name_with_a_dot_is_refused_and_logged(self):
        new = self.frames("A.B")
        before = tree(new)
        self.run_without_a_folder(self.export_ends("sequence", ["A.B"], [new]))
        self.assert_unchanged(before, new)
        self.assertIn("A.B", self.read_log())

    # As on master, whose search for tif folders did not follow links.
    def test_a_tiff_folder_that_is_a_link_is_refused_and_logged(self):
        elsewhere = self.frames("NEW", folder=self.root / "elsewhere")
        self.make_link(elsewhere, self.out / "NEW")
        before = tree(elsewhere)
        self.run_without_a_folder(self.export_ends("sequence", ["NEW"], [self.out / "NEW"]))
        self.assert_unchanged(before, elsewhere)
        self.assertIn(f"because it is a link, its files are kept: {shell_path(self.out / 'NEW')}", self.read_log())

    # The app cannot hand over such a name, so one line of the list is this message.
    def test_a_folder_name_with_a_line_break_is_named_in_the_log(self):
        new = self.frames("NEW")
        variables = self.export_ends("sequence", ["NEW"], [new])
        message = "not processed because of a line break in its name, its files are kept: /out/line break"
        variables["MLVAPP_TIFF_FOLDERS"] += "\n" + message
        self.run_all(variables)
        self.assertIn(message, self.read_log().splitlines())
        self.assert_worked_on(new)

    def test_a_worker_does_not_follow_the_output_folder_of_a_later_export(self):
        new = self.frames("NEW")
        self.launch(self.export_ends("sequence", ["NEW"], [new]))
        self.set_output(self.root / "another")
        foreign = self.frames("NEW")
        before = tree(foreign)
        self.export_ends("plain", ["NEW"])
        self.run_workers()
        self.assert_unchanged(before, foreign)
        self.assert_worked_on(new)

    def test_a_movie_export_works_in_its_own_output_folder(self):
        write(self.out / "CLIP1.MOV", "movie")
        variables = self.export_ends("plain", ["CLIP1"])
        another = self.a_later_export_goes_to_another_folder()
        before = tree(another)
        self.run_all(variables)
        self.assert_unchanged(before, another)
        self.assert_worked_on(self.out / "CLIP1")

    def test_a_tiff_export_works_in_its_own_output_folder(self):
        new = self.frames("NEW")
        variables = self.export_ends("sequence", ["NEW"], [new])
        another = self.a_later_export_goes_to_another_folder()
        before = tree(another)
        self.run_all(variables)
        self.assert_unchanged(before, another)
        self.assert_worked_on(new)

    # Read line by line, the path of this output folder is the neighbour and a folder "2" that does not exist.
    def test_a_movie_export_into_a_folder_with_a_line_break_in_its_name_works_there(self):
        neighbour = self.root / "Take"
        write(neighbour / "OLD.MOV", "movie of another export")
        self.set_output(self.root / "Take\n2")
        write(self.out / "CLIP1.MOV", "movie")
        before = tree(neighbour)
        self.run_all(self.export_ends("plain", ["CLIP1"]))
        with self.subTest("the neighbour"):
            self.assert_unchanged(before, neighbour)
        with self.subTest("the own movie"):
            self.assert_worked_on(self.out / "CLIP1")

    # Started by hand, a script has only the shared file. Another export replaces it right after the script has read it.
    def test_a_script_started_by_hand_works_in_the_output_folder_that_it_has_checked(self):
        new = self.frames("NEW")
        another = self.root / "another"
        write(another / self.log, "log of another export")
        self.program(self.root / "stubs" / "cat", """#!/bin/bash
/bin/cat "$@"
case "$1" in */output_folder.txt) printf %s "@T@/another" > "$1" ;; esac
""")
        before = tree(another)
        variables = self.export_ends("sequence", ["NEW"], [new])
        del variables["MLVAPP_OUTPUT_FOLDER"]
        self.launch(variables)
        self.assert_holds(self.handoff / "output_folder.txt", shell_path(another))
        self.assert_unchanged(before, another)
        self.assertIn(f"outputpath: {shell_path(self.out)}", self.read_log().splitlines())
        self.run_workers()
        self.assert_unchanged(before, another)
        self.assert_worked_on(new)

    # A1 of PR 1254. The first script starts to run only after the second export has ended.
    def sequence_then_plain(self, ending):
        kept = [self.finished_movie("CLIP1")]
        for name in ("CLIP1", "CLIP3"):
            write(self.out / f"{name}.MOV", f"movie of {name}")
            kept.append(self.out / f"{name}.MOV")
        new = self.frames("CLIP2", ending)
        first = self.export_ends("sequence", ["CLIP2"], [new] if ending == "tif" else [])
        self.export_ends("plain", ["CLIP3"])
        if ending != "tif":
            kept.append(new)
        before = tree(*kept)
        if ending == "tif":
            self.run_all(first)
        else:
            self.run_without_a_folder(first)
        self.assert_unchanged(before, *kept)
        return new

    def test_a_tiff_export_stays_one_when_a_plain_export_follows_before_its_script_runs(self):
        self.assert_worked_on(self.sequence_then_plain("tif"))

    def test_a_png_export_stays_a_sequence_when_a_plain_export_follows_before_its_script_runs(self):
        self.sequence_then_plain("png")

    def test_a_movie_export_works_on_its_movie(self):
        self.movie_export()

    def movie_export(self, worker_variables=None):
        folder = self.finished_movie("CLIP1")
        (folder / "CLIP1.MOV").unlink()
        write(self.out / "CLIP1.MOV", "movie")
        self.launch(self.export_ends("plain", ["CLIP1"]))
        self.run_workers(worker_variables)
        self.assert_holds(folder / "CLIP1.MOV", "movie")
        self.assertNotEqual(b"finished frame 1", (folder / "000001.tiff").read_bytes())
        self.assert_worked_on(folder)

    # The movie of test_a_movie_export_works_on_its_movie is one of the export and stays in its folder.
    def test_a_movie_that_is_not_of_this_export_goes_back(self):
        write(self.out / "OLD.A.MOV", "movie")
        self.run_all(self.export_ends("plain", ["CLIP3"]))
        self.assert_holds(self.out / "OLD.A.MOV", "movie")
        self.assert_worked_on(self.out / "OLD")

    # Two movies in one folder go back together. A later export has written a new one with the name of the second.
    def test_a_movie_that_goes_back_does_not_replace_a_newer_one(self):
        write(self.out / "OLD.A.MOV", "movie")
        write(self.out / "OLD" / "OTHER.MOV", "older movie")
        self.launch(self.export_ends("plain", ["CLIP3"]))
        write(self.out / "OTHER.MOV", "newer movie")
        self.run_workers()
        self.assert_holds(self.out / "OLD.A.MOV", "movie")
        self.assert_holds(self.out / "OTHER.MOV", "newer movie")
        self.assert_holds(self.out / "OLD" / "OTHER.MOV", "older movie")

    def movie_stays_when(self, program, text):
        write(self.out / "CLIP1.MOV", "movie")
        self.launch(self.export_ends("plain", ["CLIP1"]))
        self.program(self.root / "stubs" / program, text)
        before = tree(self.out / "CLIP1.MOV")
        self.run_workers()
        self.assert_unchanged(before, self.out / "CLIP1.MOV")
        self.assertIn("kept: CLIP1.MOV", (self.out / self.log).read_text(encoding="utf-8", errors="replace"))

    def test_a_movie_stays_when_its_folder_cannot_be_listed(self):
        (self.out / "CLIP1").mkdir()
        self.movie_stays_when("find", "#!/bin/bash\nexit 1\n")

    def test_a_movie_stays_when_its_folder_cannot_be_opened(self):
        self.movie_stays_when("mkdir", "#!/bin/bash\nexit 0\n")

    def test_a_movie_goes_only_into_the_folder_beside_it(self):
        older = self.frames("CLIP1", folder=self.root / "elsewhere")
        before = tree(older)
        self.movie_export({"CDPATH": shell_path(older.parent)})
        self.assert_unchanged(before, older)

    # The output folder is a link here, because a folder in use cannot be renamed everywhere. Another folder takes its place
    # just before the movie moves. The refusal of the second movie comes later and still goes into the log of the first folder.
    def test_a_movie_comes_from_the_output_folder_that_the_worker_opened(self):
        link, second = self.root / "link", self.root / "second"
        write(self.out / "CLIP1.MOV", "first export")
        write(self.out / "MY CLIP.MOV", "first export")
        write(second / "CLIP1.MOV", "second export")
        write(second / "CLIP1" / "CLIP1_000001.tiff", "finished")
        self.make_link(self.out, link)
        variables = self.export_ends("plain", ["CLIP1"])
        self.launch({**variables, "MLVAPP_OUTPUT_FOLDER": shell_path(link)})
        self.program(self.root / "stubs" / "mv", """#!/bin/bash
if ! [ -e "@T@/replaced" ]; then echo > "@T@/replaced"; rm "@T@/link"; ln -s "@T@/second" "@T@/link"; fi
exec /usr/bin/mv "$@"
""")
        before = tree(second)
        self.run_workers()
        self.assertTrue((self.root / "replaced").exists())
        self.assert_unchanged(before, second)
        self.assert_holds(self.out / "CLIP1" / "CLIP1.MOV", "first export")
        self.assertIn("kept: MY CLIP.MOV", self.read_log())

    def test_a_worker_of_a_movie_export_ignores_the_variables_it_is_started_with(self):
        older = self.frames("OLD1")
        before = tree(older)
        self.movie_export({"MLVAPP_EXPORT_KIND": "sequence", "MLVAPP_TIFF_FOLDERS": shell_path(older)})
        self.assert_unchanged(before, older)

    def test_a_worker_of_a_tiff_export_ignores_the_variables_it_is_started_with(self):
        new = self.frames("NEW")
        write(self.out / "CLIP1.MOV", "movie")
        before = tree(self.out / "CLIP1.MOV")
        self.launch(self.export_ends("sequence", ["NEW"], [new]))
        self.run_workers({"MLVAPP_EXPORT_KIND": "plain", "MLVAPP_TIFF_FOLDERS": ""})
        self.assert_unchanged(before, self.out / "CLIP1.MOV")
        self.assert_worked_on(new)

    # Terminal starts a worker in the home folder, so that is the other folder where it could go on.
    def test_a_folder_that_is_gone_does_not_send_a_worker_into_another_folder(self):
        new = self.frames("NEW")
        kept = [self.out / "loose.tif", self.root / "home" / "loose.tif"]
        for path in kept:
            write(path, "loose")
        before = tree(*kept)
        self.launch(self.export_ends("sequence", ["NEW"], [new]))
        new.rename(self.root / "moved away")
        self.run_workers()
        self.assert_unchanged(before, *kept)
        self.assertEqual(set(), self.folders_of_ffmpeg())

    def test_a_movie_name_with_a_space_is_refused_and_logged(self):
        write(self.out / "MY CLIP.MOV", "movie")
        write(self.out / "loose.tif", "loose")
        kept = [self.out / "MY CLIP.MOV", self.out / "loose.tif"]
        before = tree(*kept)
        self.run_all(self.export_ends("plain", ["MY CLIP"]))
        self.assert_unchanged(before, *kept)
        self.assertIn("kept: MY CLIP.MOV", (self.out / self.log).read_text(encoding="utf-8", errors="replace"))

    def test_the_marker_of_a_later_export_stays(self):
        first = self.export_ends("sequence", ["NEW"], [self.frames("NEW")])
        before = tree(self.handoff)
        self.run_all(first)
        self.assert_unchanged(before, self.handoff)

    # A guard without a proof on the old scripts: with a space in the name their loop never ends.
    def test_a_folder_name_that_the_commands_cannot_handle_is_refused_and_logged(self):
        new = self.frames("MY CLIP")
        before = tree(new)
        variables = self.export_ends("sequence", ["MY CLIP"], [new])
        others = [f"{shell_path(self.out)}/{name}" for name in ("A.B", "A*B", "A?B", "A[B", "A\\B", "A\tB")]
        variables["MLVAPP_TIFF_FOLDERS"] = "\n".join([variables["MLVAPP_TIFF_FOLDERS"], *others])
        self.run_without_a_folder(variables)
        self.assert_unchanged(before, new)
        logged = self.read_log().splitlines()
        for name in [shell_path(new), *others]:
            self.assertEqual(1, sum(line.endswith("its files are kept: " + name) for line in logged), name)

    def test_a_parent_path_with_a_space_and_a_quote_works(self):
        self.set_output(self.root / "my client's out")
        new = self.frames("NEW")
        self.run_all(self.export_ends("sequence", ["NEW"], [new]))
        self.assert_worked_on(new)


class RefusalRow:
    """Without a known kind of export, or with a work file of another user, a script cannot know which files are its own."""

    leftover = ""
    asks = ""  # the generated script that asks for missing programs
    programs = ()

    # The app hands over folders only after a TIFF sequence, and each of them lies directly in the output folder.
    def test_a_handoff_that_contradicts_itself_changes_nothing(self):
        new = self.frames("NEW")
        write(self.out / "CLIP1.MOV", "movie")
        write(self.out / self.log, "older log")
        self.frames("OLD", folder=self.root / "elsewhere")
        out = shell_path(self.out)
        elsewhere = shell_path(self.root / "elsewhere" / "OLD")
        variables = self.export_ends("sequence", ["NEW"])
        before = tree(self.root)
        for kind, folders in (
                ("plain", shell_path(new)), ("plain", "a message of the app"), ("sequence", elsewhere),
                ("sequence", f"{shell_path(new)}\n{elsewhere}"), ("sequence", f"{out}/NEW/DEEPER"), ("sequence", out),
                ("sequence", f"{out}/"), ("sequence", f"{out}/."), ("sequence", f"{out}/.."), ("sequence", "/NEW")):
            with self.subTest(kind=kind, folders=folders):
                code, output = self.run_script({**variables, "MLVAPP_EXPORT_KIND": kind, "MLVAPP_TIFF_FOLDERS": folders})
                self.assert_unchanged(before, self.root)
                self.assertEqual((1, 1), (code, output.count("\n")), output)
                self.assertIn("nothing was done", output)

    # Without an output folder in the handoff a folder in / must not count as one that lies directly in it.
    def test_a_folder_without_an_output_folder_changes_nothing(self):
        variables = self.export_ends("sequence", ["NEW"])
        write(self.handoff / "output_folder.txt", "")
        before = tree(self.root)
        code, output = self.run_script({**variables, "MLVAPP_OUTPUT_FOLDER": "", "MLVAPP_TIFF_FOLDERS": "/NEW"})
        self.assert_unchanged(before, self.root)
        self.assertEqual((1, 1), (code, output.count("\n")), output)

    # The input of these rows has ended from the start. A script that starts itself again then never ends, so sleep stops it.
    def test_a_question_at_the_end_of_the_input_stops_the_script(self):
        new = self.frames("NEW")
        for missing in self.programs:
            with self.subTest(missing=missing):
                for program in self.programs:
                    self.program(self.root / program, "#!/bin/bash\nexit 0\n")
                (self.root / missing).unlink()
                self.launch(self.export_ends("sequence", ["NEW"], [new]))
                self.program(self.root / "stubs" / "sleep", """#!/bin/bash
echo >> "@T@/slept"
if [ $(wc -l < "@T@/slept") -gt 20 ]; then kill -9 $PPID; fi
""")
                before = tree(self.out)
                code, output = self.bash([shell_path(self.tmp / self.asks)], {}, self.root / "home")
                self.assertEqual((1, 1), (code, output.count("no answer, the input has ended")), output[-2000:])
                self.assert_unchanged(before, self.out)
                (self.root / "slept").unlink(missing_ok=True)

    # A folder stands for a file of another user: rm cannot remove either.
    def test_a_work_file_that_cannot_be_removed_stops_the_script(self):
        new = self.frames("NEW")
        variables = self.export_ends("sequence", ["NEW"], [new])
        write(self.tmp / self.leftover / "of another user", "")
        before = tree(new, self.tmp)
        code, output = self.run_script(variables)
        self.assertEqual(1, code, output)
        self.assert_unchanged(before, new, self.tmp)

    def test_without_a_known_kind_nothing_changes(self):
        self.frames("NEW")
        self.finished_movie("CLIP1")
        write(self.out / "CLIP1.MOV", "movie")
        write(self.out / self.log, "older log")
        known = self.export_ends("sequence", ["NEW", "CLIP1"], [self.out / "NEW"])
        for name in ("HDRMOVaa", "HDR_script.command", "TIFCLEAN", "TIF_CLEAN.command", "enfuse_average.command"):
            write(self.tmp / name, "of another run")
        before = tree(self.root)
        for value in (None, "", "movie", "Sequence", "sequence "):
            with self.subTest(value=value):
                variables = {**known, "MLVAPP_EXPORT_KIND": value}
                if value is None:
                    del variables["MLVAPP_EXPORT_KIND"]
                code, output = self.run_script(variables)
                self.assert_unchanged(before, self.root)
                self.assertEqual((1, 1), (code, output.count("\n")), output)


@unittest.skipUnless(sys.platform.startswith("linux"), "runs the macOS scripts with GNU tools and stubs, on Linux only")
class HdrMovRows(BranchRows, RefusalRow, ScriptCase):
    script = "HDR_MOV.command"
    workers = "HDR_script*.command"
    log = "HDRMOV_LOG.txt"
    leftover = "HDRMOVaa"
    prefix = "HDR_"
    worker_without_a_folder = False
    asks = "fps.command"
    programs = ("usr-local-bin/brew", HUGIN, "usr-local-bin/exiftool")

    # As on master.
    def test_the_folder_of_the_originals_is_left_alone(self):
        kept = [self.frames("HDR_ORIGINALS"), self.frames("HDR_ORIGINALS_2")]
        before = tree(*kept)
        self.run_without_a_folder(self.export_ends("sequence", ["HDR_ORIGINALS", "HDR_ORIGINALS_2"], kept))
        self.assert_unchanged(before, *kept)
        self.assertIn(f"because of its name, its files are kept: {shell_path(kept[0])}", self.read_log().splitlines()[-3])

    def cancel(self):
        """Presses C in the window of progress_bar.command. Its loop ends when the lists of the scripts are gone."""
        self.program(self.root / "stubs" / "sleep", "#!/bin/bash\nexec /bin/sleep 0.1\n")
        output = self.bash([shell_path(self.tmp / "progress_bar.command")], {}, self.root / "home", keys=b"C")[1]
        self.assertIn("ALL PROCESSES ARE CANCELLED!", self.read_log(), output)

    def test_cancel_moves_no_movie_after_a_tiff_export(self):
        new = self.frames("NEW")
        unrelated = self.out / shell_path(new)[1:] / "keep.MOV"
        write(unrelated, "unrelated")
        self.launch(self.export_ends("sequence", ["NEW"], [new]))
        self.assertEqual([shell_path(new)], (self.tmp / "HDRMOVaa").read_text(encoding="utf-8").split())
        self.cancel()
        self.assert_holds(unrelated, "unrelated")
        self.assertFalse((self.out / "keep.MOV").exists())

    # CLIP1 is in its folder when the key is pressed, CLIP2 is not yet. Another export has ended in the meantime.
    def test_cancel_moves_only_the_movie_that_this_run_has_put_into_a_folder(self):
        for name in ("CLIP1", "CLIP2"):
            write(self.out / f"{name}.MOV", f"movie of {name}")
        write(self.out / "CLIP1" / "OTHER.MOV", "older movie")
        write(self.out / "CLIP2" / "CLIP2.MOV", "older movie")
        self.launch(self.export_ends("plain", ["CLIP1", "CLIP2"]))
        (self.out / "CLIP1.MOV").rename(self.out / "CLIP1" / "CLIP1.MOV")
        first, second = self.out, self.root / "second"
        write(second / "CLIP1" / "CLIP1.MOV", "movie of another export")
        before = tree(second)
        self.set_output(second)
        self.export_ends("plain", ["CLIP1"])
        self.out = first
        self.cancel()
        self.assert_unchanged(before, second)
        self.assert_holds(self.out / "CLIP1.MOV", "movie of CLIP1")
        self.assert_holds(self.out / "CLIP1" / "OTHER.MOV", "older movie")
        self.assert_holds(self.out / "CLIP2.MOV", "movie of CLIP2")
        self.assert_holds(self.out / "CLIP2" / "CLIP2.MOV", "older movie")


@unittest.skipUnless(sys.platform.startswith("linux"), "runs the macOS scripts with GNU tools and stubs, on Linux only")
class TifCleanRows(BranchRows, RefusalRow, ScriptCase):
    script = "TIF_CLEAN.command"
    workers = "TIF_CLEAN.command"
    log = "TIFCLEAN_LOG.txt"
    leftover = "TIFCLEAN"
    asks = "TIF_CLEAN.command"
    programs = ("stubs/brew", HUGIN, "stubs/exiftool")

    # Two movies with one base name share a folder. ffmpeg would ask before it replaces the result of the first pass.
    def test_a_folder_with_two_movies_is_encoded_once(self):
        self.encoded_once("CLIP1.avi", "CLIP1.mp4")

    # A disk of macOS usually ignores case, so CLIP1 and clip1 are one folder there. A link gives one folder two names here.
    def test_a_folder_with_two_names_is_encoded_once(self):
        (self.out / "CLIP1").mkdir()
        self.make_link(self.out / "CLIP1", self.out / "CLIP2")
        self.encoded_once("CLIP1.avi", "CLIP2.mp4")

    def encoded_once(self, *movies):
        for movie in movies:
            write(self.out / movie, "movie")
        self.program(self.app / "ffmpeg", FFMPEG.replace('*) echo "made', '*) echo "$last" >> "@T@/encoded" ; echo "made'))
        self.run_all(self.export_ends("plain", ["CLIP1"]))
        self.assert_worked_on(self.out / "CLIP1")
        self.assert_holds(self.root / "encoded", "../CLIP1.mov\n")

    # The list of clips is the one of the later export. The movie was not put into the folder by this script.
    def test_an_older_movie_in_a_tiff_folder_stays_there(self):
        new = self.frames("NEW")
        write(new / "CLIP9.MOV", "older movie")
        first = self.export_ends("sequence", ["NEW"], [new])
        self.export_ends("plain", ["CLIP9"])
        self.run_all(first)
        self.assertFalse((self.out / "CLIP9.MOV").exists())
        self.assert_holds(new / "CLIP9.MOV", "older movie")
        self.assert_worked_on(new)


@unittest.skipUnless(sys.platform.startswith("linux"), "runs the macOS scripts with GNU tools and stubs, on Linux only")
class EnfuseAverageRows(RefusalRow, ScriptCase):
    script = "enfuse_average.command"
    workers = "enfuse_average.command"
    log = "none.txt"
    leftover = "enfuse_average.command"
    asks = "enfuse_average.command"
    programs = ("usr-local-bin/brew", HUGIN)

    def test_a_folder_name_with_a_line_break_is_named(self):
        variables = self.export_ends("sequence", ["NEW"], [self.frames("NEW")])
        message = "not processed because of a line break in its name, its files are kept: /out/line break"
        variables["MLVAPP_TIFF_FOLDERS"] += "\n" + message
        self.assertIn(message, self.run_all(variables).splitlines())
        self.assert_holds(self.out / "NEW.tiff", "enfused\n")

    def test_a_worker_ignores_the_variables_it_is_started_with(self):
        older = self.frames("OLD1")
        new = self.frames("MY CLIP.1")
        before = tree(older)
        self.launch(self.export_ends("sequence", ["MY CLIP.1"], [new]))
        self.run_workers({"MLVAPP_EXPORT_KIND": "plain", "MLVAPP_TIFF_FOLDERS": shell_path(older)})
        self.assert_unchanged(before, older)
        self.assert_holds(self.out / "MY CLIP.1.tiff", "enfused\n")

    def setUp(self):
        super().setUp()
        write(self.root / "usr-local-bin" / "brew", "")

    def test_a_tiff_export_is_averaged_when_a_plain_export_follows_before_its_script_runs(self):
        older = self.frames("CLIP3")
        write(self.out / "CLIP3.tiff", "older average")
        new = self.frames("NEW")
        first = self.export_ends("sequence", ["NEW"], [new])
        self.export_ends("plain", ["CLIP3"])
        kept = [older, self.out / "CLIP3.tiff", self.handoff]
        before = tree(*kept)
        self.run_all(first)
        self.assert_unchanged(before, *kept)
        self.assert_holds(self.out / "NEW.tiff", "enfused\n")

    def test_a_tiff_export_is_averaged_when_a_later_export_goes_to_another_folder(self):
        variables = self.export_ends("sequence", ["NEW"], [self.frames("NEW")])
        another = self.a_later_export_goes_to_another_folder()
        before = tree(another)
        self.run_all(variables)
        self.assert_unchanged(before, another)
        self.assert_holds(self.out / "NEW.tiff", "enfused\n")

    def test_other_exports_change_no_file(self):
        older = self.frames("CLIP1")
        write(self.out / "CLIP1.tiff", "older average")
        kept = [older, self.out / "CLIP1.tiff"]
        before = tree(*kept)
        for kind in ("plain", "sequence"):
            with self.subTest(kind=kind):
                self.run_all(self.export_ends(kind, ["CLIP1"]))
                self.assert_unchanged(before, *kept)


if __name__ == "__main__":
    unittest.main()
