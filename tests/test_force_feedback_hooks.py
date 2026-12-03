from pathlib import Path
import re
import unittest


REPOSITORY_ROOT = Path(__file__).resolve().parents[1]
SOURCE = "PROJECTS/ROLLER/force_feedback.c"


def read(relative_path: str) -> str:
    return (REPOSITORY_ROOT / relative_path).read_text(encoding="utf-8", errors="replace")


def function_body(text: str, signature: str) -> str:
    """The body of a top-level function: up to the first closing brace in column 0
    (preprocessor branches can leave the braces inside unbalanced)."""
    start = text.index(signature)
    opening = text.index("{", start)
    closing = text.index("\n}", opening)
    return text[opening + 1:closing]


def statements(body: str) -> list[str]:
    """Lines of a body without blank lines, comments and local declarations."""
    declaration = re.compile(
        r"^(?:const\s+)?(?:int|bool|float|double|uint8|uint32|uint64|tInputBinding|"
        r"tInputDevice)\b[^=(]*;"
    )
    result = []
    for raw_line in body.splitlines():
        line = raw_line.strip()
        if not line or line.startswith("//"):
            continue
        if declaration.match(line):
            continue
        result.append(line)
    return result


class ForceFeedbackHookTests(unittest.TestCase):
    def test_sfxpend_queues_rumble_first(self) -> None:
        body = function_body(read("PROJECTS/ROLLER/sound.c"), "void sfxpend(int iSampleIdx")
        self.assertTrue(
            statements(body)[0].startswith(
                "ForceFeedbackCarSound(iSampleIdx, iDriverIdx, iVolume);"
            )
        )

    def test_haptics_close_before_the_input_devices(self) -> None:
        body = function_body(
            read("PROJECTS/ROLLER/rollerinput.c"), "static void InputCloseAllDevices(void)"
        )
        self.assertEqual(statements(body)[0], "ForceFeedbackInputDevicesClosing();")

    def test_roller_updates_and_shuts_down(self) -> None:
        roller = read("PROJECTS/ROLLER/roller.c")
        update = function_body(roller, "void UpdateSDL()")
        self.assertIn("ForceFeedbackUpdate(s_pWindow);", update)
        shutdown = function_body(roller, "void ShutdownSDL()")
        self.assertLess(
            shutdown.index("ForceFeedbackShutdown();"), shutdown.index("InputShutdown();")
        )

    def test_settings_are_read_and_written(self) -> None:
        rollerinput = read("PROJECTS/ROLLER/rollerinput.c")
        self.assertIn("ForceFeedbackParseSetting(szName, szValue)", rollerinput)
        self.assertIn("ForceFeedbackWriteConfig(fp);", rollerinput)

    def test_master_switch_is_saved_off_by_default_and_gates_everything(self) -> None:
        source = read(SOURCE)
        parse = function_body(source, "int ForceFeedbackParseSetting(")
        write = function_body(source, "void ForceFeedbackWriteConfig(")
        self.assertIn('"ForceFeedbackEnabled"', parse)
        self.assertIn("g_bForceFeedbackEnabled = ForceFeedbackParseSwitch(szValue, false);", parse)
        self.assertIn('"ForceFeedbackEnabled=', write)
        self.assertIn("bool g_bForceFeedbackEnabled = false;", source)
        update = function_body(source, "void ForceFeedbackUpdate(SDL_Window *pWindow)")
        self.assertLess(update.index("g_bForceFeedbackEnabled"), update.index("ForceFeedbackOutput("))
        self.assertIn("if (!g_bForceFeedbackEnabled)", function_body(source, "void ForceFeedbackTest(void)"))
    def test_no_stop_all_and_no_endless_effects(self) -> None:
        source = read(SOURCE)
        self.assertNotIn("SDL_StopHapticEffects", source)
        self.assertNotIn("SDL_HAPTIC_INFINITY", source)

    def test_game_state_is_only_read(self) -> None:
        source = read(SOURCE)
        self.assertIsNone(re.search(r"\bCar\[[^\]]*\]\s*\.\s*\w+\s*[-+*/]?=[^=]", source))
        self.assertIsNone(re.search(r"\bpCar\s*->\s*\w+\s*[-+*/]?=[^=]", source))
        self.assertIsNone(re.search(r"\b(?:rand|ROLLERrand\w*|GetHighOrderRand)\s*\(", source))

    def test_sound_header_keeps_its_boundary(self) -> None:
        self.assertNotIn("force_feedback.h", read("PROJECTS/ROLLER/sound.h"))

    def test_source_is_in_every_source_list(self) -> None:
        self.assertIn(f'"{SOURCE}"', read("build.zig"))
        self.assertIn(SOURCE, read("CMakeLists.txt"))
        self.assertIn(f"PRESENT_BUT_DORMANT|{SOURCE}\n", read("roller-core.srclist"))


if __name__ == "__main__":
    unittest.main()
