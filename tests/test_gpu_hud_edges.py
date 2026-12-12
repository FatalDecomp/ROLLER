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


def function_code(text: str, signature: str, stub: bool = False) -> str:
    """Blanked code of the one definition whose header holds `signature`.
    game_render.c also has IS_WASM stubs; stub=True selects the stub."""
    code = gpu_renderer_sources.mask_code(text)
    bodies = []
    for match in re.finditer(re.escape(signature), code):
        opening = code.find("{", match.start())
        semicolon = code.find(";", match.start())
        if opening < 0 or (0 <= semicolon < opening):
            continue  # a declaration or a call
        closing = gpu_renderer_sources.matching_close(code, opening)
        body = code[opening + 1:closing]
        is_stub = bool(re.fullmatch(r"(\s*\(void\)\w+;)*\s*(return p(?:Main|Panel);)?\s*", body))
        if is_stub == stub:
            bodies.append(body)
    assert len(bodies) == 1, f"{signature}: {len(bodies)} definitions"
    return bodies[0]


def statements(body: str) -> list[str]:
    return [line.strip() for line in body.splitlines() if line.strip()]


class HudEdgesSettingTests(unittest.TestCase):
    """Source checks only: these read the code and cannot run the game."""

    def test_variable_default_off(self) -> None:
        self.assertIn("bool  g_bHudEdges         = false;", read("roller.c"))
        self.assertIn("extern bool  g_bHudEdges;", read("roller.h"))

    def test_ini_key_load_save(self) -> None:
        rollerinput = read("rollerinput.c")
        load = rollerinput.index('InputStringEqualsNoCase(szName, "HudEdges")')
        self.assertIn("g_bHudEdges = bValue;", rollerinput[load:load + 300])
        self.assertIn('fprintf(fp, "HudEdges=%s\\n", g_bHudEdges ? "On" : "Off");', rollerinput)

    def test_reset_graphics_settings(self) -> None:
        reset = function_code(read("debug_overlay.c"), "static void ResetGraphicsSettings(")
        self.assertIn("g_bHudEdges       = false;", reset)

    def test_checkbox_is_its_own_flat_disabled_block(self) -> None:
        overlay = read("debug_overlay.c")
        self.assertIn('nk_checkbox_label(pCtx, "HUD to screen edges", &bHudEdges)', overlay)
        folder = function_code(overlay, "static void DrawDisplayFolder(")
        end_gpu = folder.index("DisableRowsEnd(pCtx, bNoGPU);")
        box = re.search(r'nk_checkbox_label\(pCtx, "\s*", &bHudEdges\)', folder).start()
        self.assertLess(end_gpu, box)
        self.assertIn("const bool bNoHudEdges = bNoGPU || !g_bRenderNative;", folder)
        self.assertLess(folder.index("DisableRowsBegin(pCtx, bNoHudEdges);"), box)
        self.assertLess(box, folder.index("DisableRowsEnd(pCtx, bNoHudEdges);"))
        depth = 0
        for match in re.finditer(r"DisableRows(Begin|End)\(", folder):
            depth += 1 if match.group(1) == "Begin" else -1
            self.assertIn(depth, (0, 1))
        self.assertEqual(depth, 0)


