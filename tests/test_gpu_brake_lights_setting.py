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


if __name__ == "__main__":
    unittest.main()
