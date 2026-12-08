from pathlib import Path
import math
import re
import sys
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parent))

import gpu_renderer_sources  # noqa: E402


REPOSITORY_ROOT = Path(__file__).resolve().parents[1]
ROLLER = REPOSITORY_ROOT / "PROJECTS" / "ROLLER"


def read(name: str) -> str:
    return (ROLLER / name).read_text(encoding="utf-8", errors="replace")


def function_body(text: str, signature: str) -> str:
    """The body of the function definition whose header holds `signature`.

    game_render.c defines the mirror and 2P functions twice: the GPU version
    and, under #if defined(IS_WASM), an empty stub that only casts its
    arguments to void. The stub is skipped."""
    code = gpu_renderer_sources.mask_code(text)
    bodies = []
    for match in re.finditer(re.escape(signature), code):
        opening = code.find("{", match.start())
        semicolon = code.find(";", match.start())
        if opening < 0 or (0 <= semicolon < opening):
            continue  # a declaration or a call
        closing = gpu_renderer_sources.matching_close(code, opening)
        body = text[opening + 1:closing]
        if re.fullmatch(r"(\s*\(void\)\w+;)*\s*", code[opening + 1:closing]):
            continue  # IS_WASM stub
        bodies.append(body)
    assert len(bodies) == 1, f"{signature}: {len(bodies)} definitions"
    return bodies[0]


def code_of(text: str) -> str:
    return gpu_renderer_sources.mask_code(text)


# --- The two projections, as written in the sources the tests check --------

VIEWDIST = 200   # view.c calculateview: default, kept by view modes -1 and 2
YBASE = 115      # 3d.c init_screen


def sw_angles(xbase, scr_size, winw, winh):
    """SW drawtrk3.c: sx = (VIEWDIST*X/Z + xbase)*scr_size/64,
    sy = scr_size*(199 - (VIEWDIST*Y/Z + ybase))/64. Returns the tangents of
    the window edges (left, right, top, bottom) and the horizon row."""
    k = scr_size / 64.0
    left = (0 / k - xbase) / VIEWDIST
    right = (winw / k - xbase) / VIEWDIST
    top = (199 - 0 / k - YBASE) / VIEWDIST
    bottom = (199 - winh / k - YBASE) / VIEWDIST
    return left, right, top, bottom, k * (199 - YBASE)


def gpu_angles(vpW, vpH, scr_size, winh, fov_mult=1.0):
    """GPU build_mvp: fovX = 2*fovScale*fovMult*ss/vpW (same for Y over vpH),
    NDC.y = fovY*Y/Z + shift_y, shift_y = (vpH/2 - ss*(199-centerY))/(vpH/2).
    NDC -1..1 fills the target, which is composited into the winh-high
    inset. Returns the edge tangents and the horizon row in inset pixels."""
    ss = scr_size / 64.0
    fov_x = 2.0 * VIEWDIST * fov_mult * ss / vpW
    fov_y = 2.0 * VIEWDIST * fov_mult * ss / vpH
    shift_y = (vpH * 0.5 - ss * (199 - YBASE)) / (vpH * 0.5)
    left, right = -1.0 / fov_x, 1.0 / fov_x
    top = (1.0 - shift_y) / fov_y
    bottom = (-1.0 - shift_y) / fov_y
    horizon_row = (1.0 - shift_y) * 0.5 * winh
    return left, right, top, bottom, horizon_row


# The two inset views in 3d.c updatescreen, SVGA (scr_size 128) and VGA (64).
# Play_View 2: rear-view mirror, xbase 159, scr_size/2, winw=(320*s)>>6, winh=(200*s)>>7.
# Play_View 1: team-mate inset, xbase 319, scr_size/4, winw=(320*s)>>5, winh=(200*s)>>6.
def inset_views():
    for full in (128, 64):
        s2 = full // 2
        yield ("rear mirror", full, 159, s2, (320 * s2) >> 6, (200 * s2) >> 7, 0.5)
        s1 = full // 4
        yield ("team-mate inset", full, 319, s1, (320 * s1) >> 5, (200 * s1) >> 6, 0.25)


