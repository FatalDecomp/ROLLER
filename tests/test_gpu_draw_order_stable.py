"""The GPU draw order must not depend on texture memory addresses."""

from pathlib import Path
import re
import unittest


REPOSITORY_ROOT = Path(__file__).resolve().parents[1]


def function_body(source: str, signature: str) -> str:
    start = source.index(signature)
    open_brace = source.index("{", start)
    depth = 0
    for position in range(open_brace, len(source)):
        if source[position] == "{":
            depth += 1
        elif source[position] == "}":
            depth -= 1
            if depth == 0:
                return source[open_brace : position + 1]
    raise AssertionError(f"unterminated body for {signature}")


class GpuDrawOrderStableTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cls.renderer = (
            REPOSITORY_ROOT / "PROJECTS" / "ROLLER" / "scene_render_gpu.c"
        ).read_text(encoding="utf-8")
        cls.compare = function_body(
            cls.renderer, "static int compare_draw_order("
        )
        cls.queue = function_body(
            cls.renderer, "void scene_render_gpu_quad_world_legacy("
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
