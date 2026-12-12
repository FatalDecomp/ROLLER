"""The "Brake lights" setting: overlay checkbox, ROLLER.INI key, reset, and
the frame capture tool keeping it off. Source checks only."""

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
    start = text.index(signature)
    opening = text.index("{", start)
    closing = text.index("\n}", opening)
    return text[opening + 1:closing]


class BrakeLightsSettingTests(unittest.TestCase):

    def test_checkbox_is_in_the_scene_hardware_block(self) -> None:
        body = function_body(read("debug_overlay.c"), "static void DrawSceneFolder(")
        begin = body.index("DisableRowsBegin(pCtx, bNoGPU);")
        end = body.index("DisableRowsEnd(pCtx, bNoGPU);")
        box = body.index('nk_checkbox_label(pCtx, "Brake lights", &bBrakeLights)')
        self.assertLess(begin, box)
        self.assertLess(box, end)
        # nk_widget_disable_begin cannot be nested: nothing else opens one
        # inside this block.
        block = body[begin + len("DisableRowsBegin(pCtx, bNoGPU);"):end]
        self.assertNotIn("DisableRowsBegin(", block)
        self.assertNotIn("nk_widget_disable_begin", block)
        after = body[box:end]
        self.assertIn("g_bBrakeLights = (bool)bBrakeLights;", after)
        self.assertIn("InputSaveConfig();", after)
        self.assertEqual(read("debug_overlay.c").count('"Brake lights"'), 1)

    def test_reset_graphics_turns_it_off(self) -> None:
        body = function_body(read("debug_overlay.c"), "static void ResetGraphicsSettings(")
        self.assertIn("g_bBrakeLights    = false;", body)
        self.assertLess(body.index("g_bBrakeLights    = false;"), body.index("InputSaveConfig();"))

    def test_ini_key_loaded_and_saved(self) -> None:
        text = read("rollerinput.c")
        parse = re.search(r'if \(InputStringEqualsNoCase\(szName, "BrakeLights"\)\) \{(.*?)\n  \}', text, re.S)
        self.assertIsNotNone(parse)
        self.assertIn("if (!InputParseBoolSetting(szValue, &bValue))", parse.group(1))
        self.assertIn("g_bBrakeLights = bValue;", parse.group(1))
        save = function_body(text, "void InputSaveConfig(void)")
        self.assertIn('fprintf(fp, "BrakeLights=%s\\n", g_bBrakeLights ? "On" : "Off");', save)

    def test_default_off(self) -> None:
        self.assertIn("bool  g_bBrakeLights     = false;", read("roller.c"))

    def test_frame_capture_keeps_it_off(self) -> None:
        capture = (REPOSITORY_ROOT / "tests" / "gpu_frame_capture.c").read_text(encoding="utf-8", errors="replace")
        body = function_body(capture, "static bool capture_apply_profile(")
        self.assertIn("g_bBrakeLights = false;", body)
        # The game loads ROLLER.INI only from its own main(), which the editor
        # core (and so the capture tool) does not compile.
        d3 = read("3d.c")
        call = d3.index("  InputLoadConfig();")
        guard = d3.rindex("#if !defined(ROLLER_EDITOR_CORE)", 0, call)
        self.assertLess(d3.index("int main(int argc, const char **argv, const char **envp)\n{"), call)
        self.assertLess(guard, d3.index("int main(int argc, const char **argv, const char **envp)\n{"))
        self.assertNotIn("InputLoadConfig", gpu_renderer_sources.mask_code(capture))


def header_float(text: str, name: str) -> float:
    return float(re.search(r"#define %s\s+([0-9.]+)f" % name, text).group(1))


def parse_slider(text: str, default: float, low: float, high: float, step: float) -> float:
    """Python copy of InputParseSliderSetting (rollerinput.c)."""
    try:
        value = float(text)
    except ValueError:
        value = 0.0  # atof of text that is not a number
    if value != value:
        value = default
    value = min(max(value, low), high)
    return round(value / step) * step


