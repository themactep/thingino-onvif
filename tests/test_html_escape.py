#!/usr/bin/env python3
"""html_escape() returns 0 when it escapes, and keeps a string that fits.

The function is taken from src/utils.c as it is and compiled into a small
harness with AddressSanitizer and UndefinedBehaviorSanitizer (a report of
either ends the run with an error). The harness checks the return value and
the result for an ordinary string, a string whose escaped form fills the
buffer exactly, one that just fits without escapes, and one too long to
escape (left as it was, -1).
"""

from __future__ import annotations

import re
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]


def html_escape_source() -> str:
    text = (ROOT / "src" / "utils.c").read_text()
    m = re.search(r"^int html_escape\(char \*url, int max_len\)\n\{.*?^\}", text, re.S | re.M)
    if not m:
        raise AssertionError("html_escape() not found in src/utils.c")
    return m.group(0)


HARNESS = r'''
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

%s

static int failures;

static void check(const char *in, int max_len, int want_ret, const char *want)
{
    char *buf = malloc(max_len);
    snprintf(buf, max_len, "%%s", in);
    int ret = html_escape(buf, max_len);
    if (ret != want_ret || strcmp(buf, want) != 0) {
        fprintf(stderr, "html_escape(\"%%s\", %%d): returned %%d, gave \"%%s\"; want %%d, \"%%s\"\n",
                in, max_len, ret, buf, want_ret, want);
        failures++;
    }
    free(buf);
}

int main(void)
{
    /* ordinary */
    check("rtsp://cam/ch0?a=1&b=2", 64, 0, "rtsp://cam/ch0?a=1&amp;b=2");
    check("<\"'>", 64, 0, "&lt;&quot;&#39;&gt;");
    /* 27 characters, no escape, in 28 bytes: fits exactly */
    check("abcdefghijklmnopqrstuvwxyz0", 28, 0, "abcdefghijklmnopqrstuvwxyz0");
    /* 20 characters plus "&" -> 24 characters in 25 bytes: fits exactly */
    check("abcdefghijklmnopqrs&", 25, 0, "abcdefghijklmnopqrs&amp;");
    /* one byte short: left as it was */
    check("abcdefghijklmnopqrs&", 24, -1, "abcdefghijklmnopqrs&");
    return failures != 0;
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
class HtmlEscapeTest(unittest.TestCase):
    def test_return_value_and_full_buffer(self):
        with tempfile.TemporaryDirectory() as d:
            src, exe = Path(d) / "t.c", Path(d) / "t"
            src.write_text(HARNESS % html_escape_source())
            flags = ["-std=c99", "-g", *SANITIZE, "-fno-omit-frame-pointer"]
            subprocess.run(["cc", *flags, str(src), "-o", str(exe)], check=True)
            r = subprocess.run([str(exe)], capture_output=True, text=True,
                               env={"ASAN_OPTIONS": "detect_leaks=0", "PATH": "/usr/bin:/bin"})
            self.assertEqual(r.returncode, 0, r.stderr[-2000:])


if __name__ == "__main__":
    unittest.main()
