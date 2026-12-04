"""The GPU HUD overlay must be sampled with the always-nearest sampler.

The HUD is the game's palette-indexed pixel art. The user's world texture
filter (r->sampler: bilinear or anisotropic, trilinear, LOD bias) smooths it
whenever the render target is larger than the HUD source.
"""

from pathlib import Path
import re
import unittest


REPOSITORY_ROOT = Path(__file__).resolve().parents[1]
SOURCE = REPOSITORY_ROOT / "PROJECTS" / "ROLLER" / "scene_render_gpu.c"


class GpuHudSamplerTests(unittest.TestCase):
    def test_hud_overlay_binds_the_nearest_sampler(self) -> None:
        source = SOURCE.read_text(encoding="utf-8", errors="replace")
        bindings = re.findall(
            r"\.texture\s*=\s*r->hudOverlayTex\s*;\s*\w+\.sampler\s*=\s*r->(\w+)\s*;",
            source,
        )
        self.assertGreater(len(bindings), 0, "no HUD sampler binding found")
        self.assertEqual(set(bindings), {"samplerNearest"}, bindings)


if __name__ == "__main__":
    unittest.main()
