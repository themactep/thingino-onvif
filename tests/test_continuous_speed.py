#!/usr/bin/env python3
"""Regression tests for the velocity ContinuousMove passes to the *_speed commands."""

from __future__ import annotations

import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]


class ContinuousSpeedTest(unittest.TestCase):
    def test_speed_is_the_clamped_velocity_with_the_machine_sign(self):
        source = r'''
#include <assert.h>
#include "ptz_service.h"

int main(void) {
    assert(ptz_continuous_speed(0.5, 180.0) == 0.5);
    assert(ptz_continuous_speed(-0.3, -180.0) == -0.3);
    /* an inverted axis or reverse flips the machine value: the sign follows it */
    assert(ptz_continuous_speed(0.5, -180.0) == -0.5);
    assert(ptz_continuous_speed(-0.3, 180.0) == 0.3);
    /* the generic velocity space is -1..1 */
    assert(ptz_continuous_speed(1.5, 4000.0) == 1.0);
    assert(ptz_continuous_speed(-2.0, -90.0) == -1.0);
    /* no machine motion on the axis: no speed */
    assert(ptz_continuous_speed(0.7, 0.0) == 0.0);
    assert(ptz_continuous_speed(0.0, 0.0) == 0.0);
    return 0;
}
'''
        with tempfile.TemporaryDirectory() as directory:
            source_path = Path(directory) / "test.c"
            binary_path = Path(directory) / "test"
            source_path.write_text(source)
            subprocess.run(
                ["cc", "-std=c99", "-Wall", "-Wextra", "-Werror", "-Isrc", source_path, "-o", binary_path],
                cwd=ROOT,
                check=True,
            )
            subprocess.run([binary_path], check=True)

    def test_every_speed_key_is_read_and_freed(self):
        conf = (ROOT / "src" / "conf.c").read_text()
        for key in ("move_x_speed", "move_y_speed", "move_both_speed"):
            with self.subTest(key=key):
                self.assertIn(f'get_string_from_json(&(service_ctx.ptz_node.{key}), value, "{key}")', conf)
                self.assertIn(f"free(service_ctx.ptz_node.{key});", conf)


if __name__ == "__main__":
    unittest.main()
