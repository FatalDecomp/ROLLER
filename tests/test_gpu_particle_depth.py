from pathlib import Path
import sys
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parent))

import gpu_renderer_sources  # noqa: E402


def function_body(signature: str) -> str:
    """The body of a GPU renderer function, from whichever renderer file holds it."""
    return gpu_renderer_sources.load().function_body(signature)


class GpuParticleDepthTests(unittest.TestCase):
    """Source checks only: these read the code and cannot run the renderer.

    A screen-quad depth applies to the next quad only (issue #322): a quad whose
    caller sets no depth must not reuse the previous quad's depth.
    """

    def test_consume_resets_both_depth_fields(self) -> None:
        body = function_body("static void consume_particle_depth(")
        self.assertIn("r->particleNdcZ     = 0.0f;", body)
        self.assertIn("r->useParticleNdcZv = false;", body)

    def test_flat_quad_consumes_the_depth_on_every_exit(self) -> None:
        body = function_body("void scene_render_gpu_screen_quad_flat(")
        # The only early return is for a missing renderer; a full buffer
        # drops the quad but still falls through to the reset at the end.
        self.assertEqual(body.count("return"), 1)
        self.assertIn("if (!r) return;", body)
        self.assertTrue(body.rstrip().endswith("consume_particle_depth(r);"))

    def test_textured_quad_consumes_the_depth_on_success_only(self) -> None:
        body = function_body("bool scene_render_gpu_screen_quad_textured(")
        # A false return keeps the depth for game_render_quad_screen's flat fallback.
        self.assertEqual(body.count("consume_particle_depth(r);"), 1)
        consume = body.index("consume_particle_depth(r);")
        success = body.index("return true;")
        self.assertLess(consume, success)
        self.assertIn("return false;", body[:consume])
        self.assertNotIn("return false;", body[consume:])

    def test_flat_depth_setter_replaces_a_pending_per_vertex_depth(self) -> None:
        body = function_body("void scene_render_gpu_set_particle_ndcz(")
        self.assertIn("r->particleNdcZ     = ndcZ;", body)
        self.assertIn("r->useParticleNdcZv = false;", body)


if __name__ == "__main__":
    unittest.main()
