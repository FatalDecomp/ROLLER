from pathlib import Path
import unittest


REPOSITORY_ROOT = Path(__file__).resolve().parents[1]
ROLLER = REPOSITORY_ROOT / "PROJECTS" / "ROLLER"


def read(name: str) -> str:
    return (ROLLER / name).read_text(encoding="utf-8", errors="replace")


def function_body(text: str, signature: str) -> str:
    """The body of a top-level function: up to the first closing brace in column 0."""
    start = text.index(signature)
    opening = text.index("{", start)
    closing = text.index("\n}", opening)
    return text[opening + 1:closing]


class GpuSmokeOrderTests(unittest.TestCase):
    """Source checks only: these read the code and cannot run the renderer.

    One car's particles are queued back to front by SW's CarZOrder key (view
    depth, explosions minus 32768), because GPU particles write no depth and
    their queue order decides how they overlap.
    """

    def test_sw_key_and_direction(self) -> None:
        car_c = read("car.c")
        self.assertIn("CarZOrder[iSmokeZOrderIdx].fZDepth = SmokePt[0][iSmokeIndex].view.fZ + -32768.0f;", car_c)
        cmp = function_body(car_c, "int carZcmp(")
        # Larger depth first: back to front.
        self.assertIn("if (fZDepth1 >= fZDepth2)\n    return -1;", cmp)

    def test_gpu_uses_the_same_key_and_direction(self) -> None:
        body = function_body(read("game_render_hardware.c"), "void game_render_hw_draw_car_smoke(")
        self.assertIn("(uint8)p->iType == 2 ? camZ + -32768.0f : camZ", body)
        # Insertion into a descending list; a strict comparison keeps slot order for ties.
        self.assertIn("while (at > 0 && items[at - 1].key < item.key)", body)

    def test_every_quad_is_queued_from_the_sorted_list(self) -> None:
        body = function_body(read("game_render_hardware.c"), "void game_render_hw_draw_car_smoke(")
        emit = body.index("for (int n = 0; n < itemCount; n++)")
        self.assertIn("&pSprayArray[items[n].slot]", body[emit:])
        for call in ("queue_smoke_quad(", "game_render_quad_screen(", "scene_render_gpu_project_to_ndc("):
            self.assertNotIn(call, body[:emit], call)
            self.assertIn(call, body[emit:], call)


if __name__ == "__main__":
    unittest.main()
