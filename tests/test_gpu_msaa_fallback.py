from pathlib import Path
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


class GpuMsaaFallbackTests(unittest.TestCase):
    """Source checks only: these read the code and cannot run the renderer.

    The scene pipelines are built at the renderer's MSAA sample count, so they
    must never be bound to single-sample targets when the multisample targets
    are missing.
    """

    def test_requested_sample_count_is_clamped_to_device_support(self) -> None:
        source = read(SOURCE)
        clamp = function_body(source, "static SDL_GPUSampleCount clamp_supported_sample_count(")
        self.assertIn("SDL_GPUTextureSupportsSampleCount(r->device, r->colorTargetFormat, sc)", clamp)
        self.assertIn(
            "SDL_GPUTextureSupportsSampleCount(r->device, SDL_GPU_TEXTUREFORMAT_D32_FLOAT, sc)",
            clamp,
        )
        set_msaa = function_body(source, "void scene_render_gpu_set_msaa(")
        self.assertIn("clamp_supported_sample_count(r, scRequested)", set_msaa)

    def test_main_pass_never_draws_without_its_msaa_targets(self) -> None:
        body = function_body(read(SOURCE), "static bool scene_render_gpu_end_frame_internal(")
        self.assertNotIn("useMSAA = false", body)
        missing = body.index("if (!r->msaaTex || !r->msaaDepthTex) {")
        branch = body[missing:body.index("}", missing)]
        self.assertIn("r->msaaFallbackPending = true;", branch)
        self.assertIn("scene_render_gpu_cancel_frame(r);", branch)
        self.assertIn("return false;", branch)

    def test_secondary_view_is_skipped_without_its_msaa_targets(self) -> None:
        body = function_body(read(SOURCE), "SDL_GPUTexture *scene_render_gpu_flush_secondary_view(")
        self.assertIn("r->msaaFallbackPending = true;", body)
        self.assertIn("|| bSecMsaaMissing) {", body)

    def test_begin_frame_falls_back_before_acquiring_the_command_buffer(self) -> None:
        body = function_body(read(SOURCE), "void scene_render_gpu_begin_frame(")
        fallback = body.index("scene_render_gpu_set_msaa(r, 0);")
        acquire = body.index("SDL_AcquireGPUCommandBuffer(")
        self.assertLess(fallback, acquire)


if __name__ == "__main__":
    unittest.main()
