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
    def test_no_stop_all_no_endless_effects_no_gain(self) -> None:
        source = read(SOURCE)
        self.assertNotIn("SDL_StopHapticEffects", source)
        self.assertNotIn("SDL_HAPTIC_INFINITY", source)
        self.assertNotIn("SDL_SetHapticGain", source)

    def test_haptics_close_from_the_closing_hook(self) -> None:
        source = read(SOURCE)
        closing = function_body(source, "void ForceFeedbackInputDevicesClosing(void)")
        self.assertIn('ForceFeedbackCloseWheels("input devices closing");', closing)
        close_all = function_body(source, "static void ForceFeedbackCloseWheels(const char *szReason)")
        self.assertIn("ForceFeedbackWheelClose(", close_all)
        self.assertIn("ForceFeedbackQuitHaptic();", close_all)
        close_one = function_body(source, "static void ForceFeedbackWheelClose(")
        self.assertIn("SDL_CloseHaptic(", close_one)
        self.assertIn("SDL_SetHapticAutocenter(", close_one)
        # The module never closes a joystick itself; the input layer does, after the hook.
        self.assertNotIn("SDL_CloseJoystick", source)
        self.assertNotIn("SDL_CloseGamepad", source)

    def test_every_wheel_force_goes_through_the_budget(self) -> None:
        source = read(SOURCE)
        budget = function_body(source, "static void ForceFeedbackWheelBudget(")
        self.assertIn("fScale = fBudget / fSum;", budget)
        self.assertIn("ForceFeedbackSendEffect(", budget)
        # The budget is the only caller of the send step, and the send step is the only place that
        # creates or updates an effect.
        calls = [m.start() for m in re.finditer(r"\bForceFeedbackSendEffect\(", source)]
        definition = source.index("static void ForceFeedbackSendEffect(")
        budget_start = source.index("static void ForceFeedbackWheelBudget(")
        budget_end = budget_start + len(budget) + 200
        others = [c for c in calls if c != definition + len("static void ")]
        self.assertTrue(others)
        self.assertTrue(all(budget_start < c < budget_end for c in others))
        send = function_body(source, "static void ForceFeedbackSendEffect(")
        for call in ("SDL_UpdateHapticEffect(", "ForceFeedbackCreateEffect("):
            self.assertEqual(source.count(call), send.count(call) + (1 if call.startswith("Force") else 0))
        create = function_body(source, "static int ForceFeedbackCreateEffect(")
        self.assertEqual(source.count("= SDL_CreateHapticEffect("), 1)
        self.assertIn("= SDL_CreateHapticEffect(", create)
        frame = function_body(source, "static void ForceFeedbackWheelFrame(")
        self.assertIn("ForceFeedbackWheelBudget(", frame)

    def test_master_switch_gates_the_wheel(self) -> None:
        source = read(SOURCE)
        wheels = function_body(source, "static void ForceFeedbackWheels(")
        self.assertIn("g_bForceFeedbackEnabled", wheels)
        update = function_body(source, "void ForceFeedbackUpdate(SDL_Window *pWindow)")
        self.assertLess(update.index("g_bForceFeedbackEnabled"), update.index("ForceFeedbackWheels("))

    def test_wheel_settings_are_read_and_written(self) -> None:
        source = read(SOURCE)
        parse = function_body(source, "int ForceFeedbackParseSetting(")
        write = function_body(source, "void ForceFeedbackWriteConfig(")
        for key in (
            "ForceFeedbackWheel",
            "ForceFeedbackWheelStrength",
            "ForceFeedbackWheelCornering",
            "ForceFeedbackWheelDamping",
            "ForceFeedbackWheelInvert",
        ):
            self.assertIn(f'"{key}"', parse)
            self.assertIn(f'"{key}=', write)
        self.assertIn(
            "g_iForceFeedbackWheelCornering = ForceFeedbackParseLevel(szValue, FF_WHEEL_CORNERING_DEFAULT);",
            parse,
        )
        self.assertIn(
            "g_iForceFeedbackWheelDamping = ForceFeedbackParseLevel(szValue, FF_WHEEL_DAMPING_DEFAULT);",
            parse,
        )
        header = read("PROJECTS/ROLLER/force_feedback.h")
        self.assertRegex(header, r"#define FF_WHEEL_CORNERING_DEFAULT 5\b")
        self.assertRegex(header, r"#define FF_WHEEL_DAMPING_DEFAULT 3\b")
        # The centring key of the generic spring is gone; an old ini line is ignored.
        for text in (source, header, read("PROJECTS/ROLLER/debug_overlay.c")):
            self.assertNotIn("Centring", text)
            self.assertNotIn("CENTRING", text)

    def test_wheel_rows_in_the_overlay(self) -> None:
        overlay = read("PROJECTS/ROLLER/debug_overlay.c")
        folder = function_body(overlay, "static void DrawForceFeedbackFolder(")
        rows = [
            '"Wheel force feedback"',
            '"Wheel strength"',
            '"Cornering"',
            '"Damping"',
            '"Invert direction"',
        ]
        positions = [folder.index(row) for row in rows]
        self.assertEqual(positions, sorted(positions))

    def test_wheel_spring_is_budget_scaled_and_device_side(self) -> None:
        source = read(SOURCE)
        budget = function_body(source, "static void ForceFeedbackWheelBudget(")
        # The spring's coefficient follows from the scaled saturation and the knee, at most 0x7FFF.
        self.assertIn(
            "fSpringCoef = ForceFeedbackClamp01(afShare[FF_SLOT_SPRING] * fScale / FF_WHEEL_SPRING_KNEE);", budget
        )
        self.assertIn("aiA[FF_SLOT_SPRING] = (int)(fSpringCoef * 32767.0f);", budget)
        self.assertIn("aiB[FF_SLOT_SPRING] = (int)(afShare[FF_SLOT_SPRING] * fScale * 65535.0f);", budget)
        self.assertRegex(source, r"#define FF_WHEEL_SPRING_KNEE\s+0\.20f\b")
        self.assertRegex(read("PROJECTS/ROLLER/force_feedback.h"), r"#define FF_WHEEL_TORQUE_CAP 0\.85f\b")
        self.assertRegex(read("PROJECTS/ROLLER/force_feedback.h"), r"#define FF_WHEEL_STRENGTH_DEFAULT 3\b")
        # The budget sums the saturations, push and vibration, never the coefficient.
        sum_lines = [line for line in budget.splitlines() if re.match(r"\s*afShare\[FF_SLOT_\w+\] =", line)]
        self.assertEqual(len(sum_lines), 4)
        self.assertTrue(all("Coef" not in line for line in sum_lines))
        frame = function_body(source, "static void ForceFeedbackWheelFrame(")
        self.assertIn("forces.fSpringSat = fCornering * fSat;", frame)
        self.assertIn("float fSat = ForceFeedbackMax(pInput->fSat, FF_WHEEL_MIN_SPRING);", frame)
        # No force is computed from the wheel's position in software.
        self.assertNotIn("SDL_GetJoystickAxis", source)
        self.assertNotIn("SDL_GetGamepadAxis", source)

    def test_grip_formula_matches_updatecar2(self) -> None:
        """The wheel's copy of the grip limit (force_feedback.c) and its source (control.c
        updatecar2) must use the same constants."""
        helper = function_body(read(SOURCE), "static float ForceFeedbackGripLimit(")
        game = function_body(read("PROJECTS/ROLLER/control.c"), "void updatecar2(tCar *pCar)")
        pairs = (
            # (force_feedback.c, control.c updatecar2)
            ("(pCar->fHealth + 34.0f) * 0.01f", "(pCar->fHealth + 34.0f) * 0.01f"),
            ("2.5f - fHealth * 1.5f", "(2.5 - fHealthAdjustment * 1.5)"),
            ("? 10.0f : pEngine->fMaxGripLimit", "fMaxGripLimit_1 = 10.0;"),
            ("fLimit * 0.5f", "fMaxGripLimit_1 = fMaxGripLimit_1 * 0.5f;"),
            ("fHealth * 200.0f", "fMaxGripLimit = fHealthAdjustment * 200.0f;"),
            ("(cheat_mode & CHEAT_MODE_ICY_ROAD) != 0", "(cheat_mode & CHEAT_MODE_ICY_ROAD) != 0"),
            ("iGrip = 10;", "iCenterGrip = 10;"),
            ("(pCar->byStatusFlags & 4) != 0", "(byStatusFlags & 4) != 0"),
        )
        for ours, theirs in pairs:
            self.assertIn(ours, helper)
            self.assertIn(theirs, game)
        # The slip factor the "static" grip limit leaves out is still 1 + 4 sin|slip| in the game.
        self.assertIn("fMaxGripLimit = (tsin[abs(iYawDifference)] * 4.0f + 1.0f) * fMaxGripLimit;", game)
        # The steering factor.
        steer = function_body(read(SOURCE), "static float ForceFeedbackSteerFactor(")
        self.assertIn("(4500.0f - fAbsSpeed * 23.0f) * 0.0004f", steer)
        self.assertIn("1.0f + (360.0f - fAbsSpeed) / 600.0f", steer)
        self.assertIn("(4500.0 - fAbsoluteSpeed * 23.0) * (double)-iSteeringInputProcessed * 0.00039999999", game)
        self.assertIn("if (fAbsoluteSpeed >= 360.0) {", game)
        self.assertIn(
            "(double)(6 * iSteeringInputProcessed) * (360.0 - fAbsoluteSpeed) * 0.00027777778 + (double)iSteeringInputProcessed",
            game,
        )

    def test_only_the_listed_paths_close_the_haptic_device(self) -> None:
        source = read(SOURCE)

        def callers(call: str) -> set[str]:
            """Names of the functions whose body contains call."""
            names = set()
            for match in re.finditer(re.escape(call), source):
                line_start = source.rfind("\n", 0, match.start()) + 1
                if source[line_start:match.start()].startswith("static "):
                    continue  # the definition itself
                head = source.rfind("\n}", 0, match.start())
                signature = re.search(r"\n(?:static\s+)?[\w\s\*]+?\b(\w+)\(", source[head:match.start()])
                self.assertIsNotNone(signature)
                names.add(signature.group(1))
            return names

        # SDL_CloseHaptic: the close of an open wheel, and the open that rejects a device with no
        # usable effect.
        self.assertEqual(
            callers("SDL_CloseHaptic("), {"ForceFeedbackWheelClose", "ForceFeedbackWheelOpenDevice"}
        )
        self.assertEqual(
            callers("ForceFeedbackWheelClose("), {"ForceFeedbackCloseWheels", "ForceFeedbackWheels"}
        )
        self.assertEqual(
            callers("ForceFeedbackCloseWheels("),
            {"ForceFeedbackWheels", "ForceFeedbackInputDevicesClosing", "ForceFeedbackShutdown"},
        )
        shutdown = function_body(source, "void ForceFeedbackShutdown(void)")
        self.assertIn('ForceFeedbackCloseWheels("shutdown");', shutdown)

        # The per-frame path closes only for these reasons; a closing gate parks.
        wheels = function_body(source, "static void ForceFeedbackWheels(")
        reasons = set()
        for line in wheels.splitlines():
            if "szClose =" in line:
                reasons |= set(re.findall(r'"([^"]+)"', line))
        self.assertEqual(
            reasons, {"safety net", "option turned off", "device changed", "strength or Rumble at 0"}
        )
        self.assertIn('ForceFeedbackCloseWheels("safety net");', wheels)
        self.assertIn("ForceFeedbackWheelPark(pWheel,", wheels)
        self.assertIn("ForceFeedbackWheelClose(pWheel, szClose);", wheels)
        self.assertEqual(wheels.count("ForceFeedbackWheelClose("), 1)
        park = function_body(source, "static void ForceFeedbackWheelPark(")
        self.assertIn("ForceFeedbackStopEffect(", park)
        self.assertIn("SDL_SetHapticAutocenter(pWheel->pHaptic, 100)", park)
        self.assertNotIn("SDL_CloseHaptic", park)
        self.assertNotIn("SDL_DestroyHapticEffect", park)

    def test_open_retries_and_waits(self) -> None:
        source = read(SOURCE)
        for name, value in (
            ("FF_WHEEL_OPEN_TRIES", "8"),
            ("FF_WHEEL_RETRY_MS", "250"),
            ("FF_WHEEL_REOPEN_MS", "100"),
            ("FF_WHEEL_REOPEN_FRAMES", "2"),
        ):
            self.assertRegex(source, rf"#define {name}\s+{value}\b")
        try_open = function_body(source, "static bool ForceFeedbackWheelTryOpen(")
        self.assertIn("ForceFeedbackReopenAllowed(ullNowMs)", try_open)
        self.assertIn("pLife->ullNextTryMs = ullNowMs + FF_WHEEL_RETRY_MS;", try_open)
        # The only open call goes through the try.
        self.assertEqual(source.count("= SDL_OpenHapticFromJoystick("), 1)
        self.assertEqual(len(re.findall(r"\bForceFeedbackWheelOpenDevice\(", source)), 2)
        self.assertIn("ForceFeedbackWheelOpenDevice(", try_open)
        # Every close and failed open is noted for the reopen wait.
        close_one = function_body(source, "static void ForceFeedbackWheelClose(")
        self.assertIn("ForceFeedbackNoteClose();", close_one)
        self.assertEqual(
            function_body(source, "static bool ForceFeedbackWheelOpenDevice(").count("ForceFeedbackNoteClose();"), 2
        )
        self.assertNotIn("another program", source)
        self.assertNotIn("Device busy", source)

    def test_wheel_rows_are_desktop_only(self) -> None:
        header = read("PROJECTS/ROLLER/force_feedback.h")
        self.assertIn(
            "#if !defined(IS_WASM) && !defined(IS_ANDROID)\n#define FF_WHEEL_SUPPORTED", header
        )
        overlay = read("PROJECTS/ROLLER/debug_overlay.c")
        start = overlay.index('"Wheel force feedback"')
        guard = overlay.rfind("#if defined(FF_WHEEL_SUPPORTED)", 0, start)
        self.assertNotEqual(guard, -1)
        self.assertGreater(overlay.index("#endif", start), start)
        self.assertNotIn("#endif", overlay[guard:start])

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
