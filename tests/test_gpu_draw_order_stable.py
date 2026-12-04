"""The GPU draw order must not depend on texture memory addresses."""

from pathlib import Path
import re
import sys
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parent))

import gpu_renderer_sources  # noqa: E402


class GpuDrawOrderStableTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        sources = gpu_renderer_sources.load()
        cls.renderer = sources.text
        cls.compare = sources.function_body("static int compare_draw_order(")
        cls.queue = sources.function_body(
            "void scene_render_gpu_quad_world_legacy("
        )

    def test_sort_key_is_not_a_pointer(self) -> None:
        self.assertNotIn("uintptr_t", self.compare)
        self.assertNotRegex(self.compare, r"\b[ab]->texture\b")
        self.assertIn("textureSortKey", self.compare)

    def test_sort_ends_with_the_queue_index(self) -> None:
        statements = [
            line.strip()
            for line in self.compare.splitlines()
            if line.strip().startswith("return")
        ]
        self.assertEqual(statements[-1], "return ia - ib;")

    def test_every_draw_command_carries_a_sort_key(self) -> None:
        initializers = re.findall(
            r"\(SceneGPUDrawCmd\)\{(.*?)\}", self.renderer, re.DOTALL
        )
        self.assertGreaterEqual(len(initializers), 2)
        for initializer in initializers:
            self.assertIn(".textureSortKey", initializer)

    def test_every_queued_texture_choice_sets_its_key(self) -> None:
        texture_choices = re.findall(r"\bgpuTex = ", self.queue)
        key_choices = re.findall(r"\bgpuTexSortKey = ", self.queue)
        self.assertEqual(len(texture_choices), len(key_choices))


if __name__ == "__main__":
    unittest.main()
