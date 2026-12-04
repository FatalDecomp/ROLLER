from pathlib import Path
import re
import sys
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parent))

import gpu_renderer_sources  # noqa: E402


def function_body(signature: str) -> str:
    """The body of a GPU renderer function, from whichever renderer file holds it."""
    return gpu_renderer_sources.load().function_body(signature)


class GpuResourceFailureTests(unittest.TestCase):
    """Source checks only: these read the code and cannot run the renderer."""

    def test_every_pass_begin_result_is_checked(self) -> None:
        source = gpu_renderer_sources.load().text
        pattern = re.compile(
            r"(\w+)\s*=\s*SDL_BeginGPU(?:Render|Copy)Pass\([^;]*\);\s*\n\s*(.*)"
        )
        sites = pattern.findall(source)
        self.assertGreater(len(sites), 0)
        unchecked = [
            (variable, next_line)
            for variable, next_line in sites
            if not next_line.startswith(f"if (!{variable})")
        ]
        self.assertEqual(unchecked, [], "a pass begin result is used without a NULL check")

    def test_sampler_rebuild_keeps_the_old_sampler_on_failure(self) -> None:
        body = function_body("static void rebuild_sampler(")
        self.assertLess(
            body.index("SDL_CreateGPUSampler("),
            body.index("SDL_ReleaseGPUSampler("),
        )

    def test_command_buffer_acquire_failure_log_is_edge_triggered(self) -> None:
        body = function_body("void scene_render_gpu_begin_frame(")
        self.assertIn("if (!r->cmdBufAcquireFailed)", body)
        self.assertNotRegex(body, r"\bstatic\b")


if __name__ == "__main__":
    unittest.main()
