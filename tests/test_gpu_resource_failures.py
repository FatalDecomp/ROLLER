from pathlib import Path
import re
import unittest


REPOSITORY_ROOT = Path(__file__).resolve().parents[1]
SOURCE = "PROJECTS/ROLLER/scene_render_gpu.c"


def read(relative_path: str) -> str:
    return (REPOSITORY_ROOT / relative_path).read_text(encoding="utf-8", errors="replace")


def function_body(text: str, signature: str) -> str:
    """The body of a top-level function: up to the first closing brace in column 0."""
    start = text.index(signature)
    opening = text.index("{", start)
    closing = text.index("\n}", opening)
    return text[opening + 1:closing]


class GpuResourceFailureTests(unittest.TestCase):
    """Source checks only: these read the code and cannot run the renderer."""

    def test_every_pass_begin_result_is_checked(self) -> None:
        source = read(SOURCE)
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
        body = function_body(read(SOURCE), "static void rebuild_sampler(")
        self.assertLess(
            body.index("SDL_CreateGPUSampler("),
            body.index("SDL_ReleaseGPUSampler("),
        )

    def test_command_buffer_acquire_failure_log_is_edge_triggered(self) -> None:
        body = function_body(read(SOURCE), "void scene_render_gpu_begin_frame(")
        self.assertIn("if (!r->cmdBufAcquireFailed)", body)
        self.assertNotRegex(body, r"\bstatic\b")


if __name__ == "__main__":
    unittest.main()
