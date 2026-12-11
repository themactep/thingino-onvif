"""Optional: resolve a camera name to its current address through an external command.

The command, named by $ONVIFCHECK_CAM (nothing is looked up without it), is run
as `CMD info NAME`. It prints `target: <name>@<address>` and `mac: <colon-separated MAC>` lines on
stdout, "unknown camera" on stderr for a name it does not know, and exits
non-zero when it knows the name but cannot reach the camera. Such a tool can
check the MAC behind a cached address and find a camera again when DHCP moved
it, so a run never reaches whatever now holds an old address. Standard library
only; tools/relaylog.py uses it too.

Without the command, callers fall back to their own lookup (onvifcheck's
--fleet file) or treat the target as a host name.
"""
from __future__ import annotations

import os
import re
import subprocess
import sys

class CamLookupError(Exception):
    """cam knows the name but could not reach or find the unit."""


def cam_command() -> str | None:
    for c in (os.environ.get("ONVIFCHECK_CAM"),):
        if c and os.path.isfile(c) and os.access(c, os.X_OK):
            return c
    return None


def cam_lookup(name: str, timeout: float = 180.0) -> tuple[str, str | None, str] | None:
    """-> (ip, mac, unit name), from `cam info NAME`.

    None when cam is not installed or does not know the name (the caller then
    treats the target as a host name or uses its own fleet file). Raises
    CamLookupError when cam knows the unit but cannot reach it. cam's own notes
    (a move, a rediscovery) are passed on to stderr.
    """
    cam = cam_command()
    if cam is None:
        return None
    try:
        p = subprocess.run([cam, "info", name], capture_output=True, text=True, timeout=timeout)
    except subprocess.TimeoutExpired:
        raise CamLookupError(f"cam info {name} timed out after {timeout:.0f} s") from None
    err = p.stderr.strip()
    if "unknown camera" in err:
        return None
    if "is ambiguous" in err:
        raise CamLookupError(err.splitlines()[-1])
    for line in err.splitlines():
        sys.stderr.write(line + "\n")
    target = re.search(r"^target:\s*(\S+)@(\S+)\s*$", p.stdout, re.M)
    if p.returncode != 0 or not target:
        raise CamLookupError(f"cam could not reach {name} (cam info exit status {p.returncode})")
    mac = re.search(r"^mac:\s*([0-9A-Fa-f:]{17})\s*$", p.stdout, re.M)
    return target[2], (mac[1].lower() if mac else None), target[1]
