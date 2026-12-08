from pathlib import Path
import unittest


REPOSITORY_ROOT = Path(__file__).resolve().parents[1]
HARDWARE = REPOSITORY_ROOT / "PROJECTS" / "ROLLER" / "game_render_hardware.c"


def function_body(text: str, signature: str) -> str:
    """The body of a top-level function: up to the first closing brace in column 0."""
    start = text.index(signature)
    opening = text.index("{", start)
    closing = text.index("\n}", opening)
    return text[opening + 1:closing]


class AirborneShadowTests(unittest.TestCase):
    """Source checks only: these read the code and cannot run the renderer.

    When the airborne shadow has a measured ground height (SW's direct-height
    branches), it is placed like SW places it: in the plane of the car's last
    valid chunk, around the car's projection onto the ground along that
    chunk's Z axis. The plane fallbacks keep the world-horizontal quad.
    """

    def setUp(self) -> None:
        text = HARDWARE.read_text(encoding="utf-8", errors="replace")
        body = function_body(text, "void game_render_hw_draw_car(")
        self.airborne = body[body.index("int shadowChunk = Car[carIdx].iLastValidChunk;"):]

    def test_point_height_shadow_is_built_in_the_chunk_frame(self) -> None:
        start = self.airborne.index("if (havePointHeight) {\n                /* SW lowers")
        block = self.airborne[start:self.airborne.index("} else {", start)]
        self.assertIn("corners[k][0] = localX0 + lfx * footX[k] - lfy * footY[k];", block)
        self.assertIn("corners[k][1] = localY0 + lfy * footX[k] + lfx * footY[k];", block)
        self.assertIn("corners[k][2] = pointHeight;", block)
        self.assertIn("shadow_corner_matrix(Mlocal, corners);", block)
        self.assertIn("chunk_model_matrix(Mchunk, sd0);", block)
        self.assertIn("mesh->bodyIndexCount + GRHW_SHADOW_QUAD_INDICES", block)
        pull = block.index("apply_sink_pull(shadowMvp, airborne_shadow_pull_fraction(vp, airCentre));")
        self.assertLess(pull, block.index("scene_render_gpu_queue_car_shadow_draw("))

    def test_plane_fallbacks_keep_the_horizontal_quad(self) -> None:
        start = self.airborne.index("} else {\n                float Mshadow[16] = {0};")
        block = self.airborne[start:]
        self.assertIn("Mshadow[12]=wx;", block)
        self.assertIn("Mshadow[14]=groundZ - fZLow;", block)

    def test_branch_choice_is_unchanged(self) -> None:
        self.assertIn("bool useSeparated = !havePointHeight && !(GroundColour[shadowChunk][2] < 2 || Car[carIdx].iControlType == 3);",
                      self.airborne)
        self.assertIn("roadHeight - 400.0f <= localZ0)", self.airborne)


if __name__ == "__main__":
    unittest.main()
