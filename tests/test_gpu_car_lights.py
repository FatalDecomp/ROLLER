"""Brake light state (car_lights.c) and the lit atlas choice in the hardware
car draw (game_render_hardware.c).

Source checks plus a Python copy of the derived (speed) brake rule, run on
speed sequences shaped like the game's braking, coasting and accelerating,
including replay speeds read with the original's 0x2FF mask.
"""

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


def read_root(name: str) -> str:
    return (REPOSITORY_ROOT / name).read_text(encoding="utf-8", errors="replace")


def code_of(text: str) -> str:
    return gpu_renderer_sources.mask_code(text)


def function_body(text: str, signature: str) -> str:
    start = text.index(signature)
    opening = text.index("{", start)
    closing = text.index("\n}", opening)
    return text[opening + 1:closing]


def define(name: str) -> float:
    match = re.search(r"#define %s\s+([0-9.]+)f?" % name, read("car_lights.h"))
    return float(match.group(1))


HOLD = int(define("CAR_LIGHTS_HOLD_TICKS"))
WINDOW = int(define("CAR_LIGHTS_WINDOW_TICKS"))
MAX_GAP = int(define("CAR_LIGHTS_MAX_GAP_TICKS"))
FRACTION = define("CAR_LIGHTS_BRAKE_FRACTION")
MAX_STEP = define("CAR_LIGHTS_MAX_SPEED_STEP")
HISTORY = WINDOW + MAX_GAP + 2


class SpeedRule:
    """Python copy of the derived branch of car_lights_brake_on()."""

    def __init__(self, rate: float) -> None:
        self.rate = rate
        self.samples = []
        self.last_tick = None
        self.last_brake = None

    def step(self, tick: int, speed: float) -> bool:
        if self.last_tick is not None and tick == self.last_tick:
            raise AssertionError("one sample per tick in these sequences")
        if self.last_tick is None or tick < self.last_tick or tick - self.last_tick > MAX_GAP:
            self.samples = []
            self.last_brake = None
        speed = abs(speed)
        if self.samples and abs(speed - self.samples[-1][1]) > MAX_STEP:
            self.samples = []
        if len(self.samples) == HISTORY:
            self.samples.pop(0)
        self.samples.append((tick, speed))
        braking = False
        for old_tick, old_speed in reversed(self.samples[:-1]):
            span = tick - old_tick
            if span >= WINDOW:
                braking = old_speed - speed >= FRACTION * self.rate * span
                break
        if braking:
            self.last_brake = tick
        self.last_tick = tick
        return self.last_brake is not None and tick - self.last_brake < HOLD


# AUTO (design 0): top gear 260, drag 5.7 (engines.c, checked below).
AUTO_TOP = 260.0
AUTO_DRAG = 5.6999998
BRAKE_RATE = AUTO_TOP / (AUTO_DRAG * 36.0)     # Decelerate, level road
COAST_RATE = AUTO_TOP / (AUTO_DRAG * 256.0)    # FreeWheel, level road


def run(speeds, replay=False, rate=BRAKE_RATE):
    rule = SpeedRule(rate)
    out = []
    for tick, speed in enumerate(speeds):
        if replay:
            speed = int(abs(speed)) & 0x2FF   # replay.c write (int) and read (mask)
        out.append(rule.step(tick, speed))
    return out


def ramp(start, per_tick, ticks):
    return [max(0.0, start - per_tick * i) for i in range(ticks)]