class HudEdgesLayerTests(unittest.TestCase):
    """The race panel's own HUD layer: the 3d.c hook and the CPU side."""

    def test_3d_hook(self) -> None:
        code = gpu_renderer_sources.mask_code(read("3d.c"))
        self.assertRegex(code, r"draw_smoke\(pSrc, iCarIdx\);\s*"
                               r"if \(replaytype != 2 && \(textures_off & 0x20\) == 0\)\s*"
                               r"test_panel\(game_render_hud_panel_begin\(g_pGameRenderer, pSrc\), iCarIdx\);\s*"
                               r"game_render_hud_panel_end\(g_pGameRenderer\);\s*"
                               r"goto RENDER_UI_ELEMENTS;")
        self.assertEqual(code.count("test_panel("), 1)

    def test_begin_has_no_effect_unless_active(self) -> None:
        body = function_code(read("game_render.c"), "uint8 *game_render_hud_panel_begin(")
        lines = statements(body)
        first_effect = next(i for i, line in enumerate(lines) if "memset(" in line)
        head = "\n".join(lines[:first_effect])
        # Before the first effect only conditions that return pMain, the
        # frame size query and the buffer allocation.
        self.assertNotIn("screen_pointer", head)
        self.assertNotIn("hudPanelUsed", head)
        self.assertNotIn("hudPanelRedirected", head)
        for line in lines[:first_effect]:
            if line.startswith("if (") and "hudPanelBuf" not in line:
                self.assertTrue(line.endswith("return pMain;"), line)
        for condition in ("renderer->mode != GAME_RENDER_GPU", "!g_bHudEdges", "!g_bRenderNative",
                          "renderer->splitScreen", "pMain != scrbuf", "winw != XMAX", "winh != YMAX",
                          "renderer->hudW != 0",
                          "(long long)iFrameW * YMAX <= (long long)XMAX * iFrameH"):
            with self.subTest(condition=condition):
                self.assertIn(condition, head)
        tail = "\n".join(lines[first_effect:])
        self.assertIn("memset(renderer->hudPanelBuf, 0, SCRBUF_MAX_PIXELS);", tail)
        self.assertIn("renderer->hudPanelSavedScreen = screen_pointer;", tail)
        self.assertIn("screen_pointer = renderer->hudPanelBuf;", tail)
        self.assertIn("return renderer->hudPanelBuf;", tail)

    def test_end_restores_only_after_begin_redirected(self) -> None:
        body = statements(function_code(read("game_render.c"), "void game_render_hud_panel_end("))
        self.assertEqual(body[0], "if (!renderer || !renderer->hudPanelRedirected) return;")
        self.assertIn("screen_pointer = renderer->hudPanelSavedScreen;", body)

    def test_wasm_stubs_pass_through(self) -> None:
        game_render = read("game_render.c")
        stub = function_code(game_render, "uint8 *game_render_hud_panel_begin(", stub=True)
        self.assertIn("return pMain;", stub)
        function_code(game_render, "void game_render_hud_panel_end(", stub=True)
        stub = function_code(game_render, "uint8 *game_render_hud_minimap_target(", stub=True)
        self.assertIn("return pPanel;", stub)


