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


def function_body(text: str, signature: str) -> str:
    """The body of a top-level function: up to the first closing brace in column 0."""
    start = text.index(signature)
    opening = text.index("{", start)
    closing = text.index("\n}", opening)
    return text[opening + 1:closing]


def code_of(text: str) -> str:
    return gpu_renderer_sources.mask_code(text)


def squash(text: str) -> str:
    return re.sub(r"\s+", "", text)


class WinnerScreenHardwareTests(unittest.TestCase):
    """Source checks only: these read the code and cannot run the renderer.

    In hardware mode the winner screen (func3.c) draws through the GPU menu
    renderer: winner.bm as background, the car where and how DrawCar draws it,
    the driver name on top, the menu renderer's fade. Otherwise the software
    path runs as before.
    """

    def test_path_is_chosen_once_from_the_menu_renderer(self) -> None:
        enter = code_of(function_body(read("func3.c"), "void WinnerScreenEnter("))
        self.assertIn("iWinnerScreenUseMenuRenderer = GetMenuRenderer() && "
                      "menu_render_uses_gpu(GetMenuRenderer());", enter)
        # The SW path gets a SW-only scene; the GPU path none.
        self.assertIn("scene = iWinnerScreenUseMenuRenderer ? NULL : scene_render_create(NULL, NULL);", enter)
        self.assertNotIn("ROLLERGetGPUDevice", enter)
        raw = function_body(read("func3.c"), "void WinnerScreenEnter(")
        self.assertLess(raw.index('setpal("winner.pal");'), raw.index("if (iWinnerScreenUseMenuRenderer) {"))
        self.assertIn("menu_render_load_blocks(GetMenuRenderer(), 0, front_vga[0], palette);", enter)
        self.assertIn("menu_render_load_blocks(GetMenuRenderer(), 1, front_vga[1], palette);", enter)
        self.assertIn("menu_render_load_car_mesh_variant(GetMenuRenderer(), carDesign, byFlags & 1, palette);",
                      enter)

    def test_software_drawing_is_unchanged(self) -> None:
        update = function_body(read("func3.c"), "int WinnerScreenUpdate(")
        sw = update[update.index("} else {"):update.index("if (SnapshotShouldStop())")]
        for line in (
            "memcpy(scrbuf, front_vga[0], 4 * uiDWordCount);",
            "scene_render_set_target(pWinnerScreenScene, scrbuf, winw, winw, winh);",
            "scene_render_set_viewport(pWinnerScreenScene, 0, 115, winw, winh - 115);",
            "DrawCar(pWinnerScreenScene, iWinnerScreenCarDesign, 2200.0, 512, byWinnerScreenAnimFrame);",
            "front_text(front_vga[1], driver_names[result_order[0]], font3_ascii, font3_offsets, 320, 120, 0x8Fu, 1u);",
            "copypic(scrbuf, screen);",
        ):
            self.assertIn(line, sw)
        self.assertIn("fade_palette_begin(32);", update)
        self.assertIn("fade_palette_begin(0);", update)

    def test_software_fade_out_matches_func3_finish_fade_out(self) -> None:
        func3 = read("func3.c")
        finish = code_of(function_body(func3, "static int Func3FinishFadeOut("))
        self.assertIn("if (!Func3PaletteFadeComplete())", finish)
        self.assertIn("*pePhase = eFUNC3_SCREEN_PHASE_DONE;", finish)
        fade = code_of(function_body(func3, "static int WinnerScreenFadeComplete("))
        self.assertIn("return Func3PaletteFadeComplete();", fade)
        update = code_of(function_body(func3, "int WinnerScreenUpdate("))
        out = update[update.index("if (eWinnerScreenPhase == eFUNC3_SCREEN_PHASE_FADE_OUT) {"):]
        self.assertIn("if (!WinnerScreenFadeComplete())", out)
        self.assertIn("eWinnerScreenPhase = eFUNC3_SCREEN_PHASE_DONE;", out)

    def test_gpu_draw_uses_the_software_scene_values(self) -> None:
        body = code_of(function_body(read("func3.c"), "static void WinnerScreenDrawMenuRenderer("))
        for field in (".carDesign = iWinnerScreenCarDesign,", ".bodyVariant = byWinnerScreenAnimFrame,",
                      ".distance = 2200.0f,", ".angle = 512,", ".viewportX = 0,", ".viewportY = 115,",
                      ".viewportW = winw,", ".viewportH = winh - 115,"):
            self.assertIn(field, body)
        order = ["menu_render_begin_frame(pRenderer);", "menu_render_begin_fade(pRenderer, 1, 32);",
                 "menu_render_background(pRenderer, 0);", "menu_render_draw_car_scene(pRenderer, &carScene);",
                 "menu_render_set_layer(pRenderer, MENU_LAYER_FOREGROUND);",
                 "menu_render_text(pRenderer, 1, driver_names[result_order[0]], font3_ascii, font3_offsets,",
                 "menu_render_end_frame(pRenderer);"]
        positions = [body.index(item) for item in order]
        self.assertEqual(positions, sorted(positions))
        self.assertNotIn("UpdateSDLWindow", body)
        self.assertNotIn("copypic", body)

    def test_menu_renderer_gpu_query_and_dispatch(self) -> None:
        menu = code_of(read("menu_render.c"))
        uses = function_body(read("menu_render.c"), "int menu_render_uses_gpu(")
        self.assertIn("menu_render_ensure_pending_gpu(renderer);", uses)
        self.assertIn("return renderer->pendingMode == MENU_RENDER_GPU && renderer->gpu != NULL;", uses)
        begin = function_body(read("menu_render.c"), "void menu_render_begin_frame(")
        self.assertIn("menu_render_ensure_pending_gpu(renderer);", begin)
        self.assertEqual(menu.count("menu_render_gpu_create(renderer->device, renderer->window)"), 1)
        scene = function_body(read("menu_render.c"), "void menu_render_draw_car_scene(")
        self.assertIn("menu_render_gpu_draw_car_scene(renderer->gpu, scene);", scene)
        self.assertIn("menu_render_sw_draw_car_scene(renderer->sw, scene);", scene)

    def test_software_car_scene_is_the_winner_screen_call(self) -> None:
        body = function_body(read("menu_render_software.c"), "void menu_render_sw_draw_car_scene(")
        self.assertIn("scene_render_set_target(sw->scene, scrbuf, winw, winw, winh);", body)
        self.assertIn("DrawCar(sw->scene, scene->carDesign, scene->distance, scene->angle,", body)
        self.assertIn("(char)scene->bodyVariant);", body)

    def test_view_rows_are_calculatetransform(self) -> None:
        transform = function_body(read("transfrm.c"), "void calculatetransform(")
        rows = function_body(read("menu_render_gpu.c"), "static void CarSceneViewRows(")
        for n in range(1, 9):
            original = re.search(r"\bvk%d = (.*?);" % n, transform).group(1)
            self.assertIn("vk[%d] = %s;" % (n - 1, original), rows, "vk%d" % n)
        self.assertIn("vk[8] = (float)(double)tsin[iElevation];", rows)

    def test_model_terms_are_drawcar_terms(self) -> None:
        draw_car = squash(function_body(read("func3.c"), "void DrawCar("))
        mvp = squash(function_body(read("menu_render_gpu.c"), "static void CarSceneMvp("))
        names = {"m00": "fRotMat00", "m01": "fRotMat01", "m02": "fRotMat02", "m11": "fRotMat11",
                 "m12": "fRotMat12", "m21": "fRotMat21", "m10": "fRotMat10", "m22": "fRotMat22"}
        for short, long in names.items():
            term = re.search(r"float%s=(.*?);" % short, mvp).group(1)
            original = term.replace("iYaw", "iYaw_").replace("iPitch", "Car[0].nPitch") \
                .replace("iRoll", "Car[0].nRoll").replace("iYaw_", "iYaw")
            for other_short, other_long in names.items():
                original = re.sub(r"\b%s\b" % other_short, other_long, original)
            self.assertIn("%s=%s;" % (long, original), draw_car.replace("(float)dCosYaw", "tcos[iYaw]"),
                          short)
        self.assertIn("(cheat_mode&CHEAT_MODE_TINY_CARS)?0.25f:1.0f", mvp)

    def test_projection_is_the_software_projection(self) -> None:
        mvp = squash(function_body(read("menu_render_gpu.c"), "static void CarSceneMvp("))
        self.assertIn("2.0f*k*d/w,0.0f,0.0f,0.0f,", mvp)
        self.assertIn("0.0f,2.0f*k*d/h,0.0f,0.0f,", mvp)
        self.assertIn("2.0f*k*(float)xbase/w-1.0f,1.0f-2.0f*k*(199.0f-(float)ybase)/h,zA,1.0f,", mvp)
        self.assertIn("floatk=(float)scr_size/64.0f;", mvp)
        self.assertIn("floatd=(float)VIEWDIST;", mvp)
        self.assertIn("floatworldX=-s->distance*tcos[iAngle];", mvp)
        self.assertIn("floatworldZ=s->distance*tsin[iAngle];", mvp)
        draw_car = squash(function_body(read("func3.c"), "void DrawCar("))
        self.assertIn("worldx=-fDistance*tcos[iAngle];", draw_car)
        self.assertIn("worldz=fDistance*tsin[iAngle];", draw_car)
        self.assertIn("calculatetransform(-1,0,-iAngle&0x3FFF,0,worldx,0.0,worldz,0.0,0.0,0.0);", draw_car)

    def test_gpu_scene_draw_targets_the_software_viewport(self) -> None:
        body = function_body(read("menu_render_gpu.c"), "void menu_render_gpu_draw_car_scene(")
        for line in ("cmd->vpX = (float)s->viewportX;", "cmd->vpY = (float)s->viewportY;",
                     "cmd->vpW = (float)s->viewportW;", "cmd->vpH = (float)s->viewportH;",
                     "CarSceneMvp(s, cmd->mvp);", "cmd->ePipeline = MESH_PIPELINE_CAR;"):
            self.assertIn(line, body)
        self.assertIn("r->loadedBodyVariant != (s->bodyVariant & 1)", body)

    def test_menu_mesh_cache_keys_on_the_body_variant(self) -> None:
        load = function_body(read("menu_render_gpu.c"), "void menu_render_gpu_load_car_mesh_variant(")
        self.assertIn("r->loadedBodyVariant == bodyVariant", load)
        self.assertIn("r->loadedBodyVariant = bodyVariant;", load)
        self.assertIn("car_mesh_gpu_build_body(carIdx, 0, bodyVariant, pal, wantAdvanced, &atlasInfo,", load)
        plain = function_body(read("menu_render_gpu.c"), "void menu_render_gpu_load_car_mesh(")
        self.assertIn("menu_render_gpu_load_car_mesh_variant(r, carIdx, 0, pal);", plain)

    def test_drawcar_animation_rule(self) -> None:
        # DrawCar: wheel entries (index < 4) frame 0, body variants byAnimFrame & 1.
        draw_car = function_body(read("func3.c"), "void DrawCar(")
        self.assertIn("iAnimFrame = byAnimFrame & 1;", draw_car)
        self.assertIn("if ((uint8)uiTex >= 4u)", draw_car)
        self.assertIn("uiTex = pAnms[(uint8)uiTex].framesAy[iAnimFrame];", draw_car)
        self.assertIn("uiTex = pAnms[(uint8)uiTex].framesAy[0];", draw_car)


if __name__ == "__main__":
    unittest.main()
