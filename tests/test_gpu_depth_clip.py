from pathlib import Path
import unittest


REPOSITORY_ROOT = Path(__file__).resolve().parents[1]
PIPELINES = REPOSITORY_ROOT / "PROJECTS" / "ROLLER" / "scene_render_gpu_pipelines.c"


class GpuDepthClipTests(unittest.TestCase):
    """Source checks only: these read the code and cannot run the renderer.

    World geometry can reach the GPU with a vertex behind the eye
    (scene_render_gpu_quads.c only moves vertices that are in front of the eye
    but closer than the near plane). The pipelines that draw it must clip at
    the near plane; SDL's default clamps depth instead, which drew such
    triangles in front of everything nearer.
    """

    def test_world_scene_pipelines_clip_depth(self) -> None:
        text = PIPELINES.read_text(encoding="utf-8", errors="replace")
        self.assertEqual(text.count("rasterizer_state.enable_depth_clip = true;"), 1)
        clip = text.index("rasterizer_state.enable_depth_clip = true;")
        maker = text.rindex("\n{\n", 0, clip)
        end = text.index("\n}\n", clip)
        body = text[maker:end]
        self.assertIn("pi.rasterizer_state.cull_mode", body)
        self.assertIn("return SDL_CreateGPUGraphicsPipeline(r->device, &pi);", body)


if __name__ == "__main__":
    unittest.main()