class HudEdgesMinimapLayerTests(unittest.TestCase):
    """The minimap's own layer: the func2.c hook and the CPU side."""

    def test_func2_hook(self) -> None:
        code = gpu_renderer_sources.mask_code(read("func2.c"))
        self.assertEqual(code.count("showmap("), 1)
        self.assertIn("showmap(game_render_hud_minimap_target(g_pGameRenderer, byScreenPtr), iCarIndex_1);", code)
        # The only call of showmap, and the last statement of test_panel, so it
        # overdraws everything the panel drew, as the minimap layer does.
        body = function_code(read("func2.c"), "void test_panel(")
        self.assertTrue(statements(body)[-1].startswith("showmap(game_render_hud_minimap_target("))
        for name in sorted(path.name for path in ROLLER.glob("*.c")):
            if name != "func2.c":
                with self.subTest(file=name):
                    self.assertNotIn("showmap(", gpu_renderer_sources.mask_code(read(name)).replace("void showmap(", ""))

    def test_target_has_no_effect_unless_the_panel_layer_is_active(self) -> None:
        body = function_code(read("game_render.c"), "uint8 *game_render_hud_minimap_target(")
        lines = statements(body)
        first_effect = next(i for i, line in enumerate(lines) if "memset(" in line)
        head = "\n".join(lines[:first_effect])
        self.assertNotIn("hudMinimapUsed", head)
        self.assertNotIn("screen_pointer", head)
        self.assertIn("!renderer->hudPanelRedirected) return pPanel;", head)
        self.assertIn("pPanel != renderer->hudPanelBuf) return pPanel;", head)
        for line in lines[:first_effect]:
            if line.startswith("if (") and "hudMinimapBuf" not in line:
                self.assertTrue(line.endswith("return pPanel;"), line)
        tail = "\n".join(lines[first_effect:])
        self.assertIn("memset(renderer->hudMinimapBuf, 0, SCRBUF_MAX_PIXELS);", tail)
        self.assertIn("renderer->hudMinimapUsed = true;", tail)
        self.assertIn("return renderer->hudMinimapBuf;", tail)
        self.assertNotIn("screen_pointer", tail)

    def test_showmap_writes_only_through_its_pointer_and_clips_to_the_window(self) -> None:
        function_c = read("function.c")
        graphics_c = read("graphics.c")
        showmap = function_code(function_c, "void showmap(")
        compout = function_code(graphics_c, "void compout(")
        line = function_code(graphics_c, "void line(")
        for name, body in (("showmap", showmap), ("compout", compout), ("line", line)):
            with self.subTest(function=name):
                self.assertNotRegex(body, r"\bscrbuf\b")
                self.assertNotIn("screen_pointer", body)
        # Lines are clipped to winw x winh (= XMAX x YMAX while the layer is
        # active), the 3 x 3 player marker pixels are checked against them, and
        # the layer has the stride of the panel layer, winw.
        self.assertIn("iY0 < winh", compout)
        self.assertIn("iX0 < winw", compout)
        self.assertIn("iCurrentX < iWinWidth && iMarkerY >= 0 && iMarkerY < winh", showmap)
        self.assertIn("pScrPtr[iCurrentX + iWinWidth * iMarkerY]", showmap)
        self.assertIn("iWinWidth = winw;", showmap)
        # The map centre in HUD units: x 38, y 160.
        self.assertIn("scr_size * ((int)dRotatedX + 38)", showmap)
        self.assertIn("scr_size * (160 - (int)dRotatedY_1)", showmap)

    def test_frame_hand_over(self) -> None:
        game_render = read("game_render.c")
        begin = function_code(game_render, "void game_render_begin_frame(")
        self.assertIn("renderer->hudPanelUsed = false;", begin)
        self.assertIn("renderer->hudMinimapUsed = false;", begin)
        end = function_code(game_render, "void game_render_end_frame(")
        hud = end.index("scene_render_gpu_set_hud_buffer(renderer->gpu,")
        panel = end.index("scene_render_gpu_set_hud_panel_buffer(renderer->gpu,")
        minimap = end.index("scene_render_gpu_set_hud_minimap_buffer(renderer->gpu,")
        frame = end.index("scene_render_gpu_end_frame(renderer->gpu);")
        self.assertLess(hud, panel)
        self.assertLess(panel, minimap)
        self.assertLess(minimap, frame)
        self.assertIn("renderer->hudPanelUsed ? renderer->hudPanelBuf : NULL", end)
        self.assertIn("renderer->hudMinimapUsed ? renderer->hudMinimapBuf : NULL", end)
        destroy = function_code(game_render, "void game_render_destroy(")
        self.assertIn("free(renderer->hudPanelBuf);", destroy)
        self.assertIn("free(renderer->hudMinimapBuf);", destroy)

    def test_pause_darkening_matches_blankwindow(self) -> None:
        game_render = read("game_render.c")
        darken = function_code(game_render, "void game_render_draw_pause_darken(")
        layer = function_code(game_render, "static void game_render_darken_hud_layer(")
        blank = function_code(read("func2.c"), "void blankwindow(")
        self.assertIn("POLYFLAT(scrbuf, &poly);", blank)
        self.assertIn("poly.iSurfaceType = SURFACE_FLAG_TRANSPARENT | 0x000003;", blank)
        self.assertIn("darkenPoly.iSurfaceType = SURFACE_FLAG_TRANSPARENT | 0x000003;", layer)
        self.assertIn("POLYFLAT(pLayer, &darkenPoly);", layer)
        self.assertIn("game_render_darken_hud_layer(renderer->hudPanelBuf);", darken)
        self.assertIn("game_render_darken_hud_layer(renderer->hudMinimapBuf);", darken)
        self.assertIn("renderer->hudPanelUsed && renderer->hudPanelBuf", darken)
        self.assertIn("renderer->hudMinimapUsed && renderer->hudMinimapBuf", darken)
        # Every pause window darkens the whole HUD with blankwindow(0, 0, 320, 200).
        paused = function_code(read("func2.c"), "void display_paused(")
        self.assertEqual(paused.count("blankwindow(0, 0, 320, 200);"), 4)
        self.assertEqual(paused.count("blankwindow("), 4)
        self.assertRegex(layer, r"int iX2 = 320, iY2 = 200;\s*if \(SVGA_ON\) \{\s*iX2 \*= 2;\s*iY2 \*= 2;")

    def test_panel_code_does_not_write_the_global_hud_buffer(self) -> None:
        func2 = read("func2.c")
        sources = [
            ("func2.c", func2, "void test_panel("),
            ("func2.c", func2, "void print_block("),
            ("func2.c", func2, "void print_damage("),
            ("func2.c", func2, "void print_pos("),
            ("func2.c", func2, "void prt_letter("),
            ("func2.c", func2, "void mini_prt_string("),
            ("func2.c", func2, "void mini_prt_right("),
            ("func2.c", func2, "void prt_right("),
            ("func2.c", func2, "void prt_string("),
            ("func2.c", func2, "void ShowATime("),
            ("function.c", read("function.c"), "void showmap("),
            ("graphics.c", read("graphics.c"), "void compout("),
        ]
        for name, text, signature in sources:
            with self.subTest(function=signature):
                self.assertNotRegex(function_code(text, signature), r"\bscrbuf\b")