class GpuMirrorViewTests(unittest.TestCase):
    """Source checks only: these read the code and cannot run the renderer.

    The GPU rear-view mirror (Play_View 2) and team-mate inset (Play_View 1)
    use SW's inset window (winw x winh) as the logical viewport and a FOV
    multiplier of 1, so their angles, crop, horizon row and aspect equal SW.
    The mirror slider scales that viewport (1.0 = SW) and is saved under a
    new key so old MirrorFov values are not reinterpreted.
    """

    def test_projection_formulas_are_the_ones_modelled_here(self) -> None:
        drawtrk3 = read("drawtrk3.c")
        self.assertIn("dScreenX1 = dViewDistance1 * fWorldX * dInvZ1 + (double)xbase;", drawtrk3)
        self.assertIn("dScreenY1 = dInvZ1 * (dViewDistance1 * fWorldY) + (double)ybase;", drawtrk3)
        self.assertIn("screen.x = xp * scr_size >> 6;", drawtrk3)
        self.assertIn("iScreenY1 = scr_size * (199 - yp);", drawtrk3)
        mvp = gpu_renderer_sources.load().function_body("static void build_mvp(")
        self.assertIn("float fovX = (2.0f * cam->fovScale * fovMult * ss) / (float)vpW;", mvp)
        self.assertIn("float fovY = (2.0f * cam->fovScale * fovMult * ss) / (float)vpH;", mvp)
        self.assertIn("float horizon_y = ss * (199.0f - (float)proj->centerY);", mvp)
        self.assertIn("float shift_y   = ((float)vpH * 0.5f - horizon_y) / ((float)vpH * 0.5f);", mvp)
        three_d = read("3d.c")
        self.assertIn("ybase = 115;", three_d)
        self.assertIn("winh = (200 * scr_size) >> 7;", three_d)
        self.assertIn("winh = (200 * scr_size) >> 6;", three_d)

    def test_viewport_equal_to_the_sw_window_matches_sw(self) -> None:
        for name, full, xbase, scr, winw, winh, ratio in inset_views():
            with self.subTest(view=name, scr_size=full):
                sw = sw_angles(xbase, scr, winw, winh)
                gpu = gpu_angles(winw, winh, scr, winh)
                # Horizontal: GPU is centred on the window, SW on xbase, which
                # is half a window minus one SW unit; allow that one unit.
                self.assertAlmostEqual(gpu[1] - gpu[0], sw[1] - sw[0], places=9)
                self.assertLessEqual(abs(gpu[0] - sw[0]), 1.0 / VIEWDIST + 1e-12)
                self.assertAlmostEqual(gpu[2], sw[2], places=9)   # top edge
                self.assertAlmostEqual(gpu[3], sw[3], places=9)   # bottom edge
                self.assertAlmostEqual(gpu[4], sw[4], places=9)   # horizon row
                # Equal tangent per pixel on both axes (SW pixels are square).
                self.assertAlmostEqual((gpu[1] - gpu[0]) / winw, (gpu[2] - gpu[3]) / winh, places=12)

    def test_old_viewport_formula_did_not_match_sw(self) -> None:
        # 640*ratio*MirrorFov x 400*ratio*MirrorFov: the aspect is off by 2 at
        # every MirrorFov value, so no slider setting reached SW.
        for name, full, xbase, scr, winw, winh, ratio in inset_views():
            for mirror_fov in (0.75, 1.0):
                with self.subTest(view=name, scr_size=full, mirror_fov=mirror_fov):
                    gpu = gpu_angles(640 * ratio * mirror_fov, 400 * ratio * mirror_fov, scr, winh)
                    per_px_x = (gpu[1] - gpu[0]) / winw
                    per_px_y = (gpu[2] - gpu[3]) / winh
                    self.assertGreater(abs(per_px_y / per_px_x - 1.0), 0.9)

    def test_rear_mirror_angles(self) -> None:
        left, right, top, bottom, horizon = sw_angles(159, 64, 320, 100)
        self.assertAlmostEqual(math.degrees(math.atan(right) - math.atan(left)), 77.3, places=1)
        self.assertAlmostEqual(math.degrees(math.atan(top) - math.atan(bottom)), 27.4, places=1)
        self.assertAlmostEqual(horizon, 84.0)

    def test_slider_widens_both_axes_and_keeps_the_aspect(self) -> None:
        for name, full, xbase, scr, winw, winh, ratio in inset_views():
            base = gpu_angles(winw, winh, scr, winh)
            for step in range(11):
                scale = 1.0 + 0.1 * step
                with self.subTest(view=name, scr_size=full, scale=scale):
                    # Whole-pixel viewports at every slider step.
                    self.assertAlmostEqual(winw * scale, round(winw * scale), places=9)
                    self.assertAlmostEqual(winh * scale, round(winh * scale), places=9)
                    vp_w = int(winw * scale + 0.5)
                    vp_h = int(winh * scale + 0.5)
                    gpu = gpu_angles(vp_w, vp_h, scr, winh)
                    self.assertAlmostEqual((gpu[1] - gpu[0]) / winw, (gpu[2] - gpu[3]) / winh, places=9)
                    self.assertAlmostEqual(gpu[1] - gpu[0], scale * (base[1] - base[0]), places=9)
                    self.assertAlmostEqual(gpu[2], base[2], places=9)  # top edge stays

    def test_begin_mirror_pass_uses_the_sw_window_and_neutral_fov(self) -> None:
        body = function_body(read("game_render.c"), "void game_render_begin_mirror_pass(")
        code = code_of(body)
        self.assertRegex(code, r"\(float\)winw \* fScale")
        self.assertRegex(code, r"\(float\)winh \* fScale")
        self.assertNotRegex(code, r"\b640\b|\b400\b|scrSizeRatio \*")
        self.assertIn("scene_render_gpu_set_viewport(renderer->gpu, 0, 0, vpW, vpH);", code)
        save = code.index("scene_render_gpu_get_fov_multiplier(renderer->gpu)")
        neutral = code.index("scene_render_gpu_set_fov_multiplier(renderer->gpu, 1.0f)")
        self.assertLess(save, neutral)
        self.assertIn("MIRROR_VIEW_SCALE_MIN", code)
        self.assertIn("MIRROR_VIEW_SCALE_MAX", code)

    def test_end_mirror_pass_restores_after_the_flush(self) -> None:
        body = code_of(function_body(read("game_render.c"), "void game_render_end_mirror_pass("))
        flush = body.index("scene_render_gpu_flush_secondary_view(")
        viewport = body.index("scene_render_gpu_set_viewport(renderer->gpu, 0, 0, 0, 0)")
        restore = body.index("scene_render_gpu_set_fov_multiplier(renderer->gpu, renderer->mirrorSavedFovMultiplier)")
        self.assertLess(flush, viewport)
        self.assertLess(flush, restore)

    def test_3d_sets_the_window_before_the_pass_and_a_matching_target(self) -> None:
        three_d = code_of(read("3d.c"))
        for winh_line, begin, end in (
            ("winh = (200 * scr_size) >> 6;", "game_render_begin_mirror_pass(g_pGameRenderer, 0.25f)",
             "iRearViewWinWidth * 4, iRearViewWinHeight * 4"),
            ("winh = (200 * scr_size) >> 7;", "game_render_begin_mirror_pass(g_pGameRenderer, 0.5f)",
             "iMirrorWinWidth * 4, iMirrorWinHeight * 4"),
        ):
            with self.subTest(begin=begin):
                begin_at = three_d.index(begin)
                self.assertLess(three_d.index(winh_line), begin_at)
                # No winw/winh write between the window setup and the pass end.
                end_at = three_d.index(end, begin_at)
                self.assertNotRegex(three_d[begin_at:end_at], r"\bwin[wh]\s*=")
        self.assertIn("iRearViewWinWidth = (320 * scr_size) >> 5;", three_d)
        self.assertIn("iRearViewWinHeight = (200 * scr_size) >> 6;", three_d)
        self.assertIn("iMirrorWinWidth = (320 * scr_size) >> 6;", three_d)
        self.assertIn("iMirrorWinHeight = (200 * scr_size) >> 7;", three_d)

    def test_other_secondary_views_are_unchanged(self) -> None:
        game_render = read("game_render.c")
        two_p = code_of(function_body(game_render, "void game_render_begin_2p_pass("))
        self.assertIn("scene_render_gpu_set_viewport(renderer->gpu, 0, 0, 640, 200);", two_p)
        cinema = code_of(function_body(game_render, "void game_render_begin_cinema_pass("))
        self.assertIn("scene_render_gpu_set_viewport(renderer->gpu, 0, 0, winwCinema, winhCinema);", cinema)
        self.assertNotIn("fov_multiplier", two_p + cinema)

    def test_fov_multiplier_getter(self) -> None:
        sources = gpu_renderer_sources.load()
        body = sources.function_body("float scene_render_gpu_get_fov_multiplier(")
        self.assertIn("r->fovMultiplier", body)
        self.assertIn("float scene_render_gpu_get_fov_multiplier(const SceneRendererGPU *r);",
                      sources.file_text("scene_render_gpu.h"))

    def test_setting_default_range_and_ini_keys(self) -> None:
        roller_h = read("roller.h")
        self.assertIn("#define MIRROR_VIEW_SCALE_MIN  1.0f", roller_h)
        self.assertIn("#define MIRROR_VIEW_SCALE_MAX  2.0f", roller_h)
        self.assertIn("#define MIRROR_VIEW_SCALE_STEP 0.1f", roller_h)
        self.assertIn("float g_fMirrorViewScale = 1.0f;", read("roller.c"))
        rollerinput = read("rollerinput.c")
        # The old key is read and dropped: no assignment in its branch.
        old = re.search(r'InputStringEqualsNoCase\(szName, "MirrorFov"\)\)\s*return 1;', rollerinput)
        self.assertIsNotNone(old)
        new = rollerinput.index('InputStringEqualsNoCase(szName, "MirrorViewScale")')
        self.assertIn("g_fMirrorViewScale =", rollerinput[new:new + 800])
        self.assertIn('"MirrorViewScale=%.1f\\n", g_fMirrorViewScale', rollerinput)
        self.assertNotIn("MirrorFov=", rollerinput)
        for name in ("roller.c", "roller.h", "rollerinput.c", "debug_overlay.c", "game_render.c"):
            with self.subTest(file=name):
                self.assertNotIn("g_fMirrorFov", read(name))

    def test_overlay_slider(self) -> None:
        overlay = read("debug_overlay.c")
        scene = function_body(overlay, "static void DrawSceneFolder(")
        code = code_of(scene)
        self.assertIn("nk_slide_float(pCtx, MIRROR_VIEW_SCALE_MIN, g_fMirrorViewScale,", code)
        self.assertIn("MIRROR_VIEW_SCALE_MAX, MIRROR_VIEW_SCALE_STEP", code)
        # The label names SW only at the lower end, where the view is SW's.
        self.assertIn('"Mirror FOV %.1f%s"', scene)
        self.assertIn('g_fMirrorViewScale < MIRROR_VIEW_SCALE_MIN + MIRROR_VIEW_SCALE_STEP * 0.5f ? " (SW)" : ""', scene)
        # Disable blocks are flat: every Begin is closed before the next opens.
        depth = 0
        for match in re.finditer(r"DisableRows(Begin|End)\(", code):
            depth += 1 if match.group(1) == "Begin" else -1
            self.assertIn(depth, (0, 1))
        self.assertEqual(depth, 0)
        reset = code_of(function_body(overlay, "static void ResetGraphicsSettings("))
        self.assertIn("g_fMirrorViewScale = 1.0f;", reset)


if __name__ == "__main__":
    unittest.main()