class BrakeLightStrengthSettingTests(unittest.TestCase):
    """The two strength sliders: "Brake light idle dim" and "Brake light boost"."""

    def setUp(self) -> None:
        self.roller_h = read("roller.h")
        self.masks_h = read("car_light_masks.h")

    def test_constants_and_defaults(self) -> None:
        self.assertEqual(header_float(self.roller_h, "BRAKE_LIGHT_IDLE_DIM_MIN"), 0.0)
        self.assertEqual(header_float(self.roller_h, "BRAKE_LIGHT_IDLE_DIM_MAX"), 1.0)
        self.assertEqual(header_float(self.roller_h, "BRAKE_LIGHT_IDLE_DIM_STEP"), 0.05)
        self.assertEqual(header_float(self.roller_h, "BRAKE_LIGHT_BOOST_MIN"), 0.0)
        self.assertEqual(header_float(self.roller_h, "BRAKE_LIGHT_BOOST_MAX"), 3.0)
        self.assertEqual(header_float(self.roller_h, "BRAKE_LIGHT_BOOST_STEP"), 0.1)
        self.assertEqual(header_float(self.masks_h, "CAR_LIGHT_IDLE_SCALE"), 0.45)
        self.assertEqual(header_float(self.masks_h, "CAR_LIGHT_LIT_BOOST"), 0.0)
        roller = read("roller.c")
        self.assertIn("float g_fBrakeLightIdleDim = CAR_LIGHT_IDLE_SCALE;", roller)
        self.assertIn("float g_fBrakeLightBoost   = CAR_LIGHT_LIT_BOOST;", roller)

    def test_sliders_have_their_own_disable_block_after_the_checkbox(self) -> None:
        body = function_body(read("debug_overlay.c"), "static void DrawSceneFolder(")
        box_end = body.index("DisableRowsEnd(pCtx, bNoGPU);")
        self.assertLess(body.index('"Brake lights"'), box_end)
        self.assertIn("bool bBrakeTuneOff = bNoGPU || !g_bBrakeLights;", body)
        begin = body.index("DisableRowsBegin(pCtx, bBrakeTuneOff);")
        end = body.index("DisableRowsEnd(pCtx, bBrakeTuneOff);")
        self.assertLess(box_end, begin)
        block = body[begin + len("DisableRowsBegin(pCtx, bBrakeTuneOff);"):end]
        self.assertNotIn("DisableRowsBegin(", block)
        self.assertNotIn("nk_widget_disable_begin", block)
        self.assertIn('DrawReleaseSlider(pCtx, "Brake light idle dim", &g_fBrakeLightIdleDim,', block)
        self.assertIn("BRAKE_LIGHT_IDLE_DIM_MIN, BRAKE_LIGHT_IDLE_DIM_MAX, BRAKE_LIGHT_IDLE_DIM_STEP))", block)
        self.assertIn('DrawReleaseSlider(pCtx, "Brake light boost", &g_fBrakeLightBoost,', block)
        self.assertIn("BRAKE_LIGHT_BOOST_MIN, BRAKE_LIGHT_BOOST_MAX, BRAKE_LIGHT_BOOST_STEP))", block)
        self.assertEqual(block.count("InputSaveConfig();"), 2)

    def test_slider_applies_once_released(self) -> None:
        body = function_body(read("debug_overlay.c"), "static bool DrawReleaseSlider(")
        release = body.index("if (*pbHeld && !nk_input_is_mouse_down(&pCtx->input, NK_BUTTON_LEFT)) {")
        snap = body.index("float fSnapped = roundf(*pfPending / fStep) * fStep;")
        apply = body.index("*pfValue = fSnapped;")
        slide = body.index("nk_slide_float(pCtx, fMin, *pfPending, fMax, fStep);")
        self.assertLess(release, snap)
        self.assertLess(snap, apply)
        self.assertLess(apply, slide)
        # While held, only the pending value changes.
        after = body[slide:]
        self.assertIn("*pfPending = fNew;", after)
        self.assertIn("*pbHeld = true;", after)
        self.assertNotIn("*pfValue =", after)

    def test_reset_graphics_restores_the_defaults(self) -> None:
        body = function_body(read("debug_overlay.c"), "static void ResetGraphicsSettings(")
        self.assertIn("g_fBrakeLightIdleDim = CAR_LIGHT_IDLE_SCALE;", body)
        self.assertIn("g_fBrakeLightBoost   = CAR_LIGHT_LIT_BOOST;", body)

    def test_ini_keys(self) -> None:
        text = read("rollerinput.c")
        helper = function_body(text, "static float InputParseSliderSetting(")
        self.assertIn("if (isnan(fValue))\n    fValue = fDefault;", helper)
        self.assertIn("return roundf(fValue / fStep) * fStep;", helper)
        self.assertLess(helper.index("isnan(fValue)"), helper.index("if (fValue < fMin)"))
        self.assertIn("g_fBrakeLightIdleDim = InputParseSliderSetting(szValue, CAR_LIGHT_IDLE_SCALE,\n"
                      "        BRAKE_LIGHT_IDLE_DIM_MIN, BRAKE_LIGHT_IDLE_DIM_MAX, BRAKE_LIGHT_IDLE_DIM_STEP);", text)
        self.assertIn("g_fBrakeLightBoost = InputParseSliderSetting(szValue, CAR_LIGHT_LIT_BOOST,\n"
                      "        BRAKE_LIGHT_BOOST_MIN, BRAKE_LIGHT_BOOST_MAX, BRAKE_LIGHT_BOOST_STEP);", text)
        self.assertIn('InputStringEqualsNoCase(szName, "BrakeLightIdleDim")', text)
        self.assertIn('InputStringEqualsNoCase(szName, "BrakeLightBoost")', text)
        save = function_body(text, "void InputSaveConfig(void)")
        lights = save.index('"BrakeLights=%s\\n"')
        dim = save.index('fprintf(fp, "BrakeLightIdleDim=%.2f\\n", g_fBrakeLightIdleDim);')
        boost = save.index('fprintf(fp, "BrakeLightBoost=%.1f\\n", g_fBrakeLightBoost);')
        self.assertLess(lights, dim)
        self.assertLess(dim, boost)

    def test_ini_parse_rule(self) -> None:
        dim = (0.45, 0.0, 1.0, 0.05)
        boost = (0.0, 0.0, 3.0, 0.1)
        self.assertAlmostEqual(parse_slider("nan", *dim), 0.45)
        self.assertAlmostEqual(parse_slider("nan", *boost), 0.0)
        self.assertAlmostEqual(parse_slider("-1", *dim), 0.0)
        self.assertAlmostEqual(parse_slider("7", *dim), 1.0)
        self.assertAlmostEqual(parse_slider("9", *boost), 3.0)
        self.assertAlmostEqual(parse_slider("0.47", *dim), 0.45)
        self.assertAlmostEqual(parse_slider("0.48", *dim), 0.50)
        self.assertAlmostEqual(parse_slider("1.24", *boost), 1.2)
        # The saved text reads back to the same value.
        for k in range(21):
            value = k * 0.05
            self.assertAlmostEqual(parse_slider("%.2f" % value, *dim), value)
        for k in range(31):
            value = k * 0.1
            self.assertAlmostEqual(parse_slider("%.1f" % value, *boost), value)


if __name__ == "__main__":
    unittest.main()
