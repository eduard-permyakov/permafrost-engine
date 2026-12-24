"""Lines of the source files of scripts.

Permafrost Engine: the engine reads the files, and none is kept here, as a
session would be saved with it.
"""

from _pf_embed import read_source

__all__ = ["getline", "getlines"]


def getlines(filename, module_globals=None):
    """The lines of a source file, none if there is no such file."""
    if not filename or filename[0] == '<':
        return []
    text = read_source(filename)
    return text.splitlines(True) if text else []


def getline(filename, lineno, module_globals=None):
    """A line of a source file, '' if there is none."""
    lines = getlines(filename)
    return lines[lineno - 1] if 1 <= lineno <= len(lines) else ''