class DerivedRuleTests(unittest.TestCase):

    def test_engine_values_used_here(self) -> None:
        engines = read("engines.c")
        self.assertIn("float AUTO_A_spds[6] = { 48.0f, 69.0f, 106.0f, 153.0f, 199.0f, 260.0f };", engines)
        first = engines[engines.index("tCarEngines CarEngines ="):]
        self.assertRegex(first, r"\{\s*6,\s*&AUTO_A_revs\[0\],\s*&AUTO_A_spds\[0\],\s*5\.6999998f,")
        control = read("control.c")
        self.assertIn("fDecelerationRate = pSpds[pEngineData->iNumGears - 1] / (pEngineData->fDragCoefficient * 36.0f);", control)
        self.assertIn("fDecelerationRate = pSpds[pEngineData->iNumGears - 1] / (pEngineData->fDragCoefficient * 256.0f);", control)

    def test_braking_lights_up_within_the_window(self) -> None:
        for replay in (False, True):
            for slope in (1.0, 0.5):   # level, and the steepest downhill factor (0.5, Decelerate)
                lit = run([200.0] * 10 + ramp(200.0, BRAKE_RATE * slope, 60), replay)
                first = lit.index(True)
                self.assertLessEqual(first, 10 + WINDOW + 1, (replay, slope))
                self.assertTrue(all(lit[first:65]), (replay, slope))

    def test_coasting_and_accelerating_stay_dark(self) -> None:
        for replay in (False, True):
            for slope in (1.0, 1.5, 2.0):
                self.assertFalse(any(run(ramp(220.0, COAST_RATE * slope, 300), replay)), (replay, slope))
            self.assertFalse(any(run([50.0 + 1.2 * i for i in range(150)], replay)), replay)
            self.assertFalse(any(run([0.0] * 100, replay)), replay)

    def test_hold_after_release(self) -> None:
        speeds = ramp(200.0, BRAKE_RATE, 40)
        speeds += [speeds[-1]] * 30
        lit = run(speeds)
        last = max(i for i, on in enumerate(lit) if on)
        self.assertLess(last, 40 + HOLD + WINDOW)
        self.assertFalse(any(lit[40 + HOLD + WINDOW:]))

    def test_replay_mask_jump_is_not_braking(self) -> None:
        # Accelerating through 256: the masked replay speed drops by 256.
        lit = run([240.0 + 0.5 * i for i in range(80)], replay=True)
        self.assertFalse(any(lit))
        # Braking from above 256 down through it is still seen as braking
        # (the 256 step only clears the history).
        lit = run(ramp(300.0, BRAKE_RATE, 120), replay=True)
        self.assertGreater(sum(lit), 80)

    def test_rewind_clears(self) -> None:
        rule = SpeedRule(BRAKE_RATE)
        for t, s in enumerate(ramp(200.0, BRAKE_RATE, 20)):
            rule.step(t, s)
        self.assertFalse(rule.step(5, 150.0))   # tick went back: history cleared


class CarLightsSourceTests(unittest.TestCase):
    """Source checks only: these read the code and cannot run the renderer."""

    def test_module_has_no_sdl(self) -> None:
        for name in ("car_lights.c", "car_lights.h"):
            self.assertNotIn("SDL", code_of(read(name)), name)

    def test_rule_matches_the_python_copy(self) -> None:
        code = code_of(read("car_lights.c"))
        self.assertIn("return fOldSpeed - fNewSpeed >= CAR_LIGHTS_BRAKE_FRACTION * fBrakeRatePerTick * (float)iTicks;", code)
        self.assertIn("return pEngine->pSpds[pEngine->iNumGears - 1] / (pEngine->fDragCoefficient * 36.0f);", code)
        self.assertIn("if (fStep > CAR_LIGHTS_MAX_SPEED_STEP || fStep < -CAR_LIGHTS_MAX_SPEED_STEP)", code)
        self.assertIn("if (iSpan >= CAR_LIGHTS_WINDOW_TICKS)", code)
        self.assertIn("#define CAR_LIGHTS_HISTORY  (CAR_LIGHTS_WINDOW_TICKS + CAR_LIGHTS_MAX_GAP_TICKS + 2)",
                      read("car_lights.c"))
        self.assertIn("pState->bOn = pState->bHaveBrake && iTick - pState->iLastBrakeTick < CAR_LIGHTS_HOLD_TICKS;", code)
        self.assertIn("iTick - pState->iLastTick > CAR_LIGHTS_MAX_GAP_TICKS", code)
        self.assertIn("fabsf(pCar->fFinalSpeed)", code)

    def test_direct_flag_is_set_only_by_decelerate(self) -> None:
        control = read("control.c")
        writes = re.findall(r"pCar->iEngineState = (\d+);", control)
        self.assertEqual(sorted(writes), ["10", "6", "8"])
        decelerate = function_body(control, "void Decelerate(tCar *pCar)")
        self.assertIn("pCar->iEngineState = 6;", decelerate)
        self.assertIn("Car[iCarIndex].iEngineState = 8;", read("replay.c"))
        self.assertIn("bBraking = pCar->iEngineState == 6;", code_of(read("car_lights.c")))

    def test_sources_and_gates(self) -> None:
        code = code_of(function_body(read("car_lights.c"), "bool car_lights_brake_on(int iCarIdx)"))
        self.assertIn("bool bReplay = replaytype == 2;", code)
        self.assertIn("(bReplay || net_puppet_car[iCarIdx]) ? CAR_LIGHTS_SOURCE_SPEED", code)
        self.assertIn("int iTick = bReplay ? currentreplayframe : game_frame;", code)
        gates = code_of(function_body(read("car_lights.c"), "static bool car_lights_car_in_race("))
        for gate in ("if (winner_mode)", "if (!bReplay && !race_started)", "if (finished_car[iCarIdx])",
                     "(pCar->byStatusFlags & 6) != 0 || (pCar->byLives & 0x80) != 0"):
            self.assertIn(gate, gates)
        # All gates come before any state is touched.
        self.assertLess(code.index("if (!car_lights_car_in_race(iCarIdx, pCar, bReplay))"),
                        code.index("pState = &s_aState[iCarIdx];"))
        # No random numbers, no writes to the cars.
        module = code_of(read("car_lights.c"))
        self.assertNotIn("ROLLERrand", module)
        self.assertNotRegex(module, r"pCar->\w+\s*=[^=]")
        self.assertNotRegex(module, r"Car\[[^\]]*\]\.\w+\s*=[^=]")

    def test_race_start_and_finish_globals(self) -> None:
        control = read("control.c")
        self.assertIn("race_started = -1;", control)
        self.assertIn("if (game_frame == 145 && (Car[iCar].byGearAyMax & 0x80u) != 0) {", control)
        self.assertIn("int currentreplayframe;", read("replay.c"))


