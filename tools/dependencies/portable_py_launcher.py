"""The py.exe of a portable Python (CI-MQ-SELF-HOSTED-PYTHON-SETUP-1).

The archive that install-portable-tool.ps1 unpacks holds no py.exe, and tests and tools of this repository call
``py -3``. Run as a script, this file writes one beside the running python.exe, the way pip writes every console
script: pip's own launcher stub, a line that names the interpreter, and a zip with the program. The program is this
file again, stored as ``__main__.py``.

It knows one Python. A selector for any other version ends with 103, the code of the real launcher for "not found".
"""

import io
import os
import re
import subprocess
import sys
import zipfile
from pathlib import Path

_NO_WINDOW = getattr(subprocess, "CREATE_NO_WINDOW", 0) if os.name == "nt" else 0


def launch(arguments: list[str]) -> int:
    """Run the interpreter beside py.exe with ``arguments``, less a leading version selector."""
    if arguments and re.match(r"-(?:\d|V:|-list)", arguments[0]):
        version = f"-3.{sys.version_info.minor}"
        if arguments[0] not in ("-3", "-3-64", version, f"{version}-64"):
            print(f"py.exe (portable): only {version[1:]} is here, not {arguments[0]}", file=sys.stderr)
            return 103
        arguments = arguments[1:]
    # A child without a window gets the three standard streams only when they are named.
    return subprocess.call([sys.executable, *arguments], stdin=sys.stdin, stdout=sys.stdout, stderr=sys.stderr, creationflags=_NO_WINDOW)


def build() -> None:
    import pip

    stub = (Path(pip.__file__).parent / "_vendor" / "distlib" / "t64.exe").read_bytes()
    program = io.BytesIO()
    with zipfile.ZipFile(program, "w") as archive:
        archive.writestr("__main__.py", Path(__file__).read_text(encoding="utf-8"))
    with open(Path(sys.executable).with_name("py.exe"), "xb") as target:
        target.write(stub + f'#!"{sys.executable}" -I\n'.encode("utf-8") + program.getvalue())


if __name__ == "__main__":
    if Path(__file__).name == "__main__.py":
        sys.exit(launch(sys.argv[1:]))
    build()
