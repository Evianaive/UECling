"""Resolve the authoring folder separately from the stable UE script module name."""

import codecs
import os
import stat
from pathlib import Path, PureWindowsPath


def is_junction(entry):
    """Path and scandir.DirEntry added is_junction in Python 3.12."""
    check = getattr(entry, "is_junction", None)
    if check is not None:
        return check()
    if os.name != "nt":
        return False
    try:
        # On the UE 5.8 Python, DirEntry reuses the directory listing here.
        return entry.stat(follow_symlinks=False).st_reparse_tag == stat.IO_REPARSE_TAG_MOUNT_POINT
    except FileNotFoundError:
        # A script source directory may not have been created yet.
        return False


def _project_setting(project):
    # The Editor passes its effective setting explicitly. Standalone tools
    # have only the project's checked-in config, not the UE config hierarchy.
    path = project / "Config/DefaultCling.ini"
    if not path.is_file():
        return "Scripts"
    data = path.read_bytes()
    encoding = "utf-16" if data.startswith((codecs.BOM_UTF16_LE, codecs.BOM_UTF16_BE)) else "utf-8-sig"
    section = False
    value = "Scripts"
    for line in data.decode(encoding).splitlines():
        line = line.strip()
        if line.startswith("["):
            section = line.casefold() == "[/script/clingruntime.clingsetting]"
        elif section:
            key, sep, text = line.partition("=")
            if sep and key.strip().casefold() == "scriptsourcedirectory":
                value = text.strip()
                if value.startswith('"') and value.endswith('"'):
                    value = value[1:-1].replace("\\\\", "\\")
    return value


def source_folder(project, override=None):
    """Return a project-relative Path. Never stage or discover an unintended tree."""
    name = str(override if override is not None else _project_setting(project)).strip().replace("\\", "/")
    parts = name.removesuffix("/").split("/")
    if (PureWindowsPath(name).root or any(c in name for c in ':*?"<>|\r\n\0')
            or any(not p or p.endswith((".", " ")) for p in parts)
            or parts[0].casefold() in {"saved", "intermediate", "binaries"}):
        raise ValueError(f"Invalid project-relative Script Source Directory: {name!r}")
    current = project
    for part in parts:
        current /= part
        if current.is_symlink() or is_junction(current):
            raise ValueError(f"Link in Script Source Directory: {current}")
    if not current.resolve().is_relative_to(project.resolve()):
        raise ValueError(f"Script Source Directory outside the project: {name}")
    return Path(*parts)
