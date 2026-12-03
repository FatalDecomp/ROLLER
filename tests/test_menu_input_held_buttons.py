from pathlib import Path
import re
import unittest


REPOSITORY_ROOT = Path(__file__).resolve().parents[1]
SOURCE = "PROJECTS/ROLLER/rollerinput.c"


def read(relative_path: str) -> str:
    return (REPOSITORY_ROOT / relative_path).read_text(encoding="utf-8", errors="replace")


def function_body(text: str, signature: str) -> str:
    """The body of a top-level function: up to the first closing brace in column 0."""
    start = text.index(signature)
    opening = text.index("{", start)
    closing = text.index("\n}", opening)
    return text[opening + 1:closing]


class MenuInputHeldButtonTests(unittest.TestCase):
    """Source checks only: these read the code and cannot run the menu logic."""

    def test_block_flags_exist_on_the_device(self) -> None:
        header = read("PROJECTS/ROLLER/rollerinput.h")
        for field in ("uiMenuBlockedButtons", "uiMenuBlockedGamepadButtons", "uiMenuBlockedHats"):
            self.assertRegex(header, rf"uint32 {field};")

    def test_helper_blocks_while_held_and_clears_on_release(self) -> None:
        helper = function_body(
            read(SOURCE),
            "static int InputMenuUnblockedInput(int iDown, uint32 *puiBlocked, uint32 uiBit, int iBlockHeld)",
        )
        release = helper.index("if (!iDown)")
        clear = helper.index("*puiBlocked &= ~uiBit;")
        block = helper.index("*puiBlocked |= uiBit;")
        self.assertLess(release, clear)
        self.assertLess(clear, block)
        self.assertIn("if (iBlockHeld)", helper)

    def test_blocking_is_on_whenever_menu_input_is_off_or_devices_opened(self) -> None:
        source = read(SOURCE)
        update = function_body(source, "void InputUpdateMenuControls(void)")
        condition = re.search(r"iBlockHeld = ([^;]+);", update)
        self.assertIsNotNone(condition)
        for term in (
            "s_bMenuBlockHeldNext",
            "!iMenuActive",
            "iCaptureActive",
            "s_bMenuWaitForRelease",
            "iAnyButtonContext",
            "iQuitConfirm",
        ):
            self.assertIn(term, condition.group(1))
        # Computed before the devices are read, and handed to every device.
        self.assertLess(update.index("iBlockHeld ="), update.index("InputMenuCollectDeviceState("))
        self.assertIn("iBlockHeld,", update)
        self.assertIn("s_bMenuBlockHeldNext = false;", update)
        refresh = function_body(source, "void InputRefreshDevices(void)")
        self.assertIn("s_bMenuBlockHeldNext = true;", refresh)
        self.assertLess(refresh.index("InputUpdate();"), refresh.index("s_bMenuBlockHeldNext = true;"))

    def test_accept_back_and_directions_use_the_unblocked_state(self) -> None:
        collect = function_body(read(SOURCE), "static void InputMenuCollectDeviceState(")
        # Non-gamepads: button 0 (accept), button 1 (back), hats.
        self.assertIn(
            "InputMenuUnblockedInput(pDevice->pbyButtons[0] != 0, &pDevice->uiMenuBlockedButtons, 1u, iBlockHeld)",
            collect,
        )
        self.assertIn(
            "InputMenuUnblockedInput(pDevice->pbyButtons[1] != 0, &pDevice->uiMenuBlockedButtons, 2u, iBlockHeld)",
            collect,
        )
        self.assertIn("&pDevice->uiMenuBlockedHats, 1u << i, iBlockHeld)", collect)
        self.assertNotIn("&& pDevice->pbyButtons[0])", collect)
        self.assertNotIn("&& pDevice->pbyButtons[1])", collect)
        # Gamepads: accept and back go through the helper; the d-pad reads the unblocked state.
        self.assertIn(
            "InputMenuUnblockedInput(iDown, &pDevice->uiMenuBlockedGamepadButtons, 1u << iButton, iBlockHeld)",
            collect,
        )
        for direction in ("LEFT", "RIGHT", "UP", "DOWN"):
            self.assertIn(f"InputMenuGamepadButtonUnblocked(pDevice, SDL_GAMEPAD_BUTTON_DPAD_{direction})", collect)
            self.assertNotIn(f"InputMenuGamepadButtonDown(pDevice, SDL_GAMEPAD_BUTTON_DPAD_{direction})", collect)

    def test_pause_and_presses_stay_raw(self) -> None:
        collect = function_body(read(SOURCE), "static void InputMenuCollectDeviceState(")
        # Start and Back open the pause menu from the raw state.
        self.assertIn("InputMenuGamepadButtonDown(pDevice, SDL_GAMEPAD_BUTTON_START)", collect)
        self.assertIn("InputMenuGamepadButtonDown(pDevice, SDL_GAMEPAD_BUTTON_BACK)", collect)
        # Presses still come from the previous-state edges.
        self.assertIn("int iPressed = iDown && !pDevice->pbyMenuPrevButtons[i];", collect)
        self.assertIn("int iPressed = iDown && !pDevice->byMenuPrevGamepadButtons[iButton];", collect)


if __name__ == "__main__":
    unittest.main()
