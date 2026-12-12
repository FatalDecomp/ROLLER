"""Hazard lights (car_lights.c, car_light_masks.c, game_render_hardware.c).

Source checks plus a Python copy of the blink phase, run over a tick
sequence with a pause and a replay rewind.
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


def code_of(text: str) -> str:
    return gpu_renderer_sources.mask_code(text)


def function_body(text: str, signature: str) -> str:
    start = text.index(signature)
    opening = text.index("{", start)
    closing = text.index("\n}", opening)
    return text[opening + 1:closing]


def define(text: str, name: str) -> float:
    return float(re.search(r"#define %s\s+([0-9.]+)f?\b" % name, text).group(1))


PERIOD = int(define(read("car_lights.h"), "CAR_LIGHTS_HAZARD_PERIOD_TICKS"))


def phase_on(tick: int) -> bool:
    """Python copy of car_lights_hazard_phase_on (C remainder, then fixed)."""
    phase = int(tick - PERIOD * int(tick / PERIOD))  # C % truncates toward zero
    if phase < 0:
        phase += PERIOD
    return phase < PERIOD // 2


class HazardBlinkTests(unittest.TestCase):

    def test_rate(self) -> None:
        # 36 ticks per second (sound.c starts a 36 Hz tick timer).
        self.assertIn("// start 36Hz timer that calls tickhandler.", read("sound.c"))
        self.assertEqual(PERIOD, 24)
        self.assertAlmostEqual(36.0 / PERIOD, 1.5)

    def test_phase_function_matches_the_python_copy(self) -> None:
        body = code_of(function_body(read("car_lights.c"), "bool car_lights_hazard_phase_on(int iTick)"))
        self.assertIn("int iPhase = iTick % CAR_LIGHTS_HAZARD_PERIOD_TICKS;", body)
        self.assertIn("if (iPhase < 0)\n        iPhase += CAR_LIGHTS_HAZARD_PERIOD_TICKS;", body)
        self.assertIn("return iPhase < CAR_LIGHTS_HAZARD_PERIOD_TICKS / 2;", body)

    def test_half_on_half_off_and_negative_ticks(self) -> None:
        on = [phase_on(t) for t in range(-48, 96)]
        self.assertEqual(sum(on), len(on) // 2)
        # 12 on, 12 off, also across 0 (game_frame starts at -1).
        self.assertEqual(on[48:48 + 12], [True] * 12)
        self.assertEqual(on[60:60 + 12], [False] * 12)
        self.assertEqual([phase_on(t) for t in range(-12, 0)], [False] * 12)

    def test_phase_follows_the_tick_through_pause_and_rewind(self) -> None:
        # A race that pauses (the tick holds), then a replay that rewinds and
        # plays again: the phase is a function of the tick only.
        ticks = list(range(0, 30)) + [30] * 40 + list(range(31, 60)) + list(range(59, 10, -3)) + list(range(10, 40))
        seen = {}
        for tick in ticks:
            state = phase_on(tick)
            self.assertEqual(seen.setdefault(tick, state), state, tick)
        # During the pause the light holds its state.
        self.assertEqual(len({phase_on(30)} | {phase_on(t) for t in [30] * 40}), 1)


class HazardRuleTests(unittest.TestCase):

    def test_health_threshold_is_the_smoke_threshold(self) -> None:
        self.assertEqual(define(read("car_lights.h"), "CAR_LIGHTS_HAZARD_HEALTH"), 32.0)
        control = read("control.c")
        self.assertIn("fHealthFactor = (pCar->fHealth + 34.0f) * 0.01f;", control)
        self.assertIn("if ((double)ROLLERrand() * fHealthFactor < 8192.0 && fHealthFactor < 0.66) {", control)
        # (fHealth + 34) / 100 < 0.66  <=>  fHealth < 32

    def test_rule(self) -> None:
        body = code_of(function_body(read("car_lights.c"), "bool car_lights_hazard_on(int iCarIdx)"))
        gate = body.index("if (!car_lights_car_in_race(iCarIdx, pCar, bReplay))")
        health = body.index("if (!(pCar->fHealth > 0.0f && pCar->fHealth < CAR_LIGHTS_HAZARD_HEALTH))")
        phase = body.index("return car_lights_hazard_phase_on(bReplay ? currentreplayframe : game_frame);")
        self.assertLess(gate, health)
        self.assertLess(health, phase)
        self.assertIn("bool bReplay = replaytype == 2;", body)
        # Stateless: no per-car state, no writes.
        self.assertNotIn("s_aState", body)
        self.assertNotRegex(body, r"pCar->\w+\s*=[^=]")
        self.assertNotIn("fFinalSpeed", body)  # no speed requirement

    def test_shared_race_gates(self) -> None:
        gates = code_of(function_body(read("car_lights.c"), "static bool car_lights_car_in_race("))
        for gate in ("if (winner_mode)", "if (!bReplay && !race_started)", "if (finished_car[iCarIdx])",
                     "(pCar->byStatusFlags & 6) != 0 || (pCar->byLives & 0x80) != 0"):
            self.assertIn(gate, gates)
        brake = code_of(function_body(read("car_lights.c"), "bool car_lights_brake_on(int iCarIdx)"))
        self.assertIn("if (!car_lights_car_in_race(iCarIdx, pCar, bReplay))", brake)


class HazardDrawingTests(unittest.TestCase):

    def test_hazard_colour(self) -> None:
        header = read("car_light_masks.h")
        self.assertEqual(define(header, "CAR_LIGHT_HAZARD_R"), 255)
        self.assertEqual(define(header, "CAR_LIGHT_HAZARD_G"), 160)
        self.assertEqual(define(header, "CAR_LIGHT_HAZARD_B"), 0)
        body = code_of(function_body(read("car_light_masks.c"), "void car_light_variant_rgb("))
        hazard = body[body.index("if (eVariant == CAR_LIGHT_VARIANT_HAZARD) {"):]
        hazard = hazard[:hazard.index("return;")]
        self.assertIn("abyRgb[0] = CAR_LIGHT_HAZARD_R;", hazard)
        self.assertIn("abyRgb[1] = CAR_LIGHT_HAZARD_G;", hazard)
        self.assertIn("abyRgb[2] = CAR_LIGHT_HAZARD_B;", hazard)

    def test_painted_amber_stays(self) -> None:
        # The red light test (car_light_masks.c) does not select amber or
        # yellow texels, so the painted amber squares keep their colour.
        def red_light(r, g, b):
            return r >= 10 and 4 * g <= r and 4 * b <= r
        for amber in ((63, 31, 0), (58, 28, 0), (52, 26, 0), (63, 63, 0), (53, 53, 0)):
            self.assertFalse(red_light(*amber), amber)
        self.assertIn("return iR >= 10 && 4 * iG <= iR && 4 * iB <= iR;", code_of(read("car_light_masks.c")))

    def test_atlas_choice(self) -> None:
        body = code_of(function_body(read("game_render_hardware.c"), "static SDL_GPUTexture *car_body_atlas("))
        hazard = body.index("if (g_bHazardLights && car_lights_hazard_on(carIdx)) {")
        self.assertIn("car_light_atlas(r->device, carIdx, mesh, CAR_LIGHT_VARIANT_HAZARD);", body[hazard:])
        self.assertIn("if (hazard) return hazard;", body[hazard:])
        # Hazard wins over the brake state in its ON phase.
        self.assertLess(hazard, body.index("car_lights_brake_on(carIdx)"))

    def test_setting_defaults_off(self) -> None:
        self.assertIn("bool  g_bHazardLights    = false;", read("roller.c"))
        self.assertIn("extern bool  g_bHazardLights;", read("roller.h"))
        for name in ("car.c", "drawtrk3.c", "car_mesh_gpu.c", "menu_render_gpu.c", "menu_render_software.c",
                     "game_render_software.c", "editor_test_car.c"):
            self.assertNotIn("g_bHazardLights", read(name), name)
            self.assertNotIn("car_lights_hazard", read(name), name)


if __name__ == "__main__":
    unittest.main()