class HudEdgesGpuLayerTests(unittest.TestCase):
    """The panel layer's texture in the GPU scene renderer."""

    def test_module_is_built_everywhere_the_renderer_is(self) -> None:
        for name in ("build.zig", "CMakeLists.txt", "roller-core.srclist"):
            with self.subTest(file=name):
                text = (REPOSITORY_ROOT / name).read_text(encoding="utf-8")
                self.assertIn("PROJECTS/ROLLER/scene_render_gpu_hud_panel.c", text)

    def test_set_reset_release(self) -> None:
        sources = gpu_renderer_sources.load()
        self.assertIn("r->hudPanel.srcBuf = buf;",
                      sources.function_body("void scene_render_gpu_set_hud_panel_buffer("))
        self.assertIn("r->hudMinimap.srcBuf = buf;",
                      sources.function_body("void scene_render_gpu_set_hud_minimap_buffer("))
        begin = sources.function_body("void scene_render_gpu_begin_frame(")
        self.assertIn("r->hudPanel.srcBuf   = NULL;", begin)
        self.assertIn("r->hudMinimap.srcBuf = NULL;", begin)
        self.assertIn("scene_gpu_hud_panel_release(r);",
                      sources.function_body("void scene_render_gpu_destroy("))
        release = sources.function_body("void scene_gpu_hud_panel_release(")
        self.assertIn("hud_layer_release(r, &r->hudPanel);", release)
        self.assertIn("hud_layer_release(r, &r->hudMinimap);", release)

    def test_upload_and_draw_order_in_end_frame(self) -> None:
        end = gpu_renderer_sources.load().function_body("static bool scene_render_gpu_end_frame_internal(")
        upload = end.index("scene_gpu_hud_panel_upload(r, &drawHudPanel, &drawHudMinimap)")
        self.assertLess(end.index("drawHUD = true;"), upload)
        self.assertIn("if (drawHUD && !scene_gpu_hud_panel_upload(r, &drawHudPanel, &drawHudMinimap))", end)
        pipeline = end.index("SDL_BindGPUGraphicsPipeline(hrp, r->hudPipeline);")
        layers = end.index("scene_gpu_hud_panel_draw(r, hrp, &hudVp, renderW, renderH,\n"
                           "                                     drawHudPanel, drawHudMinimap);")
        main = end.index("tsb.texture = r->hudOverlayTex;")
        self.assertLess(pipeline, layers)
        self.assertLess(layers, main)
        self.assertLess(layers, end.index("struct { float vigStrength; float _pad[3]; } hpu = { r->vigStrength, {0} };"))
        self.assertIn("if (drawHudPanel || drawHudMinimap)\n            scene_gpu_hud_panel_draw(", end)

    def test_upload_uses_the_hud_size_and_palette(self) -> None:
        sources = gpu_renderer_sources.load()
        body = sources.function_body("static bool hud_layer_upload(")
        self.assertIn("int hw = r->hudSrcW, hh = r->hudSrcH;", body)
        self.assertIn("scene_gpu_indexed_to_rgba(pLayer->srcBuf, palette, mapped, hw * hh);", body)
        self.assertIn("*pDraw = true;", body)
        both = sources.function_body("bool scene_gpu_hud_panel_upload(")
        self.assertIn("hud_layer_upload(r, &r->hudPanel, pDrawPanel)", both)
        self.assertIn("hud_layer_upload(r, &r->hudMinimap, pDrawMinimap)", both)

    def test_draw_discards_transparent_texels(self) -> None:
        body = gpu_renderer_sources.load().function_body("void scene_gpu_hud_panel_draw(")
        self.assertIn("const float hpu[4] = { 0.0f, 0.0f, 0.0f, 0.0f };", body)
        self.assertIn(".sampler = r->samplerNearest", body)
        self.assertIn(".texture = r->hudPanel.tex", body)
        self.assertIn(".texture = r->hudMinimap.tex", body)
        shader = (ROLLER / "shaders" / "game_hud_pixel.hlsl").read_text(encoding="utf-8")
        self.assertIn("if (vigStrength <= 0.0) discard;", shader)

    def test_minimap_is_drawn_whole_with_the_left_group_after_the_panel(self) -> None:
        text = read("scene_render_gpu_hud_panel.c")
        self.assertIn("static const HudBandRect s_hudMinimapBand = { 0, 320, 0, 200, HUD_BAND_LEFT };", text)
        body = gpu_renderer_sources.load().function_body("void scene_gpu_hud_panel_draw(")
        panel = body.index("afGroupX, s_aHudBands,")
        minimap = body.index("afGroupX, &s_hudMinimapBand, 1);")
        self.assertLess(panel, minimap)
        self.assertLess(body.index("if (drawPanel) {"), panel)
        self.assertLess(panel, body.index("if (drawMinimap) {"))
        self.assertLess(body.index("if (drawMinimap) {"), minimap)


