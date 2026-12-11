#!/usr/bin/env python3
"""A scope entry that stops at its category is completed from the device.

src/scopes.c is compiled into a small harness (with AddressSanitizer and
UndefinedBehaviorSanitizer where the compiler has them) and run against an
os-release file the test writes: "onvif://www.onvif.org/name" gets the host
name, "onvif://www.onvif.org/hardware" the IMAGE_ID; every other entry, and a
value the device does not have, is left as it is.
"""

from __future__ import annotations

import re
import shutil
import socket
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
SANITIZE = ["-fsanitize=address,undefined", "-fno-sanitize-recover=all"]

HARNESS = r"""
#include <stdio.h>
#include "scopes.h"

int main(int argc, char **argv)
{
    char out[256];
    size_t outlen = argc > 3 ? (size_t) atoi(argv[3]) : sizeof(out);
    if (scope_fill_bare(argv[1], argv[2], out, outlen))
        printf("%s\n", out);
    else
        printf("=\n");
    return 0;
}
"""


def sanitizers_available() -> bool:
    with tempfile.TemporaryDirectory() as d:
        src = Path(d) / "probe.c"
        src.write_text("int main(void) { return 0; }\n")
        r = subprocess.run(["cc", *SANITIZE, str(src), "-o", str(Path(d) / "probe")], capture_output=True)
        return r.returncode == 0


def unreserved(s: str) -> str:
    return re.sub(r"[^A-Za-z0-9._~-]", "_", s)


@unittest.skipUnless(shutil.which("cc"), "no C compiler")
class ScopeFillTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.dir = tempfile.TemporaryDirectory()
        d = Path(cls.dir.name)
        (d / "main.c").write_text("#include <stdlib.h>\n" + HARNESS)
        flags = SANITIZE if sanitizers_available() else []
        subprocess.run(["cc", *flags, "-Wall", "-Wextra", "-Werror", "-I", str(ROOT / "src"), str(d / "main.c"),
                        str(ROOT / "src" / "scopes.c"), "-o", str(d / "fill")], check=True)
        cls.fill = d / "fill"
        cls.osr = d / "os-release"
        cls.osr.write_text('NAME="Thingino"\nIMAGE_ID=wyze_cam4_t41nq_os04d10\nIMAGE_NAME="Wyze Cam 4"\n')

    @classmethod
    def tearDownClass(cls):
        cls.dir.cleanup()

    def run_fill(self, scope: str, osr: Path | None = None, outlen: int | None = None) -> str:
        args = [str(self.fill), scope, str(osr or self.osr)] + ([str(outlen)] if outlen else [])
        return subprocess.run(args, check=True, capture_output=True, text=True).stdout.strip()

    def test_bare_name_gets_the_host_name(self):
        want = "onvif://www.onvif.org/name/" + unreserved(socket.gethostname())
        self.assertEqual(self.run_fill("onvif://www.onvif.org/name"), want)
        self.assertEqual(self.run_fill("onvif://www.onvif.org/name/"), want)

    def test_bare_hardware_gets_the_image_id(self):
        self.assertEqual(self.run_fill("onvif://www.onvif.org/hardware"),
                         "onvif://www.onvif.org/hardware/wyze_cam4_t41nq_os04d10")

    def test_quoted_value_and_unsafe_characters(self):
        with tempfile.TemporaryDirectory() as d:
            osr = Path(d) / "os-release"
            osr.write_text('IMAGE_ID="cam a/b&<c>"\n')
            self.assertEqual(self.run_fill("onvif://www.onvif.org/hardware", osr),
                             "onvif://www.onvif.org/hardware/cam_a_b__c_")

    def test_entries_with_a_value_or_another_category_stay(self):
        for scope in ("onvif://www.onvif.org/name/Front", "onvif://www.onvif.org/hardware/T31",
                      "onvif://www.onvif.org/Profile/Streaming", "onvif://www.onvif.org/location",
                      "onvif://www.onvif.org/names", "onvif://www.onvif.org/hardwarex",
                      "onvif://www.onvif.org/", "http://example.com/name", ""):
            self.assertEqual(self.run_fill(scope), "=", scope)

    def test_a_value_the_device_lacks_leaves_the_entry(self):
        with tempfile.TemporaryDirectory() as d:
            osr = Path(d) / "os-release"
            osr.write_text("IMAGE_NAME=x\nIMAGE_IDX=y\n")
            self.assertEqual(self.run_fill("onvif://www.onvif.org/hardware", osr), "=")
            self.assertEqual(self.run_fill("onvif://www.onvif.org/hardware", Path(d) / "missing"), "=")
            osr.write_text('IMAGE_ID=""\n')
            self.assertEqual(self.run_fill("onvif://www.onvif.org/hardware", osr), "=")

    def test_too_small_a_buffer_leaves_the_entry(self):
        self.assertEqual(self.run_fill("onvif://www.onvif.org/hardware", outlen=20), "=")


if __name__ == "__main__":
    unittest.main()
