from pathlib import Path
import re
import sys
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parent))

import gpu_renderer_sources  # noqa: E402


REPOSITORY_ROOT = Path(__file__).resolve().parents[1]
HARDWARE = "PROJECTS/ROLLER/game_render_hardware.c"


def read(relative_path: str) -> str:
    return (REPOSITORY_ROOT / relative_path).read_text(encoding="utf-8", errors="replace")


def function_body(text: str, signature: str) -> str:
    """The body of a top-level function: up to the first closing brace in column 0."""
    start = text.index(signature)
    opening = text.index("{", start)
    closing = text.index("\n}", opening)
    return text[opening + 1:closing]


class GpuCarSinkTests(unittest.TestCase):
    """Source checks only: these read the code and cannot run the renderer.

    A car near a chunk joint dips under the next chunk's drawn road. The body is
    drawn whole by a per-car depth pull baked into its MVP (no pipeline change),
    the grounded shadow is split at the joint into at most two pieces, and every
    car shadow draw is pulled toward the eye: grounded pieces by the measured
    need against the drawn ground (test_gpu_drawn_ground.py), the airborne
    shadow by a fixed world distance.
    """

    def test_car_pipelines_keep_their_depth_tests(self) -> None:
        sources = gpu_renderer_sources.load()
        car = sources.function_body("static SDL_GPUGraphicsPipeline *make_car_pipeline(")
        self.assertIn(".compare_op         = SDL_GPU_COMPAREOP_LESS\n", car)
        self.assertIn(".enable_depth_write = true", car)
        shadow = sources.function_body("static SDL_GPUGraphicsPipeline *make_car_shadow_pipeline(")
        self.assertIn("SDL_GPU_COMPAREOP_LESS_OR_EQUAL", shadow)

    def test_pull_changes_clip_z_only(self) -> None:
        body = function_body(read(HARDWARE), "static void apply_sink_pull(")
        writes = re.findall(r"mvp\[(\d+)\]\s*[+\-*/]?=", body)
        self.assertEqual(writes, ["14"])

    def test_pull_is_applied_to_the_grounded_body_before_it_is_queued(self) -> None:
        body = function_body(read(HARDWARE), "void game_render_hw_draw_car(")
        sink = body.index("float bodyPull = car_sink_pull(")
        pull = body.index("apply_sink_pull(mvp, bodyPull);")
        queue = body.index("scene_render_gpu_queue_car_draw(", pull)
        shadow = body.index("grounded_shadow_pieces(")
        self.assertLess(sink, pull)
        self.assertLess(pull, queue)
        self.assertLess(queue, shadow)
        self.assertEqual(body.count("apply_sink_pull(mvp,"), 1)

    def test_every_car_shadow_draw_is_pulled(self) -> None:
        body = function_body(read(HARDWARE), "void game_render_hw_draw_car(")
        queues = [m.start() for m in re.finditer(r"scene_render_gpu_queue_car_shadow_draw\(", body)]
        pulls = [m.start() for m in re.finditer(r"apply_sink_pull\(shadowMvp,", body)]
        # grounded pieces loop, airborne on the ground in the chunk frame,
        # airborne plane fallback
        self.assertEqual(len(queues), 3)
        self.assertEqual(len(pulls), 3)
        for pull, queue in zip(pulls, queues):
            self.assertLess(pull, queue)
            self.assertNotIn("scene_render_gpu_queue_car_shadow_draw(", body[pull:queue])

    def test_airborne_shadow_pull_is_a_fixed_world_distance(self) -> None:
        text = read(HARDWARE)
        self.assertEqual(len(re.findall(r"#define GRHW_AIRBORNE_SHADOW_PULL\s", text)), 1)
        self.assertNotIn("GRHW_SHADOW_PULL", text)
        body = function_body(text, "static float airborne_shadow_pull_fraction(")
        self.assertIn("GRHW_AIRBORNE_SHADOW_PULL / depth", body)

    def test_grounded_shadow_has_at_most_two_pieces(self) -> None:
        text = read(HARDWARE)
        self.assertIn("static int grounded_shadow_pieces(GRHWGround *g, float pieces[2][4][3])", text)
        split = function_body(text, "static int split_shadow_footprint(")
        returns = set(re.findall(r"return\s+(\w+);", split))
        self.assertEqual(returns, {"1", "2"})


if __name__ == "__main__":
    unittest.main()
