from pathlib import Path
import re
import sys
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parent))

import gpu_renderer_sources  # noqa: E402


CAPACITY_LIMITS = (
    "SCENE_GPU_MAX_VERTICES",
    "SCENE_GPU_MAX_DRAW_CMDS",
    "SCENE_GPU_MAX_CAR_DRAWS",
    "SCENE_GPU_MAX_PARTICLE_VERTS",
    "SCENE_GPU_MAX_TEX_RANGES",
)


def function_body(signature: str) -> str:
    """The body of a GPU renderer function, from whichever renderer file holds it."""
    return gpu_renderer_sources.load().function_body(signature)


class GpuCapacityDropTests(unittest.TestCase):
    """Source checks only: these read the code and cannot run the renderer."""

    def test_no_capacity_check_returns_without_counting(self) -> None:
        source = gpu_renderer_sources.load().text
        limits = "|".join(CAPACITY_LIMITS)
        silent = re.findall(
            rf"if \([^\n]*>=?\s*(?:{limits})\)\s*return\b[^\n]*",
            source,
        )
        self.assertEqual(silent, [], "a capacity limit drops a draw without counting it")

    def test_begin_frame_resets_the_frame_counters(self) -> None:
        body = function_body("void scene_render_gpu_begin_frame(")
        self.assertIn("r->capacityDrops", body)

    def test_drop_log_is_edge_triggered_on_renderer_state(self) -> None:
        body = function_body("static void note_capacity_drops(")
        self.assertIn("r->capacityDropLogged = false;", body)
        self.assertIn("if (r->capacityDropLogged) return;", body)
        self.assertNotRegex(body, r"\bstatic\b")
        end_frame = function_body("static bool scene_render_gpu_end_frame_internal(")
        self.assertIn("note_capacity_drops(r);", end_frame)


if __name__ == "__main__":
    unittest.main()