class LitAtlasDrawTests(unittest.TestCase):
    """game_render_hardware.c: the body draw picks the atlas, shadows do not."""

    def setUp(self) -> None:
        self.text = read("game_render_hardware.c")
        self.draw = function_body(self.text, "void game_render_hw_draw_car(")

    def test_off_returns_the_original_atlas(self) -> None:
        body = code_of(function_body(self.text, "static SDL_GPUTexture *car_body_atlas("))
        # Each option off releases its own copies; both off returns the
        # car's own atlas before any state is read.
        self.assertIn("if (!g_bHazardLights)\n        release_car_light_atlas(r->device, mesh, CAR_LIGHT_VARIANT_HAZARD);", body)
        self.assertIn("if (!g_bBrakeLights) {\n        release_car_light_atlas(r->device, mesh, CAR_LIGHT_VARIANT_BRAKE);\n"
                      "        release_car_light_atlas(r->device, mesh, CAR_LIGHT_VARIANT_IDLE);", body)
        both_off = body.index("if (!g_bBrakeLights && !g_bHazardLights)\n        return mesh->atlas;")
        for later in ("car_lights_hazard_on(carIdx)", "car_lights_brake_on(carIdx)",
                      "car_light_strength(&strength);", " = car_light_atlas(r->device"):
            self.assertLess(both_off, body.index(later), later)
        # Brake off, hazard on: no brake or idle copy.
        brake_off = body.index("if (!g_bBrakeLights)\n        return mesh->atlas;")
        self.assertLess(body.index("car_lights_hazard_on(carIdx)"), brake_off)
        self.assertLess(brake_off, body.index("car_lights_brake_on(carIdx)"))
        # On: brake copy while braking, else the idle copy; the car's own
        # atlas when it has no lights.
        self.assertIn("car_lights_brake_on(carIdx) ? CAR_LIGHT_VARIANT_BRAKE", body)
        self.assertIn(": CAR_LIGHT_VARIANT_IDLE;", body)
        self.assertIn("return lights ? lights : mesh->atlas;", body)
        # The ways to a light copy are all in car_body_atlas.
        calls = r"(?<!release_)car_light_atlas\(r->device"
        self.assertEqual(len(re.findall(calls, code_of(self.text))), 2)
        self.assertEqual(len(re.findall(calls, body)), 2)

    def test_body_draws_use_the_chosen_atlas_and_shadows_do_not(self) -> None:
        code = code_of(self.draw)
        self.assertIn("SDL_GPUTexture *bodyAtlas = car_body_atlas(r, carIdx, mesh);", code)
        bodies = re.findall(r"scene_render_gpu_queue_car_draw\(scene,\s*vertBuf, mesh->indexBuf, (\w+(?:->\w+)?),", code)
        self.assertEqual(bodies, ["bodyAtlas", "bodyAtlas"])
        shadows = re.findall(r"scene_render_gpu_queue_car_shadow_draw\(scene,\s*vertBuf, mesh->indexBuf, (\w+(?:->\w+)?),", code)
        self.assertEqual(shadows, ["mesh->atlas"] * 3)
        self.assertLess(code.index("build_car_mesh("), code.index("car_body_atlas("))

    def test_lit_copies_are_released_with_the_atlas(self) -> None:
        destroy = function_body(self.text, "void game_render_hw_destroy(")
        self.assertIn("release_car_light_atlases(r->device, m);", destroy)
        rebuild = self.draw[:self.draw.index("if (!mesh->built) {")]
        self.assertIn("release_car_light_atlases(r->device, mesh);", rebuild)

    def test_base_atlas_conversion_is_shared_and_unchanged(self) -> None:
        rgba = function_body(self.text, "static uint8 *build_car_atlas_rgba(")
        for line in ("int srcOff = (row * 64 + y) * 256 + col * 64 + x;",
                     "rgba[dstOff + 0] = (uint8)(c->byR * 255 / 63);",
                     "rgba[dstOff + 1] = (uint8)(c->byG * 255 / 63);",
                     "rgba[dstOff + 2] = (uint8)(c->byB * 255 / 63);",
                     "rgba[dstOff + 3] = palIdx ? 255 : 0;",
                     "int atlasH  = numRows * 64 + 1;"):
            self.assertIn(line, rgba)
        base = code_of(function_body(self.text, "static SDL_GPUTexture *build_car_atlas("))
        self.assertIn("scene_render_gpu_upload_rgba(dev, rgba, 256, atlasH, false);", base)
        self.assertNotIn("car_light", base)
        mesh = code_of(function_body(self.text, "static bool build_car_mesh("))
        self.assertLess(mesh.index("memcpy(out->atlasPalette, pal, sizeof(out->atlasPalette));"),
                        mesh.index("out->atlas = build_car_atlas(dev, carIdx, pal, &numTiles, &atlasH);"))

    def test_lit_copy_uses_the_build_palette(self) -> None:
        body = code_of(function_body(self.text, "static SDL_GPUTexture *car_light_atlas("))
        self.assertIn("build_car_atlas_rgba(carIdx, mesh->atlasPalette, &texData, &nTiles, &atlasH);", body)
        self.assertIn("car_light_apply(mask, variant, &mesh->lightStrength, texData, nTiles,", body)
        self.assertIn("mesh->lightAtlasTried[variant] = true;", body)
        self.assertIn("if (gfx_size != 0) return NULL;", body)
        strength = code_of(function_body(self.text, "static void car_light_strength("))
        self.assertIn("strength->fIdleScale = g_fBrakeLightIdleDim;", strength)
        self.assertIn("strength->fLitBoost  = g_fBrakeLightBoost;", strength)

    def test_strength_change_rebuilds_the_copies(self) -> None:
        body = code_of(function_body(self.text, "static SDL_GPUTexture *car_body_atlas("))
        change = body.index("car_light_strength(&strength);")
        self.assertLess(body.index("if (!g_bBrakeLights) {"), change)
        block = body[change:body.index("eCarLightVariant variant")]
        self.assertIn("strength.fIdleScale != mesh->lightStrength.fIdleScale", block)
        self.assertIn("strength.fLitBoost != mesh->lightStrength.fLitBoost", block)
        self.assertIn("release_car_light_atlas(r->device, mesh, CAR_LIGHT_VARIANT_BRAKE);", block)
        self.assertIn("release_car_light_atlas(r->device, mesh, CAR_LIGHT_VARIANT_IDLE);", block)
        self.assertNotIn("CAR_LIGHT_VARIANT_HAZARD", block)
        self.assertIn("mesh->lightStrength = strength;", block)

    def test_shared_and_software_files_untouched(self) -> None:
        for name in ("car.c", "drawtrk3.c", "car_mesh_gpu.c", "car_mesh_gpu.h", "menu_render_gpu.c",
                     "menu_render_software.c", "func3.c", "game_render.c", "game_render_software.c",
                     "editor_test_car.c"):
            text = read(name)
            self.assertNotIn("car_lights", text, name)
            self.assertNotIn("car_light_mask", text, name)
            self.assertNotIn("g_bBrakeLights", text, name)

    def test_setting_defaults_off(self) -> None:
        self.assertIn("bool  g_bBrakeLights     = false;", read("roller.c"))
        self.assertIn("extern bool  g_bBrakeLights;", read("roller.h"))

    def test_listed_with_the_desktop_hardware_files(self) -> None:
        build = read_root("build.zig")
        self.assertIn('"PROJECTS/ROLLER/car_light_masks.c",\n'
                      '                "PROJECTS/ROLLER/car_lights.c",', build)
        self.assertEqual(build.count('"PROJECTS/ROLLER/car_lights.c"'), 1)
        cmake = read_root("CMakeLists.txt")
        native = re.search(r"set\(ROLLER_GAME_NATIVE_SOURCES(.*?)\)", cmake, re.S).group(1)
        web = re.search(r"set\(ROLLER_GAME_WEB_SOURCES(.*?)\)", cmake, re.S).group(1)
        self.assertIn("PROJECTS/ROLLER/car_lights.c", native)
        self.assertNotIn("car_lights.c", web)
        self.assertIn("KEEP|PROJECTS/ROLLER/car_lights.c", read_root("roller-core.srclist"))


if __name__ == "__main__":
    unittest.main()
