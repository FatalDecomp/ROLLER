from pathlib import Path
import re
import sys
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parent))

import gpu_renderer_sources  # noqa: E402


REPOSITORY_ROOT = Path(__file__).resolve().parents[1]
ROLLER = REPOSITORY_ROOT / "PROJECTS" / "ROLLER"


def read(name: str) -> str:
    return (ROLLER / name).read_text(encoding="utf-8", errors="replace")


def function_code(text: str, signature: str) -> str:
    """Blanked code of the one non-stub definition whose header holds
    `signature` (game_render.c also has empty IS_WASM stubs)."""
    code = gpu_renderer_sources.mask_code(text)
    bodies = []
    for match in re.finditer(re.escape(signature), code):
        opening = code.find("{", match.start())
        semicolon = code.find(";", match.start())
        if opening < 0 or (0 <= semicolon < opening):
            continue  # a declaration or a call
        closing = gpu_renderer_sources.matching_close(code, opening)
        body = code[opening + 1:closing]
        if re.fullmatch(r"(\s*\(void\)\w+;)*\s*", body):
            continue  # IS_WASM stub
        bodies.append(body)
    assert len(bodies) == 1, f"{signature}: {len(bodies)} definitions"
    return bodies[0]


NATIVE_CALL = "if (g_bRenderNative)"
NATIVE_BEGIN = "game_render_begin_cinema_native(g_pGameRenderer, winh);"
MAIN_DRAW = "draw_road(scrbuf, ViewType[0], DriveView[0], 0, 0);"

# The two view branches of 3d.c updatescreen: the line that ends each mirror
# pass, then the lines that put the main window back.
VIEW_BRANCHES = (
    ("team-mate inset (Play_View 1)",
     "iRearViewWinWidth * 4, iRearViewWinHeight * 4",
     ("winh = (200 * iReareaViewScrSize + 32) >> 6;",
      "winw = (320 * iReareaViewScrSize + 32) >> 6;",
      "scr_size = iReareaViewScrSize;")),
    ("rear mirror (Play_View 2)",
     "iMirrorWinWidth * 4, iMirrorWinHeight * 4",
     ("winh = (200 * iOriginalScrSize + 32) >> 6;",
      "winw = (320 * iOriginalScrSize + 32) >> 6;",
      "scr_size = iOriginalScrSize;")),
)


# --- Models of the code the tests check ------------------------------------

def native_viewport(window_w: int, window_h: int, ref_winh: int) -> tuple[int, int]:
    """game_render_begin_cinema_native."""
    ar = window_w / window_h
    return max(1, int(ref_winh * ar + 0.5)), ref_winh


def render_size(vp_w: int, vp_h: int, render_scale: float) -> tuple[int, int]:
    """scene_render_gpu_end_frame (non-readback)."""
    return max(1, int(vp_w * render_scale + 0.5)), max(1, int(vp_h * render_scale + 0.5))


def hud_area(render_w: int, render_h: int, hud_w: int, hud_h: int) -> tuple[float, float]:
    """Pass 2 HUD viewport (x, w) in render pixels."""
    hud_aspect = hud_w / hud_h
    target_aspect = render_w / render_h
    if target_aspect > hud_aspect:
        w = render_h * hud_aspect
        return (render_w - w) * 0.5, w
    return 0.0, float(render_w)


def squeeze(frame_w: int, frame_h: int, winw: int, winh: int) -> float:
    """game_render_composite_mirror_pass."""
    if frame_w * winh > winw * frame_h:
        return (winw * frame_h) / (winh * frame_w)
    return 1.0


def composite_x(px: float, winw: int, factor: float, render_w: int) -> float:
    """NDC x of a winw-frame pixel, then render pixels."""
    ndc = (px / winw * 2.0 - 1.0) * factor
    return (ndc + 1.0) * 0.5 * render_w


WINDOWS = (
    ("4:3", 1024, 768), ("5:4", 1280, 1024), ("16:10", 1920, 1200),
    ("16:9", 1920, 1080), ("16:9 4k", 3840, 2160), ("21:9", 3440, 1440),
    ("32:9", 5120, 1440), ("triple 48:9", 5760, 1080),
)
RENDER_SCALES = (1.0, 1.5, 2.0, 3.0)