# --- Band placement, ported from scene_render_gpu_hud_panel.c --------------

LEFT, MIDDLE, RIGHT = "LEFT", "MIDDLE", "RIGHT"
BANDS = [  # x0, x1, y0, y1 in 320 x 200 HUD units, group
    (0, 80, 0, 178, LEFT), (0, 66, 178, 197, LEFT), (0, 80, 197, 200, LEFT),
    (80, 240, 0, 178, MIDDLE), (80, 240, 197, 200, MIDDLE),
    (66, 240, 178, 197, RIGHT), (240, 320, 0, 200, RIGHT),
]
MARGIN = 0

# Panel elements in HUD units (x0, x1, y0, y1) from func2.c test_panel and
# the decoded panel files, with the group they must move with.
ELEMENTS = [
    ("POS panel block 21", 0, 80, 8, 50, LEFT),
    ("position digits 2-digit widest", 40, 78, 12, 48, LEFT),
    ("names", 4, 74, 9, 50, LEFT),
    ("lives icons (7)", 8, 54, 54, 193, LEFT),
    ("cheat ammo bars", 0, 32, 196, 200, LEFT),
    ("time trial lap list", 8, 80, 8, 54, LEFT),
    ("timing block", 93, 218, 4, 44, MIDDLE),
    ("lap box block 20", 268, 303, 5, 25, RIGHT),
    ("lap label block 19", 253, 312, 21, 30, RIGHT),
    ("lap digits 2-digit", 260, 310, 25, 61, RIGHT),
    ("damage car block 0", 240, 319, 128, 198, RIGHT),
    ("speed digits", 276, 320, 155, 173, RIGHT),
    ("speed unit", 295, 310, 172, 179, RIGHT),
    ("gear", 306, 313, 181, 196, RIGHT),
    ("kills 1 icon", 220, 239, 178, 197, RIGHT),
    ("kills 8 icons", 66, 239, 178, 197, RIGHT),
    ("kills 9+", 176, 222, 178, 197, RIGHT),
]

