from pathlib import Path
import re
import sys
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parent))

import gpu_renderer_sources  # noqa: E402


REPOSITORY_ROOT = Path(__file__).resolve().parents[1]
HARDWARE = REPOSITORY_ROOT / "PROJECTS" / "ROLLER" / "game_render_hardware.c"

NEAR = 10.0
FAR = 20000000.0


def hardware() -> str:
    return HARDWARE.read_text(encoding="utf-8", errors="replace")


def function_body(text: str, signature: str) -> str:
    """The body of a top-level function: up to the first closing brace in column 0."""
    start = text.index(signature)
    opening = text.index("{", start)
    closing = text.index("\n}", opening)
    return text[opening + 1:closing]


def code_of(body: str) -> str:
    return gpu_renderer_sources.mask_code(body)


class GpuSmokeDepthSpanTests(unittest.TestCase):
    """Source checks only: these read the code and cannot run the renderer.

    Each GPU car particle is depth-tested inside its car's drawn view-depth
    span (issue #322: SW covers a particle exactly when it covers the car),
    explosions at the car's nearest corner, and with the body's sink pull.
    """

    def test_draw_car_records_the_span_of_each_queued_body(self) -> None:
        body = function_body(hardware(), "void game_render_hw_draw_car(")
        code = code_of(body)
        reset = code.index("r->smokeSpan[carIdx].valid = false;")
        self.assertLess(reset, code.index("build_car_mesh("))
        records = [m.start() for m in re.finditer(r"record_smoke_span\(", code)]
        queues = [m.start() for m in re.finditer(r"scene_render_gpu_queue_car_draw\(", code)]
        self.assertEqual(len(records), 2)  # grounded, airborne
        self.assertEqual(len(queues), 2)
        for queue, record in zip(queues, records):
            self.assertLess(queue, record)
        self.assertIn("record_smoke_span(&r->smokeSpan[carIdx], designIdx, Mcar_chunk, vp, bodyPull);", body)
        self.assertIn("record_smoke_span(&r->smokeSpan[carIdx], designIdx, M, vp, 0.0f);", body)

    def test_span_uses_all_eight_hitbox_corners(self) -> None:
        body = function_body(hardware(), "static void record_smoke_span(")
        self.assertIn("CarBox.hitboxAy[designIdx]", body)
        self.assertIn("for (int k = 0; k < 8; k++)", body)
        self.assertIn("view_depth(vp, w)", body)

    def test_smoke_uses_the_span_once(self) -> None:
        body = function_body(hardware(), "void game_render_hw_draw_car_smoke(")
        self.assertIn("span = r->smokeSpan[carIdx];", body)
        self.assertIn("r->smokeSpan[carIdx].valid = false;", body)
        self.assertIn("smoke_test_depth(&span, camZ, (uint8)p->iType == 2)", body)
        self.assertIn("smoke_test_depth(&span, camZ2, false)", body)
        # Screen position and visibility still use the particle's own depth.
        self.assertIn("if (camZ <= SCENE_GPU_NEAR) continue;", body)

    def test_test_depth_clamps_to_the_span_and_follows_the_pull(self) -> None:
        body = function_body(hardware(), "static float smoke_test_depth(")
        self.assertIn("if (!span->valid) return camZ;", body)
        self.assertIn("if (explosion || z < nearZ) z = nearZ;", body)
        self.assertIn("else if (z > farZ)          z = farZ;", body)
        self.assertIn("return z * (1.0f - span->pullFraction);", body)

    def test_ndc_depth_keeps_the_build_mvp_formula_and_biases(self) -> None:
        body = function_body(hardware(), "static float smoke_ndc_depth(")
        self.assertIn("(z - SCENE_GPU_NEAR) * (SCENE_GPU_FAR / (SCENE_GPU_FAR - SCENE_GPU_NEAR)) / z", body)
        self.assertIn("ndcZ -= 0.000002f;", body)
        self.assertIn("ndcZ -= MAYTE_FLAME_DEPTH_BIAS;", body)
        self.assertIn("if (ndcZ < 0.0f) ndcZ = 0.0f;", body)

    def test_scaling_the_depth_matches_the_body_pull(self) -> None:
        # apply_sink_pull adds zB * f / (1 - f) to clip Z; at view depth z that
        # is the NDC depth of a point at (1 - f) * z, which is what
        # smoke_test_depth returns.
        z_f = FAR / (FAR - NEAR)
        z_b = -(FAR * NEAR) / (FAR - NEAR)
        for z in (50.0, 1000.0, 30000.0):
            for f in (0.0, 0.1, 0.5):
                pulled_body = (z_f * z + z_b + z_b * f / (1.0 - f)) / z
                scaled = z_f + z_b / ((1.0 - f) * z)
                self.assertAlmostEqual(pulled_body, scaled, places=9)


if __name__ == "__main__":
    unittest.main()
