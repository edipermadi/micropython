# help('modules') on the Tab5: after the built-in and frozen modules (which
# the core lists), the modules that can be imported from the filesystems on
# sys.path, ie the microSD card (mounted at /) and its /lib.

import os
import sys

# As MICROPY_PY_BUILTINS_HELP_NUM_COLUMNS and _COLUMN_WIDTH, so the lists
# line up with the core's.
_COLS = 4
_WIDTH = 18
_DIR = 0x4000
_SKIP = ("boot", "main")  # run at start up, not imported


def _identifier(name):
    if not name or name[0].isdigit():
        return False
    for c in name:
        if not (c.isalpha() or c.isdigit() or c == "_"):
            return False
    return True


def _exists(path):
    try:
        os.stat(path)
        return True
    except OSError:
        return False


def _names(path):
    # What "import name" could find in the directory path: name.py,
    # name.mpy, and packages (name/ with an __init__.py or __init__.mpy).
    names = set()
    try:
        entries = os.ilistdir(path)
    except OSError:
        return names
    base = path.rstrip("/") + "/"
    for e in entries:
        name, kind = e[0], e[1]
        if kind == _DIR:
            if _identifier(name) and (
                _exists(base + name + "/__init__.py") or _exists(base + name + "/__init__.mpy")
            ):
                names.add(name)
            continue
        for ext in (".py", ".mpy"):
            if name.endswith(ext):
                stem = name[: -len(ext)]
                # "._x.py" files that macOS leaves on cards aren't modules.
                if _identifier(stem) and stem not in _SKIP:
                    names.add(stem)
    return names


def _columns(names):
    # Column-first, as the core prints its list.
    rows = (len(names) + _COLS - 1) // _COLS
    for i in range(rows):
        line = ""
        for j in range(i, len(names), rows):
            cell = names[j]
            if j + rows < len(names):
                gap = _WIDTH - len(cell)
                while gap < 1:
                    gap += _WIDTH
                cell += " " * gap
            line += cell
        print(line)


def modules():
    """Print the modules on the filesystems on sys.path, directory by directory."""
    cwd = os.getcwd()
    seen = []
    empty = []
    for entry in sys.path:
        if entry.startswith(".frozen"):
            continue  # the core lists those
        path = entry or cwd  # "" is the current directory
        if path in seen:
            continue
        seen.append(path)
        names = sorted(_names(path))
        if names:
            print("\nOn the filesystem, in %s:" % path)
            _columns(names)
        else:
            empty.append(path)
    if empty:
        print("\nNo modules in %s" % ", ".join(empty))
