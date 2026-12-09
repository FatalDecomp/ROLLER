from pathlib import Path
import sys
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parent))

import gpu_renderer_sources  # noqa: E402


REPOSITORY_ROOT = Path(__file__).resolve().parents[1]
HARDWARE = REPOSITORY_ROOT / "PROJECTS" / "ROLLER" / "game_render_hardware.c"


class GpuBankHeightTests(unittest.TestCase):
    """Source checks only: these read the code and cannot run the renderer.

    getbankz() returns an infinity or NaN for a point beyond a chunk's last
    ground point. The hardware renderer reads it only through hw_bank_height,
    which replaces such a result.
    """

    def test_getbankz_is_called_only_through_the_checked_helper(self) -> None:
        code = gpu_renderer_sources.mask_code(
            HARDWARE.read_text(encoding="utf-8", errors="replace"))
        self.assertEqual(code.count("getbankz("), 1)
        helper = code[code.index("static float hw_bank_height("):]
        helper = helper[:helper.index("\n}")]
        self.assertIn("getbankz(y, chunk, data)", helper)
        self.assertIn("return isfinite(h) ? h : fallback;", helper)

    def test_every_height_user_gives_a_fallback(self) -> None:
        code = gpu_renderer_sources.mask_code(
            HARDWARE.read_text(encoding="utf-8", errors="replace"))
        # The definition and the four users.
        self.assertEqual(code.count("hw_bank_height("), 5)


if __name__ == "__main__":
    unittest.main()
