from pathlib import Path
import re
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


class GpuSmokeModuleTests(unittest.TestCase):
    """Source checks only: these read the code and cannot run the renderer.

    The GPU car smoke draw lives in the hardware renderer, not in the shared
    car.c. SW draws car smoke inside DisplayCarWithPose and never calls it.
    """

    def test_car_c_has_no_gpu_smoke_code(self) -> None:
        car_c = read("car.c")
        car_h = read("car.h")
        self.assertNotIn("DisplayCarSmoke", car_c)
        self.assertNotIn("DisplayCarSmoke", car_h)
        self.assertNotIn("MAYTE_FLAME_DEPTH_BIAS", car_c)

    def test_no_source_refers_to_the_old_name(self) -> None:
        for path in sorted(ROLLER.glob("*.[ch]")):
            text = path.read_text(encoding="utf-8", errors="replace")
            self.assertNotIn("DisplayCarSmoke", text, path.name)

    def test_hardware_file_defines_the_smoke_draw(self) -> None:
        hw = read("game_render_hardware.c")
        self.assertEqual(len(re.findall(r"^void game_render_hw_draw_car_smoke\(", hw, re.M)), 1)
        self.assertEqual(len(re.findall(r"#define MAYTE_FLAME_DEPTH_BIAS\s", hw)), 1)
        header = read("game_render_hardware.h")
        self.assertIn("void game_render_hw_draw_car_smoke(GameRendererHardware *r, int carIdx,", header)

    def test_draw_car_calls_it_in_gpu_mode_only(self) -> None:
        body = function_body(read("game_render.c"), "void game_render_draw_car(")
        self.assertEqual(body.count("game_render_hw_draw_car_smoke("), 1)
        gpu_branch = body.index("else if (renderer->mode == GAME_RENDER_GPU)")
        smoke = body.index("game_render_hw_draw_car_smoke(renderer->hw, carIdx, pose);")
        car = body.index("game_render_hw_draw_car(renderer->hw")
        self.assertLess(gpu_branch, car)
        self.assertLess(car, smoke)
        self.assertNotIn("game_render_hw_draw_car_smoke(", body[:gpu_branch])

    def test_software_car_draw_keeps_its_own_smoke(self) -> None:
        display = function_body(read("car.c"), "void DisplayCarWithPose(")
        self.assertIn("CarSpray[iCarIndexCopy]", display)
        self.assertIn("qsort(CarZOrder, iVisiblePolygons, 0xCu, carZcmp);", display)


if __name__ == "__main__":
    unittest.main()
