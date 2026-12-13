import unittest
from pathlib import Path
import tomllib

from tb710fu_bootargs import BOARD_TOML, BOOT_ARGS_LIMIT, load_boot_args


class DesktopArgsTests(unittest.TestCase):
    def test_default_board_is_unchanged(self):
        args = tomllib.loads(BOARD_TOML.read_text(encoding="utf-8"))["payload"]["kernel_args"]
        self.assertEqual(load_boot_args(), " ".join(args))

    def test_als_keeps_both_timeout_settings(self):
        args = load_boot_args(extra=["tb710fu-als=1"]).split()
        expected = load_boot_args().split() + ["tb710fu-als=1"]
        if len(" ".join(expected).encode()) >= BOOT_ARGS_LIMIT:
            expected.remove("fb-gamma=2")
        self.assertEqual(args, expected)
        self.assertIn("sched_preemption_disable_debug_mode=0", args)
        self.assertIn("interrupt-masked-debug-mode=0", args)
        self.assertLess(len(" ".join(args).encode()), BOOT_ARGS_LIMIT)

    def test_display_default_used_by_als(self):
        build = Path(__file__).resolve().parents[1] / "scripts/build-tb710fu-gop-display.py"
        self.assertIn('unsigned v=2u;PE_parse_boot_argn("fb-gamma",&v,sizeof v)',
                      build.read_text(encoding="utf-8"))

    def test_reject_unsafe_or_oversize_args(self):
        for arg in ("sched_preemption_disable_debug_mode=2", "interrupt-masked-debug-mode=2",
                    "fb-gamma=0", "padding=" + "x" * BOOT_ARGS_LIMIT):
            with self.subTest(arg=arg), self.assertRaises(ValueError):
                load_boot_args(extra=["tb710fu-als=1", arg])

    def test_utf8_byte_budget(self):
        remaining = BOOT_ARGS_LIMIT - len(load_boot_args().encode()) - len(" x=")
        self.assertGreater(remaining, 1)
        self.assertEqual(len(load_boot_args(extra=["x=" + "a" * (remaining - 1)])),
                         BOOT_ARGS_LIMIT - 1)
        with self.assertRaisesRegex(ValueError, "budget"):
            load_boot_args(extra=["x=" + "a" * (remaining - 2) + "é"])

    def test_no_silent_loss_of_nondefault_gamma(self):
        with self.assertRaisesRegex(ValueError, "budget"):
            load_boot_args(extra=["tb710fu-als=1", "fb-gamma=1"], experimental=["fb-gamma"])


if __name__ == "__main__":
    unittest.main()
