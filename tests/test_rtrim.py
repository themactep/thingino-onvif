#!/usr/bin/env python3
"""rtrim() stops at the start of the string.

The function is taken from src/utils.c as it is and compiled into a small
harness with AddressSanitizer and UndefinedBehaviorSanitizer (a report of
either ends the run with an error), so a read or write before the buffer
fails the test; the cases are the blank lines cat() hands it (a template line whose
placeholder was replaced by nothing) and ordinary ones.
"""

from __future__ import annotations

import re
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]


def rtrim_source() -> str:
    text = (ROOT / "src" / "utils.c").read_text()
    m = re.search(r"^char \*rtrim\(char \*s\)\n\{.*?^\}", text, re.S | re.M)
    if not m:
        raise AssertionError("rtrim() not found in src/utils.c")
    return m.group(0)


HARNESS = r'''
#include <assert.h>
#include <ctype.h>
#include <stdlib.h>
#include <string.h>

%s

static void check(const char *in, const char *want)
{
    /* exactly the string's bytes on the heap, so ASan sees the edges */
    size_t n = strlen(in) + 1;
    char *buf = malloc(n);
    memcpy(buf, in, n);
    assert(strcmp(rtrim(buf), want) == 0);
    free(buf);
}

int main(void)
{
    check("", "");
    check("\n", "");
    check(" \t\r\n", "");
    check("a", "a");
    check("abc  \n", "abc");
    check("  lead and trail \t", "  lead and trail");
    return 0;
}
'''


SANITIZE = ["-fsanitize=address,undefined", "-fno-sanitize-recover=all"]


def sanitizers_available() -> bool:
    """A compiler with the AddressSanitizer and UBSan runtimes (not every
    toolchain has them, musl's gcc for one)."""
    if not shutil.which("cc"):
        return False
    with tempfile.TemporaryDirectory() as d:
        src = Path(d) / "probe.c"
        src.write_text("int main(void) { return 0; }\n")
        r = subprocess.run(["cc", *SANITIZE, str(src), "-o", str(Path(d) / "probe")], capture_output=True)
        return r.returncode == 0


@unittest.skipUnless(sanitizers_available(), "no C compiler with the AddressSanitizer and UBSan runtimes")
class RtrimTest(unittest.TestCase):
    def test_blank_and_ordinary_lines(self):
        with tempfile.TemporaryDirectory() as d:
            src, exe = Path(d) / "t.c", Path(d) / "t"
            src.write_text(HARNESS % rtrim_source())
            flags = ["-std=c99", "-Wall", "-Wextra", "-Werror", "-g", *SANITIZE, "-fno-omit-frame-pointer"]
            subprocess.run(["cc", *flags, str(src), "-o", str(exe)], check=True)
            r = subprocess.run([str(exe)], capture_output=True, text=True,
                               env={"ASAN_OPTIONS": "detect_leaks=0", "PATH": "/usr/bin:/bin"})
            self.assertEqual(r.returncode, 0, r.stderr[-2000:])


if __name__ == "__main__":
    unittest.main()
