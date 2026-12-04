from pathlib import Path
import re
import unittest


REPOSITORY_ROOT = Path(__file__).resolve().parents[1]
SOURCE = "PROJECTS/ROLLER/scene_render_gpu.c"
CAPACITY_LIMITS = (
    "SCENE_GPU_MAX_VERTICES",
    "SCENE_GPU_MAX_DRAW_CMDS",
    "SCENE_GPU_MAX_CAR_DRAWS",
    "SCENE_GPU_MAX_PARTICLE_VERTS",
    "SCENE_GPU_MAX_TEX_RANGES",
)


def read(relative_path: str) -> str:
    return (REPOSITORY_ROOT / relative_path).read_text(encoding="utf-8", errors="replace")


def function_body(text: str, signature: str) -> str:
    """The body of a top-level function: up to the first closing brace in column 0."""
    start = text.index(signature)
    opening = text.index("{", start)
    closing = text.index("\n}", opening)
    return text[opening + 1:closing]


class GpuCapacityDropTests(unittest.TestCase):
    """Source checks only: these read the code and cannot run the renderer."""

    def test_no_capacity_check_returns_without_counting(self) -> None:
        source = read(SOURCE)
        limits = "|".join(CAPACITY_LIMITS)
        silent = re.findall(
            rf"if \([^\n]*>=?\s*(?:{limits})\)\s*return\b[^\n]*",
            source,
        )
        self.assertEqual(silent, [], "a capacity limit drops a draw without counting it")

    def test_begin_frame_resets_the_frame_counters(self) -> None:
        body = function_body(read(SOURCE), "void scene_render_gpu_begin_frame(")
        self.assertIn("r->capacityDrops", body)

    def test_drop_log_is_edge_triggered_on_renderer_state(self) -> None:
        source = read(SOURCE)
        body = function_body(source, "static void note_capacity_drops(")
        self.assertIn("r->capacityDropLogged = false;", body)
        self.assertIn("if (r->capacityDropLogged) return;", body)
        self.assertNotRegex(body, r"\bstatic\b")
        end_frame = function_body(source, "static bool scene_render_gpu_end_frame_internal(")
        self.assertIn("note_capacity_drops(r);", end_frame)


if __name__ == "__main__":
    unittest.main()
