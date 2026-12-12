"""Brake light masks of the car texture files (car_light_masks.c).

Source checks plus a Python copy of the texel rule and the lit colour. When
the retail car textures are present in fatdata/, the rectangles are also
checked against the real texture data; otherwise those tests are skipped.
"""

from pathlib import Path
import re
import struct
import sys
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parent))

import gpu_renderer_sources  # noqa: E402


REPOSITORY_ROOT = Path(__file__).resolve().parents[1]
ROLLER = REPOSITORY_ROOT / "PROJECTS" / "ROLLER"
FATDATA = REPOSITORY_ROOT / "fatdata"


def read(name: str) -> str:
    return (ROLLER / name).read_text(encoding="utf-8", errors="replace")


def read_root(name: str) -> str:
    return (REPOSITORY_ROOT / name).read_text(encoding="utf-8", errors="replace")


def code_of(text: str) -> str:
    return gpu_renderer_sources.mask_code(text)


def parse_tables() -> dict:
    """name -> list of (tile, x0, y0, x1, y1, rule) from car_light_masks.c."""
    code = read("car_light_masks.c")
    tables = {}
    for match in re.finditer(r"static const tCarLightRect (s_a\w+)\[\] = \{(.*?)\};", code, re.S):
        rows = re.findall(r"\{\s*(\d+),\s*(\d+),\s*(\d+),\s*(\d+),\s*(\d+),\s*(RED|ANY)\s*\}", match.group(2))
        tables[match.group(1)] = [tuple(int(v) for v in row[:5]) + (row[5],) for row in rows]
    return tables


# Which table each file uses, as car_light_mask() selects it (checked below).
FILE_TABLES = {
    "XAUTO": "s_aAuto", "YAUTO": "s_aAuto",
    "XDESILVA": "s_aDesilva", "YDESILVA": "s_aDesilva",
    "XPULSE": "s_aPulseX", "YPULSE": "s_aPulseY",
    "XGLOBAL": "s_aGlobalX", "YGLOBAL": "s_aGlobalY",
    "XMILLION": "s_aMillion", "YMILLION": "s_aMillion",
    "XMISSION": "s_aMission", "YMISSION": "s_aMission",
    "XZIZIN": "s_aZizinX", "YZIZIN": "s_aZizinY",
    "XREISE": "s_aReise", "YREISE": "s_aReise",
    "DEATH": "s_aReise",
}


def is_light(rule: str, rgb6) -> bool:
    r, g, b = rgb6
    if rule == "ANY":
        return max(r, g, b) >= 10
    return r >= 10 and 4 * g <= r and 4 * b <= r


def function_body_of(text: str, signature: str) -> str:
    start = text.index(signature)
    opening = text.index("{", start)
    closing = text.index("\n}", opening)
    return text[opening + 1:closing]


def header_define(name: str) -> float:
    match = re.search(r"#define %s\s+([0-9.]+)f" % name, read("car_light_masks.h"))
    return float(match.group(1))


def channel(value: float) -> int:
    if value <= 0.0:
        return 0
    if value >= 255.0:
        return 255
    return int(value + 0.5)


