"""GPU textures must never have a mip level that SDL's Vulkan mipmap blit leaves unwritten.

SDL 3.2.22's Vulkan SDL_GenerateMipmapsForGPUTexture sizes each level as
(width >> level) x (height >> level) without clamping to 1, so the level count
must follow the shorter side of the texture.
"""

from pathlib import Path
import re
import unittest


REPOSITORY_ROOT = Path(__file__).resolve().parents[1]
SOURCES = REPOSITORY_ROOT / "PROJECTS" / "ROLLER"


def function_body(source: str, signature: str) -> str:
    start = source.index(signature)
    open_brace = source.index("{", start)
    depth = 0
    for position in range(open_brace, len(source)):
        if source[position] == "{":
            depth += 1
        elif source[position] == "}":
            depth -= 1
            if depth == 0:
                return source[open_brace : position + 1]
    raise AssertionError(f"unterminated body for {signature}")


class GpuMipLevelCountTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cls.sources = {
            path.name: path.read_text(encoding="utf-8", errors="replace")
            for path in sorted(SOURCES.glob("*.c"))
        }

    def test_level_count_follows_the_shorter_side(self) -> None:
        signature = "static Uint32 mip_level_count(int w, int h)"
        owners = [name for name, text in self.sources.items() if signature in text]
        self.assertEqual(len(owners), 1, owners)
        body = function_body(self.sources[owners[0]], signature)
        self.assertRegex(body, r"\(\s*w\s*<\s*h\s*\?\s*w\s*:\s*h\s*\)")
        self.assertNotRegex(body, r"\(\s*w\s*>\s*h\s*\?\s*w\s*:\s*h\s*\)")

    def test_every_level_count_comes_from_mip_level_count(self) -> None:
        for name, text in self.sources.items():
            for match in re.finditer(r"\bnum_levels\s*=\s*([^,;\n]+)", text):
                value = match.group(1).strip()
                self.assertIn(value, ("1", "levels"), f"{name}: num_levels = {value}")
            for match in re.finditer(r"\bUint32\s+levels\s*=\s*([^;]+);", text):
                self.assertIn("mip_level_count(", match.group(1), f"{name}: levels = {match.group(1)}")


if __name__ == "__main__":
    unittest.main()
