"""Make ``latency_probe`` importable from this folder, frozen or from source.

The measurement core is not installed into any environment: ``tools/latency-probe``
is a source tree whose package is run with ``PYTHONPATH`` pointing at it (its own
README says so).  This module gives the tool the same reach without asking the user
to set an environment variable.

Two layouts exist and both are handled:

* **frozen** -- PyInstaller's one-dir bundle ships ``latency_probe`` as a collected
  subpackage next to the exe, so it is already importable and nothing is done;
* **from source** -- ``tools/latency-tool/bootstrap.py`` walks up to the repository
  root (the folder holding ``tools/latency-probe``) and prepends
  ``tools/latency-probe`` to ``sys.path``.

Nothing here reads, writes or changes anything under ``tools/latency-probe``.
"""

from __future__ import annotations

import os
import sys

MARKER = os.path.join("tools", "latency-probe", "latency_probe", "__init__.py")


def _candidate_roots() -> list[str]:
    here = os.path.dirname(os.path.abspath(__file__))
    roots = [here]
    # Walk up a few levels: <root>\tools\latency-tool -> <root>.
    node = here
    for _ in range(4):
        node = os.path.dirname(node)
        if node and node not in roots:
            roots.append(node)
    if getattr(sys, "frozen", False):
        roots.append(os.path.dirname(os.path.abspath(sys.executable)))
    roots.append(os.getcwd())
    env = os.environ.get("LATENCY_PROBE_PATH")
    if env:
        roots.append(env)
    return roots


def probe_path() -> str:
    """The directory that must be on ``sys.path`` for ``import latency_probe``."""
    for root in _candidate_roots():
        candidate = os.path.join(root, "tools", "latency-probe")
        if os.path.isfile(os.path.join(candidate, "latency_probe", "__init__.py")):
            return candidate
        # The folder may itself be tools/latency-probe.
        if os.path.isfile(os.path.join(root, "latency_probe", "__init__.py")):
            return root
    return ""


def install() -> str:
    """Put the measurement core on ``sys.path`` and import it.  Returns its path."""
    try:
        import latency_probe  # noqa: F401
        return os.path.dirname(os.path.dirname(os.path.abspath(latency_probe.__file__)))
    except ImportError:
        pass
    found = probe_path()
    if found and found not in sys.path:
        sys.path.insert(0, found)
    import latency_probe  # noqa: F401  (raises if the tree is missing)
    return found
