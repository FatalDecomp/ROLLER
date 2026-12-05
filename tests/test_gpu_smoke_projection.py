from pathlib import Path
import re
import sys
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parent))

import gpu_renderer_sources  # noqa: E402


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


def smoke_body() -> str:
    return function_body(read("game_render_hardware.c"), "void game_render_hw_draw_car_smoke(")


class GpuSmokeProjectionTests(unittest.TestCase):
    """Source checks only: these read the code and cannot run the renderer.

    GPU car smoke corners are projected from camera space through the scene's
    own projection (scene_render_gpu_project_to_ndc), as the name tags are,
    not through the SW pixel projection divided by winw/winh. Split view keeps
    the SW pixel path, because its particles go to the SW overlay.
    """

    def test_gpu_corners_use_the_scene_projection(self) -> None:
        body = smoke_body()
        code = gpu_renderer_sources.mask_code(body)
        # Four streak corners and four tile corners.
        self.assertEqual(code.count("scene_render_gpu_project_to_ndc(gpu,"), 8)
        self.assertIsNone(re.search(r"\bwin[wh]\b", code))

    def test_split_view_keeps_the_sw_overlay_path(self) -> None:
        body = smoke_body()
        self.assertIn("game_render_is_split_screen(g_pGameRenderer)", body)
        # The SW overlay path is the only one that still goes through
        # game_render_quad_screen, and only when there is no GPU target.
        for match in re.finditer(r"game_render_quad_screen\(", body):
            guard = body.rfind("if (!gpu) {", 0, match.start())
            self.assertGreaterEqual(guard, 0)
            self.assertNotIn("continue;", body[guard:match.start()])

    def test_smoke_no_longer_writes_sw_scratch_points(self) -> None:
        # SmokePt is SW scratch state; DisplayCarWithPose writes each entry
        # before it reads it.
        self.assertNotIn("SmokePt", smoke_body())

    def test_depth_is_set_right_before_each_gpu_quad(self) -> None:
        body = smoke_body()
        queues = [m.start() for m in re.finditer(r"queue_smoke_quad\(gpu,", body)]
        self.assertEqual(len(queues), 2)
        previous = 0
        for queue in queues:
            segment = body[previous:queue]
            self.assertIn("scene_render_gpu_set_particle_ndcz(gpu,", segment)
            self.assertNotIn("continue;", segment[segment.rindex("scene_render_gpu_set_particle_ndcz(gpu,"):])
            previous = queue

    def test_gpu_quad_matches_the_facade_colour_and_texture_rules(self) -> None:
        quad = function_body(read("game_render_hardware.c"), "static void queue_smoke_quad(")
        facade = function_body(read("game_render.c"), "void game_render_quad_screen(")
        for line in (
            "float cr = (float)c->byR / 63.0f;",
            "float cg = (float)c->byG / 63.0f;",
            "float cb = (float)c->byB / 63.0f;",
            "SURFACE_FLAG_TRANSPARENT) ? 0.5f : 1.0f;",
            "scene_render_gpu_get_particle_tile_texture(",
            "scene_render_gpu_screen_quad_flat(",
        ):
            self.assertIn(line, quad)
            self.assertIn(line, facade)
        self.assertIn("surf & SURFACE_MASK_TEXTURE_INDEX", quad)
        self.assertIn("poly->iSurfaceType & SURFACE_MASK_TEXTURE_INDEX", facade)


if __name__ == "__main__":
    unittest.main()
