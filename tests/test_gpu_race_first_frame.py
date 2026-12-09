from pathlib import Path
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


def code_of(text: str) -> str:
    return gpu_renderer_sources.mask_code(text)


class GpuRaceFirstFrameTests(unittest.TestCase):
    """Source checks only: these read the code and cannot run the renderer.

    A race's first frame is drawn before race_update starts the fade-in. SW
    shows it black (palette brightness 0); the GPU does not present it.
    """

    def test_gpu_end_frame_skips_frames_before_the_fade_in(self) -> None:
        body = function_body(read("game_render.c"), "void game_render_end_frame(")
        gpu = body[body.index("} else if (renderer->mode == GAME_RENDER_GPU) {"):]
        guard = gpu.index("#if !defined(ROLLER_EDITOR_CORE)")
        check = gpu.index("if (!fadedin) {")
        cancel = gpu.index("scene_render_gpu_cancel_frame(renderer->gpu);")
        ret = gpu.index("return;", cancel)
        present = gpu.index("scene_render_gpu_end_frame(renderer->gpu);")
        self.assertLess(guard, check)
        self.assertLess(check, cancel)
        self.assertLess(cancel, ret)
        self.assertLess(ret, present)
        # The SW branch is untouched by the check.
        sw = body[:body.index("} else if (renderer->mode == GAME_RENDER_GPU) {")]
        self.assertNotIn("fadedin", sw)

    def test_software_shows_those_frames_black(self) -> None:
        init = code_of(function_body(read("3d.c"), "void play_game_init("))
        black = init.index("set_black_palette_now();")
        renderer = init.index("g_pGameRenderer = game_render_create(")
        brightness = init.index("set_palette(0);")
        reset = init.index("fadedin = 0;")
        self.assertLess(black, renderer)
        self.assertLess(brightness, reset)
        finish = function_body(read("game_render_software.c"), "static void game_render_sw_finish_frame(")
        self.assertIn("palette_sync_pal_addr();", finish)
        self.assertIn("fade_palette_apply_step(palette_brightness);",
                      function_body(read("sound.c"), "void palette_sync_pal_addr("))

    def test_fadedin_is_set_where_the_fade_in_starts(self) -> None:
        update = code_of(function_body(read("3d.c"), "void race_update("))
        start = update.index("if (screenready && !fadedin)")
        self.assertLess(start, update.index("game_render_begin_fade(g_pGameRenderer, 1, 0);"))
        self.assertLess(update.index("game_render_begin_fade(g_pGameRenderer, 1, 0);"),
                        update.index("fadedin = -1;"))
        draw = code_of(function_body(read("3d.c"), "void updatescreen("))
        self.assertLess(draw.index("game_render_begin_frame(g_pGameRenderer);"),
                        draw.index("screenready = -1;"))


if __name__ == "__main__":
    unittest.main()
