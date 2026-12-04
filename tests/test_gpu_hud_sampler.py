"""The GPU HUD overlay must be sampled with the always-nearest sampler.

The HUD is the game's palette-indexed pixel art. The user's world texture
filter (r->sampler: bilinear or anisotropic, trilinear, LOD bias) smooths it
whenever the render target is larger than the HUD source.
"""

from pathlib import Path
import re
import sys
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parent))

import gpu_renderer_sources  # noqa: E402


class GpuHudSamplerTests(unittest.TestCase):
    def test_hud_overlay_binds_the_nearest_sampler(self) -> None:
        source = gpu_renderer_sources.load().text
        bindings = re.findall(
            r"\.texture\s*=\s*r->hudOverlayTex\s*;\s*\w+\.sampler\s*=\s*r->(\w+)\s*;",
            source,
        )
        self.assertGreater(len(bindings), 0, "no HUD sampler binding found")
        self.assertEqual(set(bindings), {"samplerNearest"}, bindings)


if __name__ == "__main__":
    unittest.main()
