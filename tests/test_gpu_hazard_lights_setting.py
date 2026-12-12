"""The "Hazard lights" setting: overlay checkbox, ROLLER.INI key, reset, and
the frame capture tool keeping it off. Source checks only."""

from pathlib import Path
import re
import sys
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parent))


REPOSITORY_ROOT = Path(__file__).resolve().parents[1]
ROLLER = REPOSITORY_ROOT / "PROJECTS" / "ROLLER"


def read(name: str) -> str:
    return (ROLLER / name).read_text(encoding="utf-8", errors="replace")


def function_body(text: str, signature: str) -> str:
    start = text.index(signature)
    opening = text.index("{", start)
    closing = text.index("\n}", opening)
    return text[opening + 1:closing]


class HazardLightsSettingTests(unittest.TestCase):

    def test_checkbox_next_to_brake_lights_in_the_hardware_block(self) -> None:
        body = function_body(read("debug_overlay.c"), "static void DrawSceneFolder(")
        begin = body.index("DisableRowsBegin(pCtx, bNoGPU);")
        end = body.index("DisableRowsEnd(pCtx, bNoGPU);")
        brake = body.index('nk_checkbox_label(pCtx, "Brake lights", &bBrakeLights)')
        hazard = body.index('nk_checkbox_label(pCtx, "Hazard lights", &bHazardLights)')
        self.assertLess(begin, hazard)
        # The hazard option is listed first, so the brake light strength
        # sliders follow the brake lights option directly.
        self.assertLess(hazard, brake)
        self.assertLess(brake, end)
        self.assertLess(end, body.index("bool bBrakeTuneOff = bNoGPU || !g_bBrakeLights;"))
        block = body[begin + len("DisableRowsBegin(pCtx, bNoGPU);"):end]
        self.assertNotIn("DisableRowsBegin(", block)
        self.assertNotIn("nk_widget_disable_begin", block)
        after = body[hazard:end]
        self.assertIn("g_bHazardLights = (bool)bHazardLights;", after)
        self.assertIn("InputSaveConfig();", after)
        # The brake strength sliders do not depend on the hazard option.
        self.assertIn("bool bBrakeTuneOff = bNoGPU || !g_bBrakeLights;", body)

    def test_reset_graphics_turns_it_off(self) -> None:
        body = function_body(read("debug_overlay.c"), "static void ResetGraphicsSettings(")
        self.assertIn("g_bHazardLights   = false;", body)
        self.assertLess(body.index("g_bHazardLights   = false;"), body.index("InputSaveConfig();"))

    def test_ini_key_loaded_and_saved(self) -> None:
        text = read("rollerinput.c")
        parse = re.search(r'if \(InputStringEqualsNoCase\(szName, "HazardLights"\)\) \{(.*?)\n  \}', text, re.S)
        self.assertIsNotNone(parse)
        self.assertIn("if (!InputParseBoolSetting(szValue, &bValue))", parse.group(1))
        self.assertIn("g_bHazardLights = bValue;", parse.group(1))
        save = function_body(text, "void InputSaveConfig(void)")
        self.assertIn('fprintf(fp, "HazardLights=%s\\n", g_bHazardLights ? "On" : "Off");', save)
        self.assertLess(save.index('"BrakeLights=%s\\n"'), save.index('"HazardLights=%s\\n"'))

    def test_frame_capture_keeps_it_off(self) -> None:
        capture = (REPOSITORY_ROOT / "tests" / "gpu_frame_capture.c").read_text(encoding="utf-8", errors="replace")
        body = function_body(capture, "static bool capture_apply_profile(")
        self.assertIn("g_bHazardLights = false;", body)
        self.assertIn("g_bBrakeLights = false;", body)


if __name__ == "__main__":
    unittest.main()