def base_rgb(rgb6):
    return tuple(c * 255 // 63 for c in rgb6)


def lit_rgb(rgb6, boost=None):
    """Python copy of car_light_variant_rgb, brake variant."""
    if boost is None:
        boost = header_define("CAR_LIGHT_LIT_BOOST")
    m = min(max(rgb6), 63)
    t = m / 63.0
    heat = min(1.0, max(0.0, boost * t * t * t))
    return (255, channel(40.0 + 215.0 * heat), channel(16.0 + 200.0 * heat * heat))


def idle_rgb(rgb6, scale=None):
    """Python copy of car_light_variant_rgb, idle variant."""
    if scale is None:
        scale = header_define("CAR_LIGHT_IDLE_SCALE")
    return tuple(channel(c * scale) for c in base_rgb(rgb6))


def unmangle(path: Path) -> bytes:
    """Python copy of loadcompactedfilepart (sound.c)."""
    raw = path.read_bytes()
    length = struct.unpack_from("<i", raw, 0)[0]
    src = 4
    dst = bytearray()
    while len(dst) < length:
        c = raw[src]
        src += 1
        if c == 0:
            break
        if c & 128:
            if c & 64:
                if c & 32:
                    off = ((c & 31) << 8) + raw[src] + 3
                    n = raw[src + 1] + 5
                    src += 2
                else:
                    off = ((c & 3) << 8) + raw[src] + 3
                    n = ((c >> 2) & 7) + 4
                    src += 1
            else:
                off = (c & 63) + 3
                n = 3
            p = len(dst) - off
            for i in range(n):
                dst.append(dst[p + i])
        elif c & 64:
            if c & 32:
                if c & 16:
                    w = dst[-2:]
                    for _ in range((c & 15) + 2):
                        dst += w
                else:
                    v = dst[-1]
                    for _ in range((c & 15) + 3):
                        dst.append(v)
            elif c & 16:
                u = struct.unpack("<h", bytes(dst[-2:]))[0]
                v = u - struct.unpack("<h", bytes(dst[-4:-2]))[0]
                for _ in range((c & 15) + 2):
                    u += v
                    dst += struct.pack("<h", ((u + 0x8000) & 0xFFFF) - 0x8000)
            else:
                u = dst[-1]
                v = u - dst[-2]
                for _ in range((c & 15) + 3):
                    u += v
                    dst.append(u & 0xFF)
        else:
            n = c & 63
            dst += raw[src:src + n]
            src += n
    return bytes(dst[:length])


class CarLightMaskSourceTests(unittest.TestCase):
    """Source checks only: these read the code and cannot run the renderer."""

    def test_module_is_cpu_only(self) -> None:
        for name in ("car_light_masks.c", "car_light_masks.h"):
            self.assertNotIn("SDL", code_of(read(name)), name)

    def test_rectangles_are_inside_tiles_20_and_5(self) -> None:
        tables = parse_tables()
        self.assertEqual(set(tables), set(FILE_TABLES.values()))
        for name, rows in tables.items():
            self.assertTrue(rows, name)
            self.assertIn(20, [row[0] for row in rows], name)
            for tile, x0, y0, x1, y1, rule in rows:
                self.assertIn(tile, (5, 20), name)
                self.assertTrue(0 <= x0 <= x1 <= 63 and 0 <= y0 <= y1 <= 63, (name, x0, y0, x1, y1))
                self.assertIn(rule, ("RED", "ANY"))

    def test_lookup_covers_every_car_type_but_the_formula_car(self) -> None:
        body = code_of(read("car_light_masks.c"))
        lookup = read("car_light_masks.c")
        lookup = lookup[lookup.index("const tCarLightMask *car_light_mask("):]
        for car in ("AUTO", "DESILVA", "PULSE", "GLOBAL", "MILLION", "MISSION", "ZIZIN", "REISE", "DEATH"):
            self.assertRegex(lookup, r"case CAR_%s:\s+return &s_" % car)
        self.assertNotIn("case CAR_F1WACK", lookup)
        self.assertIn("default:          return NULL;", lookup)
        # Both variants (brake, idle) use the same rectangles.
        self.assertIn("if (eVariant < 0 || eVariant >= CAR_LIGHT_VARIANT_COUNT)", body)
        self.assertNotIn("CAR_LIGHT_VARIANT_IDLE", lookup[:lookup.index("bool car_light_texel_is_light(")])
        # X and Y tables, in that order, as FILE_TABLES lists them.
        pairs = dict(re.findall(r"static const tCarLightMask (s_aBrake\w+)\[2\]\s*=\s*\{([^;]*)\};", read("car_light_masks.c")))
        expected = {
            "Auto": ("s_aAuto", "s_aAuto"), "Desilva": ("s_aDesilva", "s_aDesilva"),
            "Pulse": ("s_aPulseX", "s_aPulseY"), "Global": ("s_aGlobalX", "s_aGlobalY"),
            "Million": ("s_aMillion", "s_aMillion"), "Mission": ("s_aMission", "s_aMission"),
            "Zizin": ("s_aZizinX", "s_aZizinY"), "Reise": ("s_aReise", "s_aReise"),
        }
        for car, (x, y) in expected.items():
            self.assertEqual(re.findall(r"CAR_LIGHT_MASK\((\w+)\)", pairs["s_aBrake" + car]), [x, y], car)
        self.assertIn("s_brakeDeath       = CAR_LIGHT_MASK(s_aReise);", read("car_light_masks.c"))

    def test_c_rule_and_colour_match_the_python_copy(self) -> None:
        code = code_of(read("car_light_masks.c"))
        self.assertIn("return iMax >= 10;", code)
        self.assertIn("return iR >= 10 && 4 * iG <= iR && 4 * iB <= iR;", code)
        body = code_of(function_body_of(read("car_light_masks.c"), "void car_light_variant_rgb("))
        idle_start = body.index("if (eVariant == CAR_LIGHT_VARIANT_IDLE) {")
        idle = body[idle_start:body.index("return;", idle_start)]
        for c in ("R", "G", "B"):
            self.assertIn("car_light_channel((float)(pColor->by%s * 255 / 63) * fIdleScale)" % c, idle)
        self.assertIn("float t = (float)iMax / 63.0f;", body)
        self.assertIn("float fHeat = fLitBoost * t * t * t;", body)
        self.assertIn("if (fHeat > 1.0f) fHeat = 1.0f;", body)
        self.assertIn("abyRgb[0] = 255;", body)
        self.assertIn("abyRgb[1] = car_light_channel(40.0f + 215.0f * fHeat);", body)
        self.assertIn("abyRgb[2] = car_light_channel(16.0f + 200.0f * fHeat * fHeat);", body)
        self.assertIn("float fIdleScale = pStrength ? pStrength->fIdleScale : CAR_LIGHT_IDLE_SCALE;", body)
        self.assertIn("float fLitBoost  = pStrength ? pStrength->fLitBoost  : CAR_LIGHT_LIT_BOOST;", body)
        channel_body = code_of(function_body_of(read("car_light_masks.c"), "static uint8 car_light_channel("))
        self.assertIn("return (uint8)(fValue + 0.5f);", channel_body)
        self.assertEqual(header_define("CAR_LIGHT_IDLE_SCALE"), 0.45)
        self.assertEqual(header_define("CAR_LIGHT_LIT_BOOST"), 0.0)

    def test_apply_uses_the_atlas_addressing(self) -> None:
        code = code_of(read("car_light_masks.c"))
        self.assertIn("int iSrc = (iRow * 64 + y) * 256 + iCol * 64 + x;", code)
        self.assertIn("&pRgba[((iRow * 64 + y) * iAtlasW + iCol * 64 + x) * 4]", code)
        self.assertIn("if (byIdx == 0)", code)
        atlas = read("game_render_hardware.c")
        self.assertIn("int srcOff = (row * 64 + y) * 256 + col * 64 + x;", atlas)

    def test_listed_with_the_desktop_hardware_files(self) -> None:
        build = read_root("build.zig")
        self.assertIn('"PROJECTS/ROLLER/car_mesh_gpu.c",\n'
                      '                "PROJECTS/ROLLER/car_light_masks.c",', build)
        self.assertEqual(build.count('"PROJECTS/ROLLER/car_light_masks.c"'), 1)
        cmake = read_root("CMakeLists.txt")
        native = re.search(r"set\(ROLLER_GAME_NATIVE_SOURCES(.*?)\)", cmake, re.S).group(1)
        web = re.search(r"set\(ROLLER_GAME_WEB_SOURCES(.*?)\)", cmake, re.S).group(1)
        self.assertIn("PROJECTS/ROLLER/car_light_masks.c", native)
        self.assertNotIn("car_light_masks.c", web)
        self.assertIn("KEEP|PROJECTS/ROLLER/car_light_masks.c", read_root("roller-core.srclist"))


class CarLightRuleTests(unittest.TestCase):
    """The texel rule and the lit colour on palette colours (6-bit)."""

    def test_red_rule(self) -> None:
        for colour in ((63, 0, 0), (57, 0, 0), (39, 0, 0), (25, 0, 0), (10, 2, 2)):
            self.assertTrue(is_light("RED", colour), colour)
        not_lights = (
            (0, 0, 0),      # black outline
            (9, 0, 0),      # near black
            (42, 21, 0),    # orange number plate (palette 167)
            (63, 31, 0),    # amber (palette 171)
            (63, 0, 28),    # pink body (palette 183)
            (63, 63, 0),    # yellow
            (0, 63, 0),     # green body
        )
        for colour in not_lights:
            self.assertFalse(is_light("RED", colour), colour)

    def test_any_rule(self) -> None:
        self.assertTrue(is_light("ANY", (16, 7, 0)))   # brown light of the advanced PULSE
        self.assertFalse(is_light("ANY", (0, 0, 0)))
        self.assertFalse(is_light("ANY", (9, 9, 9)))

    def test_lit_colour_is_brighter_at_every_boost(self) -> None:
        for boost in (0.0, 0.5, 1.0, 3.0):
            previous = None
            for m in range(10, 64):
                r, g, b = lit_rgb((m, 0, 0), boost)
                self.assertEqual(r, 255)
                self.assertGreaterEqual(g, b)
                if previous:
                    self.assertGreaterEqual(g, previous[1])
                    self.assertGreaterEqual(b, previous[2])
                previous = (r, g, b)
                # Every lit texel is brighter than its base texel.
                self.assertGreater(sum((r, g, b)), sum(base_rgb((m, 0, 0))) + 40, (boost, m))

    def test_default_boost_is_one_bright_red(self) -> None:
        # Boost 0 (the default): every lit texel is the same bright red.
        for m in range(10, 64):
            self.assertEqual(lit_rgb((m, 0, 0)), (255, 40, 16))
        self.assertEqual(lit_rgb((16, 7, 0)), (255, 40, 16))

    def test_boost_gives_a_white_hot_core(self) -> None:
        # Dim edge texels stay red, the brightest turn white-hot.
        r, g, b = lit_rgb((15, 0, 0), 1.0)
        self.assertLess(g, 60)
        self.assertLess(b, 30)
        self.assertEqual(lit_rgb((63, 0, 0), 1.0), (255, 255, 216))
        # Heat is clamped: a larger boost cannot overflow.
        self.assertEqual(lit_rgb((63, 0, 0), 3.0), (255, 255, 216))

    def test_idle_colour_keeps_the_hue_darker(self) -> None:
        scale = header_define("CAR_LIGHT_IDLE_SCALE")
        for colour in ((63, 0, 0), (39, 0, 0), (25, 0, 0), (16, 7, 0), (53, 0, 0)):
            idle = idle_rgb(colour)
            base = base_rgb(colour)
            for i, d in zip(idle, base):
                self.assertLessEqual(abs(i - d * scale), 0.5)
            self.assertLess(sum(idle), sum(base))
        # Brake against idle: clearly brighter for every light red.
        for m in range(10, 64):
            self.assertGreater(sum(lit_rgb((m, 0, 0))), 2 * sum(idle_rgb((m, 0, 0))))

    def test_default_lit_luminance_against_base_and_idle(self) -> None:
        def luminance(rgb):
            return 0.2126 * rgb[0] + 0.7152 * rgb[1] + 0.0722 * rgb[2]
        for m in range(10, 64):
            lit = luminance(lit_rgb((m, 0, 0)))
            # Even against the brightest painted red (252, 0, 0) the lit state
            # has about 1.57 times the luminance, and over 3 times the idle state.
            self.assertGreater(lit, 1.5 * luminance(base_rgb((m, 0, 0))), m)
            self.assertGreater(lit, 3.0 * luminance(idle_rgb((m, 0, 0))), m)


@unittest.skipUnless((FATDATA / "XAUTO.BM").exists() and (FATDATA / "PALETTE.PAL").exists(),
                     "retail car textures not present")
class CarLightRetailDataTests(unittest.TestCase):
    """Checks the rectangles against the retail texture files."""

    @classmethod
    def setUpClass(cls) -> None:
        pal = (FATDATA / "PALETTE.PAL").read_bytes()
        cls.palette = [(pal[i * 3], pal[i * 3 + 1], pal[i * 3 + 2]) for i in range(256)]
        cls.tables = parse_tables()

    def test_every_rectangle_selects_one_light(self) -> None:
        for name, table in FILE_TABLES.items():
            path = FATDATA / (name + ".BM")
            if not path.exists():
                continue
            tex = unmangle(path)
            for tile, x0, y0, x1, y1, rule in self.tables[table]:
                count = 0
                for y in range(y0, y1 + 1):
                    for x in range(x0, x1 + 1):
                        index = tex[tile * 4096 + y * 64 + x]
                        if index and is_light(rule, self.palette[index]):
                            count += 1
                # The smallest light (the rear window centre light) has 58
                # texels; a rectangle on body paint or empty space has none or
                # far more than a light.
                self.assertGreaterEqual(count, 50, (name, tile, x0, y0))
                self.assertLessEqual(count, 700, (name, tile, x0, y0))

    def test_tiles_20_and_5_belong_to_one_polygon_each(self) -> None:
        # Recolouring a tile changes only that polygon (carplans.c).
        text = read("carplans.c")
        for design in ("xauto", "xdesilva", "xpulse", "xglobal", "xmillion", "xmission", "xzizin", "xreise"):
            pols = re.search(r"tPolygon %s_pols\[\d+\] =\s*\{(.*?)\n\};" % design, text, re.S).group(1)
            anms = re.search(r"tAnimation %s_anms\[\d+\] =\s*\{(.*?)\n\};" % design, text, re.S).group(1)
            words = [int(w) for w in re.findall(r"\},\s*(\d+)u?,\s*-?\d+,", pols)]
            frames = [int(v) for v in re.findall(r"(\d+)u", anms)]
            backs = re.search(r"unsigned int %s_backs\[\] = \{([^}]*)\}" % design, text).group(1)
            back_words = [int(v) for v in backs.split(",")]
            for tile in (5, 20):
                front = [w for w in words if not (w & 0x200) and (w & 0x100) and (w & 0xFF) == tile]
                self.assertEqual(len(front), 1, (design, tile))
                self.assertFalse([f for f in frames if (f & 0x100) and (f & 0xFF) == tile], (design, tile))
                self.assertFalse([b for b in back_words if (b & 0x100) and (b & 0xFF) == tile], (design, tile))


if __name__ == "__main__":
    unittest.main()