def main_windows():
    """Main window sizes 3d.c sets in the view branches: SVGA 640x400 frame
    with scr_size 64..128 step 16, VGA 320x200 with 32..64 step 8."""
    for xmax, ymax, sizes in ((640, 400, range(64, 129, 16)), (320, 200, range(32, 65, 8))):
        for scr in sizes:
            yield xmax, ymax, (320 * scr + 32) >> 6, (200 * scr + 32) >> 6


class GpuNativeMirrorViewsTests(unittest.TestCase):
    """Source checks only: these read the code and cannot run the renderer.

    With "(native)" on, the rear mirror and team-mate views widen the GPU
    main view like the normal single-player view, and the mirror or inset
    picture keeps its SW size and place in the centred HUD area. With
    "(native)" off, or in SW mode, the new calls change nothing.
    """

    def updatescreen(self) -> str:
        return function_code(read("3d.c"), "void updatescreen()")

    def test_reset_runs_first_in_every_frame(self) -> None:
        code = self.updatescreen()
        begin = code.index("game_render_begin_frame(g_pGameRenderer);")
        reset = code.index("game_render_reset_cinema_native(g_pGameRenderer);")
        first_view_test = code.index("if (!Play_View)")
        self.assertLess(begin, reset)
        self.assertLess(reset, first_view_test)
        between = code[begin + len("game_render_begin_frame(g_pGameRenderer);"):reset]
        self.assertEqual(between.strip(), "")

    def test_view_branches_widen_before_the_main_draw_road(self) -> None:
        code = self.updatescreen()
        for name, pass_end, restores in VIEW_BRANCHES:
            with self.subTest(view=name):
                end_at = code.index(pass_end)
                draw_at = code.index(MAIN_DRAW, end_at)
                segment = code[end_at:draw_at]
                native_at = segment.index(NATIVE_CALL)
                self.assertEqual(segment.count(NATIVE_BEGIN), 1)
                self.assertLess(native_at, segment.index(NATIVE_BEGIN))
                for line in restores:
                    self.assertLess(segment.index(line), native_at, line)
                # Nothing between the call and the main draw_road.
                tail = segment[segment.index(NATIVE_BEGIN) + len(NATIVE_BEGIN):]
                self.assertEqual(tail.strip(), "")
        # The team-mate branch's call follows LABEL_20, so it also runs when
        # the team-mate car is out and no mirror pass is drawn.
        label = code.index("LABEL_20:")
        first_native = code.index(NATIVE_BEGIN)
        self.assertLess(label, first_native)
        self.assertEqual(code.count(NATIVE_BEGIN), 4)  # 2 view branches, normal, CINEMA

    def test_native_functions_do_nothing_outside_gpu_mode(self) -> None:
        game_render = read("game_render.c")
        begin = function_code(game_render, "void game_render_begin_cinema_native(")
        first = begin.strip().splitlines()[0]
        self.assertIn("renderer->mode != GAME_RENDER_GPU", first)
        self.assertIn("return;", first)
        reset = function_code(game_render, "void game_render_reset_cinema_native(")
        self.assertRegex(reset, r"if \(renderer->mode == GAME_RENDER_GPU && renderer->gpu\)\s*"
                                r"scene_render_gpu_set_viewport\(renderer->gpu, 0, 0, 0, 0\);")
        self.assertEqual(reset.count("scene_render_gpu_set_viewport"), 1)

    def test_composite_squeezes_x_only_when_the_frame_is_wider(self) -> None:
        code = function_code(read("game_render.c"), "void game_render_composite_mirror_pass(")
        self.assertIn("scene_render_gpu_get_viewport_size(renderer->gpu, &iFrameW, &iFrameH);", code)
        self.assertIn("float fSqueezeX = 1.0f;", code)
        self.assertIn("if ((long long)iFrameW * winh > (long long)winw * iFrameH)", code)
        self.assertIn("fSqueezeX = (ww * (float)iFrameH) / (wh * (float)iFrameW);", code)
        # Every x of the border and the picture, and no y.
        self.assertEqual(code.count("* fSqueezeX"), 5)
        self.assertIn("ndcX[i] = (px[i]/ww*2.0f - 1.0f) * fSqueezeX;", code)
        for corner in ("br", "bl"):
            self.assertEqual(code.count(f"({corner}/ww*2.0f-1.0f) * fSqueezeX"), 2)
        self.assertIn("ndcY[i] = 1.0f - py[i]/wh*2.0f;", code)
        self.assertIn("1.0f-bt/wh*2.0f", code)
        self.assertNotRegex(code, r"/wh\*2\.0f\)?\s*\*\s*fSqueezeX")

    def test_viewport_getter_uses_the_end_of_frame_defaults(self) -> None:
        sources = gpu_renderer_sources.load()
        body = sources.function_body("void scene_render_gpu_get_viewport_size(")
        self.assertIn("(r && r->viewportW > 0) ? r->viewportW : 640", body)
        self.assertIn("(r && r->viewportH > 0) ? r->viewportH : 400", body)
        self.assertIn("void scene_render_gpu_get_viewport_size(const SceneRendererGPU *r,",
                      sources.file_text("scene_render_gpu.h"))
        end_frame = sources.function_body("static bool scene_render_gpu_end_frame_internal(")
        self.assertIn("nativeW = r->viewportW > 0 ? r->viewportW : 640;", end_frame)
        self.assertIn("nativeH = r->viewportH > 0 ? r->viewportH : 400;", end_frame)
        self.assertIn("renderW = (int)(nativeW * rs + 0.5f);", end_frame)
        self.assertIn("hudVp.w = (float)renderH * hudAspect;", end_frame)
        self.assertIn("hudVp.x = ((float)renderW - hudVp.w) * 0.5f;", end_frame)

    def test_main_window_has_the_hud_aspect_at_every_size(self) -> None:
        for xmax, ymax, winw, winh in main_windows():
            with self.subTest(winw=winw, winh=winh):
                self.assertEqual(winw * ymax, winh * xmax)

    def test_native_off_or_not_wider_gives_factor_one(self) -> None:
        for xmax, ymax, winw, winh in main_windows():
            with self.subTest(winw=winw, winh=winh):
                # Viewport 0 after end_mirror_pass: 640x400.
                self.assertEqual(squeeze(640, 400, winw, winh), 1.0)
        # "(native)" on a 16:10 window gives 640x400; narrower windows give
        # a narrower frame, where the HUD and the picture both fill it.
        self.assertEqual(native_viewport(1920, 1200, 400), (640, 400))
        self.assertEqual(squeeze(*native_viewport(1024, 768, 400), 640, 400), 1.0)

    def test_picture_keeps_sw_size_and_place_in_the_hud_area(self) -> None:
        # SW layouts in the 640x400 frame: (x, width) passed by 3d.c; the
        # border's outer edges are x and x+width+2, the picture's x+1 and
        # x+width+1 (game_render_composite_mirror_pass, SW's geometry).
        layouts = {
            "rear mirror": (159, 320), "team-mate inset": (159, 320),
        }
        for label, ww, wh in WINDOWS:
            vp_w, vp_h = native_viewport(ww, wh, 400)
            factor = squeeze(vp_w, vp_h, 640, 400)
            for rs in RENDER_SCALES:
                render_w, render_h = render_size(vp_w, vp_h, rs)
                area_x, area_w = hud_area(render_w, render_h, 640, 400)
                scale = area_w / 640.0  # render pixels per SW pixel in the HUD area
                for name, (x, width) in layouts.items():
                    for edge in (x, x + 1, x + width + 1, x + width + 2):
                        with self.subTest(window=label, render_scale=rs, view=name, edge=edge):
                            gpu = composite_x(edge, 640, factor, render_w)
                            hud = area_x + edge * scale
                            # Equal up to the render size rounding (half a
                            # pixel of renderW spread over the frame).
                            self.assertLess(abs(gpu - hud), 0.26)
                    with self.subTest(window=label, render_scale=rs, view=name, check="width"):
                        gpu_w = (composite_x(x + width + 1, 640, factor, render_w)
                                 - composite_x(x + 1, 640, factor, render_w))
                        self.assertLess(abs(gpu_w - width * scale), 0.26)


if __name__ == "__main__":
    unittest.main()
