#!/usr/bin/env python3
"""b64_decode() gives a length of 0 when the decoder fails.

The WS-Security digest decodes the UsernameToken's Nonce with b64_decode()
before the password is checked, and uses the length it returns to copy the
nonce. b64_decode() ignored the decoder's result: mbedTLS leaves the length
unset for an input that is not base64, so it came back as whatever was on the
stack, and libtomcrypt leaves it at the buffer size; on the wolfSSL path the
decoder was given an unset buffer size.

The function is taken from src/utils.c as it is and compiled into a small
harness with each crypto library found on the host: mbedTLS (-lmbedcrypto),
wolfSSL (-lwolfssl) and libtomcrypt (the copy build.sh leaves in local/, or
the system's). For a valid nonce, two that are not base64 and one too long
for the 128-byte buffer, the harness asks the library's own decoder whether
the input decodes, and checks that b64_decode() gives the same bytes and
length when it does and a length of 0 when it does not (the libraries differ
on which inputs they refuse; each must refuse at least one). Where the
compiler has them, -ftrivial-auto-var-init=pattern makes an unset local a
fixed non-zero pattern, so an unset length shows every time, and ASan and
UBSan are on. A library that is not on the host is skipped.
"""

from __future__ import annotations

import re
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]


def b64_decode_source() -> str:
    text = (ROOT / "src" / "utils.c").read_text()
    m = re.search(r"^void b64_decode\(unsigned char \*input, .*?\n\{.*?^\}", text, re.S | re.M)
    if not m:
        raise AssertionError("b64_decode() not found in src/utils.c")
    return m.group(0)


HEADERS = r'''
#include <stdio.h>
#include <string.h>
#if defined(HAVE_WOLFSSL)
#include <wolfssl/options.h>
#include <wolfssl/wolfcrypt/coding.h>
static int raw_decode(const char *in, unsigned char *out, unsigned long *len)
{
    word32 l = (word32) *len;
    int ok = Base64_Decode((const byte *) in, (word32) strlen(in), out, &l) == 0;
    *len = l;
    return ok;
}
#elif defined(HAVE_MBEDTLS)
#include <mbedtls/base64.h>
static int raw_decode(const char *in, unsigned char *out, unsigned long *len)
{
    size_t l = 0;
    int ok = mbedtls_base64_decode(out, *len, &l, (const unsigned char *) in, strlen(in)) == 0;
    *len = l;
    return ok;
}
#else
#include <tomcrypt.h>
static int raw_decode(const char *in, unsigned char *out, unsigned long *len)
{
    return base64_decode(in, strlen(in), out, len) == CRYPT_OK;
}
#endif
'''

PROBE = HEADERS + r'''
int main(void)
{
    unsigned char out[8];
    unsigned long len = sizeof(out);
    return raw_decode("AAAA", out, &len) && len == 3 ? 0 : 1;
}
'''

HARNESS = HEADERS + r'''
%s

static int failures, refused;

static void check(const char *in)
{
    unsigned char want[128], got[128];
    unsigned long want_len = sizeof(want), got_len = sizeof(got);

    memset(want, 0, sizeof(want));
    memset(got, 0, sizeof(got));
    if (!raw_decode(in, want, &want_len)) {
        want_len = 0;
        refused++;
    }
    b64_decode((unsigned char *) in, (unsigned int) strlen(in), got, &got_len);
    if (got_len != want_len || memcmp(got, want, want_len) != 0) {
        fprintf(stderr, "b64_decode(\"%%.40s\"): length %%lu, want %%lu\n", in, got_len, want_len);
        failures++;
    }
}

int main(void)
{
    char longer[256];

    /* a 16-byte nonce, as clients send */
    check("AAECAwQFBgcICQoLDA0ODw==");
    /* not base64: one character left over, and a character outside the alphabet */
    check("AAECA");
    check("AA!AAAAA");
    /* 200 base64 characters decode to 150 bytes, more than the 128-byte buffer */
    memset(longer, 'A', 200);
    longer[200] = '\0';
    check(longer);
    if (refused == 0) {
        fprintf(stderr, "the library refused none of the inputs\n");
        failures++;
    }
    return failures != 0;
}
'''


def compiler_flags(cc: str) -> list[str]:
    """-ftrivial-auto-var-init=pattern, and ASan and UBSan, where the compiler has them."""
    flags = []
    with tempfile.TemporaryDirectory() as d:
        src = Path(d) / "probe.c"
        src.write_text("int main(void) { return 0; }\n")
        for extra in (["-ftrivial-auto-var-init=pattern"], ["-fsanitize=address,undefined", "-fno-sanitize-recover=all"]):
            r = subprocess.run([cc, *extra, str(src), "-o", str(Path(d) / "probe")], capture_output=True)
            if r.returncode == 0:
                flags += extra
    return flags


def libraries() -> dict[str, tuple[list[str], list[str]]]:
    """Each crypto library b64_decode() supports: (compile flags, link flags)."""
    local = ROOT / "local"
    if (local / "lib" / "libtomcrypt.a").exists() and (local / "include" / "tomcrypt.h").exists():
        tomcrypt = ([f"-I{local / 'include'}"], [str(local / "lib" / "libtomcrypt.a")])
    else:
        tomcrypt = ([], ["-ltomcrypt"])
    return {"libtomcrypt": tomcrypt,
            "mbedtls": (["-DHAVE_MBEDTLS"], ["-lmbedcrypto"]),
            "wolfssl": (["-DHAVE_WOLFSSL"], ["-lwolfssl"])}


def run(cmd, **kw):
    return subprocess.run(cmd, capture_output=True, text=True, **kw)


@unittest.skipUnless(shutil.which("cc"), "no C compiler")
class B64DecodeTest(unittest.TestCase):
    def test_decode_error_gives_zero_length(self):
        flags = ["-std=c99", "-g", *compiler_flags("cc")]
        env = {"ASAN_OPTIONS": "detect_leaks=0", "PATH": "/usr/bin:/bin"}
        for name, (cflags, ldflags) in libraries().items():
            with self.subTest(library=name), tempfile.TemporaryDirectory() as d:
                probe, exe = Path(d) / "probe.c", Path(d) / "probe"
                probe.write_text(PROBE)
                if run(["cc", "-std=c99", *cflags, str(probe), "-o", str(exe), *ldflags]).returncode != 0 \
                        or run([str(exe)]).returncode != 0:
                    self.skipTest(f"{name} is not on this host")
                src, exe = Path(d) / "t.c", Path(d) / "t"
                src.write_text(HARNESS % b64_decode_source())
                r = run(["cc", *flags, *cflags, str(src), "-o", str(exe), *ldflags])
                self.assertEqual(r.returncode, 0, f"the harness does not build with {name}:\n{r.stderr[-2000:]}")
                r = run([str(exe)], env=env)
                self.assertEqual(r.returncode, 0, r.stderr[-2000:])


if __name__ == "__main__":
    unittest.main()