WINDOWS = (("4:3", 1024, 768), ("16:10", 1920, 1200), ("16:9", 1920, 1080),
           ("21:9", 3440, 1440), ("32:9", 5120, 1440), ("48:9", 5760, 1080))
RENDER_SCALES = (1.0, 1.5, 2.0, 3.0)
MODES = (("SVGA", 640, 400), ("VGA", 320, 200))


def frame(window_w, window_h, xmax, ymax, rs):
    vp_w = max(1, int(ymax * (window_w / window_h) + 0.5))  # begin_cinema_native
    render_w, render_h = int(vp_w * rs + 0.5), int(ymax * rs + 0.5)
    hud_w = render_h * (xmax / ymax)
    hud_x = (render_w - hud_w) * 0.5 if render_w / render_h > xmax / ymax else 0.0
    if render_w / render_h <= xmax / ymax:
        hud_w = float(render_w)
    return render_w, render_h, math.floor(hud_x), hud_w


def group_x(render_w, hud_x, hud_w, scale):
    margin = MARGIN * scale
    left = math.floor(margin)
    right = math.floor(render_w - hud_w - margin)
    return {MIDDLE: hud_x, LEFT: min(left, hud_x), RIGHT: max(right, hud_x)}


def first_pixel(edge):
    return math.ceil(edge - 0.5)


MINIMAP_BAND = [(0, 320, 0, 200, LEFT)]


def band_pixels(xmax, ymax, render_w, render_h, hud_x, hud_w, bands=None):
    """Per band: group, layer x, scissor (x0, x1, y0, y1), as the C code."""
    scale_x, scale_y = hud_w / xmax, render_h / ymax
    unit_x, unit_y = xmax / 320, ymax / 200
    gx = group_x(render_w, hud_x, hud_w, scale_x)
    out = []
    for x0, x1, y0, y1, group in (BANDS if bands is None else bands):
        fx = gx[group]
        sx0 = min(max(first_pixel(fx + x0 * unit_x * scale_x), 0), render_w)
        sx1 = min(max(first_pixel(fx + x1 * unit_x * scale_x), 0), render_w)
        sy0 = min(max(first_pixel(y0 * unit_y * scale_y), 0), render_h)
        sy1 = min(max(first_pixel(y1 * unit_y * scale_y), 0), render_h)
        out.append((group, fx, (sx0, sx1, sy0, sy1), (x0 * unit_x, x1 * unit_x, y0 * unit_y, y1 * unit_y)))
    return out


