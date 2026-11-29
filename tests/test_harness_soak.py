# SPDX-License-Identifier: GPL-3.0-only
"""Exercise the complete harness soak and prove its behavior checks can fail."""
import os
import pathlib
import shutil
import subprocess
import sys
import tempfile
import unittest

ROOT = pathlib.Path(__file__).resolve().parents[1]
SANITIZE = ROOT / "tools/harness/sanitize.sh"
EXIT_MOD = "early-exit:1:tests/fixtures/harness-early-exit.c"


def sanitize(passes, env, *options):
    return subprocess.run(["sh", str(SANITIZE), "--passes", passes, *options, EXIT_MOD], cwd=ROOT,
                          env=env, capture_output=True, text=True, timeout=60)


class HarnessSoakTests(unittest.TestCase):
    def test_sanitize_rejects_incomplete_child_report(self):
        cc = shutil.which("clang")
        if not cc:
            self.skipTest("clang is required for the harness CLI")
        env = dict(os.environ, CC=cc)
        env.pop("AZ_TEST_CHILD_EXIT", None)
        clean = sanitize("plain", env)
        self.assertEqual(clean.returncode, 0, clean.stdout + clean.stderr)
        self.assertRegex(clean.stdout, r"early-exit \(plain\): (8|10) checks passed")
        for status in ("0", "1"):
            with self.subTest(status=status):
                # Both codes are legitimate only after the child reports its complete soak.
                result = sanitize("plain", dict(env, AZ_TEST_CHILD_EXIT=status))
                self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
                self.assertIn(f"exit status {status} before completing checks", result.stdout)
                self.assertNotIn("ALL SANITIZER GATES PASS", result.stdout)

    def test_sanitize_preserves_failed_functional_expectation(self):
        cc = shutil.which("clang")
        if not cc:
            self.skipTest("clang is required for the harness CLI")
        env = dict(os.environ, CC=cc)
        env.pop("AZ_TEST_CHILD_EXIT", None)
        env.pop("AZ_TEST_FUNCTIONAL_CONTROL", None)
        options = ("--scenarios", "tests/fixtures/harness-functional.c")
        absent = sanitize("plain", env, *options)
        self.assertEqual(absent.returncode, 0, absent.stdout + absent.stderr)
        self.assertRegex(absent.stdout, r"not measured: [^\n]*\bfunctional\b")
        passing = sanitize("plain", dict(env, AZ_TEST_FUNCTIONAL_CONTROL="pass"), *options)
        self.assertEqual(passing.returncode, 0, passing.stdout + passing.stderr)
        self.assertRegex(passing.stdout, r"early-exit \(plain\): (9|11) checks passed")
        for mode in ("fail-one", "fail-zero"):
            with self.subTest(mode=mode):
                result = sanitize("plain", dict(env, AZ_TEST_FUNCTIONAL_CONTROL=mode), *options)
                self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
                self.assertIn("CHECK functional FAIL scenario assertion", result.stdout)
                self.assertNotIn("ALL SANITIZER GATES PASS", result.stdout)

    def test_sanitize_requires_at_least_one_pass(self):
        for passes in ("", " , , ", "\t\n"):
            with self.subTest(passes=passes):
                result = sanitize(passes, os.environ)
                self.assertEqual(result.returncode, 2, result.stdout + result.stderr)
                self.assertIn("select at least one pass", result.stderr)
                self.assertNotIn("ALL SANITIZER GATES PASS", result.stdout)

    def test_sanitize_rejects_partially_instrumented_builds(self):
        cc = shutil.which("clang")
        if not cc:
            self.skipTest("clang is required for the sanitizer CLI")
        env = dict(os.environ, CC=cc)
        env.pop("AZ_TEST_CHILD_EXIT", None)
        clean = sanitize("plain,asan", env)
        self.assertEqual(clean.returncode, 0, clean.stdout + clean.stderr)
        self.assertRegex(clean.stdout, r"early-exit \(asan\): 8 checks passed")

        with tempfile.TemporaryDirectory() as directory:
            wrapper = pathlib.Path(directory) / "partial-cc"
            wrapper.write_text('''#!/bin/sh
change=0
for arg do
    [ "$arg" != "$AZ_TEST_SAN_SOURCE" ] || change=1
done
[ "$change" = 1 ] || exec "$AZ_TEST_REAL_CC" "$@"
for arg do
    shift
    case $arg in
        -fsanitize=address,undefined) set -- "$@" "-fsanitize=$AZ_TEST_SAN_KEEP" ;;
        -fno-sanitize-recover=undefined) ;;
        *) set -- "$@" "$arg" ;;
    esac
done
exec "$AZ_TEST_REAL_CC" "$@"
''')
            wrapper.chmod(0o700)
            for source, target in (("tests/fixtures/harness-early-exit.c", "early-exit.so"),
                                   (str(ROOT / "tools/harness/harness.c"), "harness.o")):
                for keep, missing in (("address", "__ubsan_handle_add_overflow"),
                                      ("undefined", "__asan_report_load1")):
                    with self.subTest(target=target, keep=keep):
                        result = sanitize("asan", dict(env, CC=str(wrapper), AZ_TEST_REAL_CC=cc,
                                                        AZ_TEST_SAN_SOURCE=source, AZ_TEST_SAN_KEEP=keep))
                        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
                        self.assertIn(f"{target} is not instrumented ({missing} not found)", result.stdout)
                        self.assertNotIn("ALL SANITIZER GATES PASS", result.stdout)

    def test_seeded_soaks_and_failure_controls(self):
        cc = shutil.which("cc")
        if not cc:
            self.skipTest("host compiler unavailable")
        with tempfile.TemporaryDirectory() as directory:
            root = pathlib.Path(directory)
            host = root / "soak"
            flags = ["-std=gnu11", "-O1", "-g", "-Wall", "-Wextra", "-Werror",
                     "-I" + str(ROOT / "include")]
            link = ["-pthread", "-lm"] + (["-ldl"] if sys.platform == "linux" else [])
            subprocess.run([cc, *flags, "-rdynamic", str(ROOT / "tests/fixtures/harness-soak.c"),
                            *link, "-o", str(host)], check=True, capture_output=True, text=True)
            shared = ["-shared", "-fPIC", "-fno-optimize-sibling-calls"]
            if sys.platform == "darwin":
                shared += ["-flat_namespace", "-undefined", "dynamic_lookup"]
            for fault, check in [(0, None), (7, "redraw-rate"), (8, "log-quiet")]:
                with self.subTest(fault=fault):
                    mod = root / (str(fault) + ".so")
                    subprocess.run([cc, *flags, *shared, "-DFAULT=" + str(fault),
                                    str(ROOT / "tools/harness/planted.c"), *link, "-o", str(mod)],
                                   check=True, capture_output=True, text=True)
                    result = subprocess.run([str(host), str(mod), "planted"], capture_output=True,
                                            text=True, timeout=30)
                    self.assertEqual(result.returncode, int(fault != 0), result.stdout + result.stderr)
                    self.assertEqual(result.stdout.count("  soak "), 6)
                    if check:
                        self.assertIn("CHECK " + check + " FAIL", result.stdout)
                    else:
                        self.assertNotIn(" FAIL", result.stdout)


if __name__ == "__main__":
    unittest.main()
