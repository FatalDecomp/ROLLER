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


def function_code(text: str, signature: str) -> str:
    """Blanked code of the one non-stub definition whose header holds
    `signature` (game_render.c also has empty IS_WASM stubs)."""
    code = gpu_renderer_sources.mask_code(text)
    bodies = []
    for match in re.finditer(re.escape(signature), code):
        opening = code.find("{", match.start())
        semicolon = code.find(";", match.start())
        if opening < 0 or (0 <= semicolon < opening):
            continue  # a declaration or a call
        closing = gpu_renderer_sources.matching_close(code, opening)
        body = code[opening + 1:closing]
        if re.fullmatch(r"(\s*\(void\)\w+;)*\s*", body):
            continue  # IS_WASM stub
        bodies.append(body)
    assert len(bodies) == 1, f"{signature}: {len(bodies)} definitions"
    return bodies[0]


# --- SW: the mirbuf copy loops of 3d.c updatescreen, ported ----------------

def sw_copy(x: int, y: int, w: int, h: int, frame_w: int) -> tuple[set, set]:
    """Pixels written by the SW copy: memset(dest, colour, w + 2); then per
    row: border at row[0], w picture pixels at row[1..w], border at row[w+1],
    next row = row + frame_w; then memset(row, colour, w + 2). Returns
    (border pixels, picture pixels) as (column, row) sets."""
    border, picture = set(), set()
    dest = x + y * frame_w
    for i in range(w + 2):
        border.add(divmod(dest + i, frame_w)[::-1])
    row = dest + frame_w
    for _ in range(h):
        border.add(divmod(row, frame_w)[::-1])
        for i in range(w):
            picture.add(divmod(row + 1 + i, frame_w)[::-1])
        border.add(divmod(row + 1 + w, frame_w)[::-1])
        row += frame_w
    for i in range(w + 2):
        border.add(divmod(row + i, frame_w)[::-1])
    return border, picture


# --- GPU: the two quads of game_render_composite_mirror_pass ---------------

def quad_pixels(left: int, right: int, top: int, bottom: int) -> set:
    """Pixels whose centres lie inside a quad with these outer edges."""
    return {(c, r) for c in range(left, right) for r in range(top, bottom)}


def gpu_composite(x: int, y: int, w: int, h: int) -> tuple[set, set]:
    """bl/br/bt/bb and l/r/t/b as written in the source (checked below).
    The picture is drawn over the border quad, so the visible border is the
    border quad minus the picture."""
    border_quad = quad_pixels(x, x + w + 2, y, y + h + 2)
    picture = quad_pixels(x + 1, x + w + 1, y + 1, y + h + 1)
    return border_quad - picture, picture