class HudEdgesBandTests(unittest.TestCase):
    """The band table and its placement (numbers ported from the C code)."""

    def test_table_in_the_source(self) -> None:
        text = read("scene_render_gpu_hud_panel.c")
        self.assertIn("#define SCENE_GPU_HUD_EDGE_MARGIN 0", text)
        self.assertIn("#define HUD_KILLS_X0 66", text)
        self.assertIn("#define HUD_KILLS_Y0 178", text)
        self.assertIn("#define HUD_KILLS_Y1 197", text)
        start = text.index("static const HudBandRect s_aHudBands[] = {")
        rows = re.findall(r"\{\s*(\w+),\s*(\w+),\s*(\w+),\s*(\w+),\s*HUD_BAND_(\w+)\s*\}",
                          text[start:text.index("};", start)])
        names = {"HUD_KILLS_X0": 66, "HUD_KILLS_Y0": 178, "HUD_KILLS_Y1": 197}
        table = [tuple(names.get(v, None) if v in names else int(v) for v in row[:4]) + (row[4],)
                 for row in rows]
        self.assertEqual(table, BANDS)

    def test_kills_and_panel_numbers_in_the_panel_code(self) -> None:
        func2 = read("func2.c")
        self.assertIn("winw * ((178 * scr_size) >> 6) + winw - ((iRacePosition * scr_size) >> 6)", func2)
        self.assertIn("iRacePosition = 100;", func2)
        self.assertIn("iRacePosition += 22;", func2)
        self.assertIn("winw * (scr_size << 7 >> 6) + winw - ((80 * scr_size) >> 6)", func2)
        self.assertIn("game_render_print_block(g_pGameRenderer, 2, 21, &byRaceScreenPtr[winw * ((8 * scr_size) >> 6)]);", func2)
        self.assertIn("iBaseXPos = 157;", func2)
        # 8 kills at most as icons: the 8th icon's left edge is unit 66.
        self.assertIn("Car[uiCarDataOffset5 / 0x134].byKills >= 9u", func2)
        self.assertEqual(320 - (100 + 22 * 7), 66)

    def test_bands_cover_the_layer_once(self) -> None:
        seen = {}
        for x0, x1, y0, y1, group in BANDS:
            for x in range(x0, x1):
                for y in range(y0, y1):
                    self.assertNotIn((x, y), seen)
                    seen[(x, y)] = group
        self.assertEqual(len(seen), 320 * 200)

    def test_elements_lie_in_their_group(self) -> None:
        group_of = {}
        for x0, x1, y0, y1, group in BANDS:
            for x in range(x0, x1):
                for y in range(y0, y1):
                    group_of[(x, y)] = group
        for name, x0, x1, y0, y1, group in ELEMENTS:
            with self.subTest(element=name):
                groups = {group_of[(x, y)] for x in range(x0, x1) for y in range(y0, y1)}
                self.assertEqual(groups, {group})

    def test_placement(self) -> None:
        for mode, xmax, ymax in MODES:
            for label, ww, wh in WINDOWS:
                for rs in RENDER_SCALES:
                    with self.subTest(mode=mode, window=label, render_scale=rs):
                        render_w, render_h, hud_x, hud_w = frame(ww, wh, xmax, ymax, rs)
                        bands = band_pixels(xmax, ymax, render_w, render_h, hud_x, hud_w)
                        wider = render_w / render_h > xmax / ymax
                        covered = set()
                        for group, fx, (sx0, sx1, sy0, sy1), (u0, u1, v0, v1) in bands:
                            scale_x, scale_y = hud_w / xmax, render_h / ymax
                            # Every pixel in the scissor shows a texel of its own band.
                            for px in (sx0, sx1 - 1):
                                texel = (px + 0.5 - fx) / scale_x
                                self.assertGreaterEqual(texel, u0 - 1e-9)
                                self.assertLess(texel, u1 + 1e-9)
                            for py in (sy0, sy1 - 1):
                                texel = (py + 0.5) / scale_y
                                self.assertGreaterEqual(texel, v0 - 1e-9)
                                self.assertLess(texel, v1 + 1e-9)
                            # No pixel drawn by two bands.
                            for px in range(sx0, sx1):
                                for py in (sy0, sy1 - 1):
                                    self.assertNotIn((px, py), covered)
                            for px in range(sx0, sx1):
                                for py in range(sy0, sy1):
                                    covered.add((px, py))
                        lefts = [b for b in bands if b[0] == LEFT]
                        rights = [b for b in bands if b[0] == RIGHT]
                        middles = [b for b in bands if b[0] == MIDDLE]
                        # The middle group stays where the HUD is.
                        self.assertTrue(all(b[1] == hud_x for b in middles))
                        if wider:
                            self.assertEqual(min(b[2][0] for b in lefts), 0)        # flush left
                            self.assertEqual(max(b[2][1] for b in rights), render_w)  # flush right
                            self.assertEqual(hud_x, math.floor((render_w - hud_w) / 2))
                        else:
                            self.assertTrue(all(b[1] == hud_x for b in bands))
                        # Same number of pixels as the HUD area (nothing lost).
                        self.assertEqual(len(covered), sum((b[2][1] - b[2][0]) * (b[2][3] - b[2][2]) for b in bands))

    def test_seams_fall_between_pixel_centres_for_svga(self) -> None:
        for label, ww, wh in WINDOWS:
            for rs in RENDER_SCALES:
                render_w, render_h, hud_x, hud_w = frame(ww, wh, 640, 400, rs)
                if render_w * 400 <= 640 * render_h:
                    continue  # not wider than 8:5: the layer is not used (game_render_hud_panel_begin)
                for group, fx, scissor, (u0, u1, v0, v1) in band_pixels(640, 400, render_w, render_h, hud_x, hud_w):
                    scale = hud_w / 640
                    for edge in (fx + u0 * scale, fx + u1 * scale, v0 * scale, v1 * scale):
                        with self.subTest(window=label, render_scale=rs, edge=edge):
                            # An edge on a whole pixel: no pixel centre on it.
                            self.assertAlmostEqual(edge, round(edge), places=6)

    def test_minimap_layer_placement(self) -> None:
        """The minimap layer is one rectangle at the left group's x: the whole
        layer moves together, unlike the panel's bands."""
        for mode, xmax, ymax in MODES:
            for label, ww, wh in WINDOWS:
                for rs in RENDER_SCALES:
                    with self.subTest(mode=mode, window=label, render_scale=rs):
                        render_w, render_h, hud_x, hud_w = frame(ww, wh, xmax, ymax, rs)
                        panel = band_pixels(xmax, ymax, render_w, render_h, hud_x, hud_w)
                        (group, fx, (sx0, sx1, sy0, sy1), (u0, u1, v0, v1)), = band_pixels(
                            xmax, ymax, render_w, render_h, hud_x, hud_w, MINIMAP_BAND)
                        scale_x, scale_y = hud_w / xmax, render_h / ymax
                        self.assertEqual(group, LEFT)
                        self.assertEqual((u0, u1, v0, v1), (0, xmax, 0, ymax))
                        # The same x as the panel's left bands, so a minimap
                        # pixel lies where the panel pixel at its position does.
                        for band in panel:
                            if band[0] == LEFT:
                                self.assertEqual(band[1], fx)
                        # Whole layer: the first and last pixel show columns 0 and
                        # xmax - 1 (nearest sampling), rows 0 and ymax - 1.
                        self.assertEqual(math.floor((sx0 + 0.5 - fx) / scale_x), 0)
                        self.assertEqual(math.floor((sx1 - 1 + 0.5 - fx) / scale_x), xmax - 1)
                        self.assertEqual(math.floor((sy0 + 0.5) / scale_y), 0)
                        self.assertEqual(math.floor((sy1 - 1 + 0.5) / scale_y), ymax - 1)
                        # As many pixels as the HUD area the panel's bands cover.
                        area = sum((b[2][1] - b[2][0]) * (b[2][3] - b[2][2]) for b in panel)
                        self.assertEqual((sx1 - sx0) * (sy1 - sy0), area)
                        wider = render_w / render_h > xmax / ymax
                        if wider:
                            self.assertEqual(sx0, 0)  # flush with the left window edge

    def test_draw_code(self) -> None:
        sources = gpu_renderer_sources.load()
        body = sources.function_body("void scene_gpu_hud_panel_draw(")
        self.assertIn("afGroupX[HUD_BAND_MIDDLE] = pHudVp->x;", body)
        self.assertIn("afGroupX[HUD_BAND_LEFT]   = floorf(fMargin);", body)
        self.assertIn("afGroupX[HUD_BAND_RIGHT]  = floorf((float)renderW - pHudVp->w - fMargin);", body)
        self.assertIn("SDL_SetGPUScissor(hrp, &full);", body)
        rects = sources.function_body("static void hud_draw_rects(")
        self.assertIn("SDL_SetGPUScissor(hrp, &scissor);", rects)
        self.assertIn("vp.x = fX;", rects)
        first = sources.function_body("static int hud_first_pixel(")
        self.assertIn("return (int)ceilf(fEdge - 0.5f);", first)
        end = sources.function_body("static bool scene_render_gpu_end_frame_internal(")
        snap = end.index("hudVp.x = floorf(hudVp.x);")
        self.assertLess(end.index("if (drawHudPanel || drawHudMinimap)\n            hudVp.x"), snap + 1)
        self.assertLess(snap, end.index("SDL_SetGPUViewport(hrp, &hudVp);"))


if __name__ == "__main__":
    unittest.main()