def views(scr_size: int, frame_w: int):
    """The two views' composite arguments as 3d.c computes them (main
    window winw = frame_w at full size)."""
    s2 = scr_size // 2
    mirror_w, mirror_h = (320 * s2) >> 6, (200 * s2) >> 7
    yield ("rear mirror", (frame_w - mirror_w - 1) // 2, (11 * scr_size) // 64,
           mirror_w, mirror_h)
    s4 = scr_size // 4
    inset_w, inset_h = (320 * s4) >> 5, (200 * s4) >> 6
    yield ("team-mate inset", (frame_w - inset_w - 1) // 2, 0, inset_w, inset_h)


class GpuMirrorBorderTests(unittest.TestCase):
    """Source checks only: these read the code and cannot run the renderer.

    The GPU rear mirror and team-mate inset composite draw SW's geometry:
    a 1 px border whose top-left pixel is the (x, y) 3d.c passes, around the
    picture at x+1, y+1.
    """

    def test_sw_copy_loops_are_the_ones_ported_here(self) -> None:
        three_d = read("3d.c")
        for line in (
            "pDestPtr = &scrbuf[iMirrorXOffset + iMirrorYOffset * winw];",
            "memset(pDestPtr, 0x70, iMirrorWinWidth + 2);",
            "for (pCurrentRowPtr = &pDestPtr[winw];",
            "*pCurrentRowPtr = 0x70;",
            "*pPixelPtr = 0x70;",
            "memset(pCurrentRowPtr, 0x70, iMirrorWinWidth + 2);",
            "pRearViewDestPtr = &scrbuf[(winw - iRearViewWinWidth - 1) / 2];",
            "memset(pRearViewDestPtr, 0x77, iRearViewWinWidth + 2);",
            "for (pRearViewRowPtr = &pRearViewDestPtr[winw];",
            "*pRearViewRowPtr = 0x77;",
            "*pRearViewPixelPtr = 0x77;",
            "memset(pRearViewRowPtr, 0x77, iRearViewWinWidth + 2);",
            "iMirrorXOffset = (winw - iMirrorWinWidth - 1) / 2;",
            "iMirrorYOffset = (11 * scr_size) / 64;",
        ):
            with self.subTest(line=line):
                self.assertIn(line, three_d)

    def test_3d_passes_the_sw_origin_size_flip_and_colour(self) -> None:
        code = gpu_renderer_sources.mask_code(read("3d.c"))
        self.assertRegex(code, r"game_render_composite_mirror_pass\(g_pGameRenderer,\s*"
                               r"iMirrorXOffset, iMirrorYOffset,\s*"
                               r"iMirrorWinWidth, iMirrorWinHeight,\s*true, 0x70\);")
        self.assertRegex(code, r"game_render_composite_mirror_pass\(g_pGameRenderer,\s*"
                               r"\(winw - iRearViewWinWidth - 1\) / 2, 0,\s*"
                               r"iRearViewWinWidth, iRearViewWinHeight,\s*false, 0x77\);")

    def test_composite_rectangles(self) -> None:
        code = function_code(read("game_render.c"), "void game_render_composite_mirror_pass(")
        self.assertIn("float bl = (float)screenX, br = (float)(screenX + screenW + 2);", code)
        self.assertIn("float bt = (float)screenY, bb = (float)(screenY + screenH + 2);", code)
        self.assertIn("float l = (float)(screenX + 1), r = (float)(screenX + screenW + 1);", code)
        self.assertIn("float t = (float)(screenY + 1), b = (float)(screenY + screenH + 1);", code)
        self.assertNotIn("kBorder", code)
        # Border first, picture second, both at the same depth.
        self.assertLess(code.index("scene_render_gpu_screen_quad_flat("),
                        code.index("scene_render_gpu_screen_quad_textured("))
        self.assertIn("const tColor *bc = &palette[borderColorIdx & 0xFF];", code)
        # The flip swaps which screen corner takes which UV corner.
        self.assertRegex(code, r"if \(flipH\) \{\s*px\[0\]=l; py\[0\]=t;\s*px\[1\]=r; py\[1\]=t;\s*"
                               r"px\[2\]=r; py\[2\]=b;\s*px\[3\]=l; py\[3\]=b;\s*\} else \{\s*"
                               r"px\[0\]=r; py\[0\]=t;\s*px\[1\]=l; py\[1\]=t;\s*"
                               r"px\[2\]=l; py\[2\]=b;\s*px\[3\]=r; py\[3\]=b;")

    def test_gpu_pixels_equal_sw_pixels(self) -> None:
        for scr_size, frame_w in ((128, 640), (64, 320)):
            for name, x, y, w, h in views(scr_size, frame_w):
                with self.subTest(view=name, scr_size=scr_size):
                    sw_border, sw_picture = sw_copy(x, y, w, h, frame_w)
                    gpu_border, gpu_picture = gpu_composite(x, y, w, h)
                    self.assertEqual(gpu_border, sw_border)
                    self.assertEqual(gpu_picture, sw_picture)

    def test_svga_numbers(self) -> None:
        expected = {
            "rear mirror": (22, 123, 23, 122),
            "team-mate inset": (0, 101, 1, 100),
        }
        for name, x, y, w, h in views(128, 640):
            with self.subTest(view=name):
                border, picture = gpu_composite(x, y, w, h)
                columns = sorted({c for c, _ in border})
                rows = sorted({r for _, r in border})
                self.assertEqual((columns[0], columns[-1]), (159, 480))
                self.assertEqual((rows[0], rows[-1]), expected[name][:2])
                self.assertEqual((min(c for c, _ in picture), max(c for c, _ in picture)), (160, 479))
                self.assertEqual((min(r for _, r in picture), max(r for _, r in picture)), expected[name][2:])
                # 1 px on every side.
                self.assertEqual(len(border), 2 * (w + 2) + 2 * h)


if __name__ == "__main__":
    unittest.main()
