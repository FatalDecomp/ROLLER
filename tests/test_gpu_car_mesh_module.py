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


def read_root(name: str) -> str:
    return (REPOSITORY_ROOT / name).read_text(encoding="utf-8", errors="replace")


def function_body(text: str, signature: str) -> str:
    """The body of a top-level function: up to the first closing brace in column 0."""
    start = text.index(signature)
    opening = text.index("{", start)
    closing = text.index("\n}", opening)
    return text[opening + 1:closing]


def code_of(text: str) -> str:
    return gpu_renderer_sources.mask_code(text)


class SharedCarMeshModuleTests(unittest.TestCase):
    """Source checks only: these read the code and cannot run the renderer.

    The hardware car body mesh (front quads, reversed back quads, animation
    lookup, flat colour remap, atlas UVs) is built in one place,
    car_mesh_gpu.c, and the race renderer uses it.
    """

    def test_module_is_cpu_only(self) -> None:
        for name in ("car_mesh_gpu.c", "car_mesh_gpu.h"):
            text = read(name)
            self.assertNotIn("SDL", code_of(text), name)

    def test_race_builder_uses_the_module_per_animation_frame(self) -> None:
        body = function_body(read("game_render_hardware.c"), "static bool build_car_mesh(")
        code = code_of(body)
        self.assertIn("car_mesh_gpu_atlas(out->atlas != NULL, numTiles, atlasH)", code)
        self.assertIn("car_mesh_gpu_build_body(designIdx, animFrame, carIdx & 1, pal, advancedCars,", code)
        self.assertIn("bool advancedCars = (textures_off & TEX_OFF_ADVANCED_CARS) != 0;", code)
        # The body loops live only in the module now.
        self.assertNotIn("uvsBack", code)
        self.assertNotIn("pols[p].verts", code)
        # The race keeps its own shadow quads after the body.
        loop = code.index("for (int animFrame = 0; animFrame < GRHW_ANIM_FRAMES; animFrame++)")
        build = code.index("car_mesh_gpu_build_body(", loop)
        body_count = code.index("out->bodyIndexCount = idxCount;", build)
        shadow = code.index("car_shadow_footprint(designIdx, footX, footY);", body_count)
        self.assertLess(build, body_count)
        self.assertLess(body_count, shadow)

    def test_no_other_copy_of_the_animation_lookup(self) -> None:
        hardware = code_of(read("game_render_hardware.c"))
        self.assertNotIn("resolve_car_tex", hardware)
        self.assertNotRegex(hardware, r"framesAy\[")

    def test_white_texel_rule(self) -> None:
        body = function_body(read("car_mesh_gpu.c"), "CarMeshGpuAtlas car_mesh_gpu_atlas(")
        self.assertIn("a.hasAtlas = atlasExists && numTiles > 0;", body)
        self.assertIn("a.atlasH   = a.hasAtlas ? (float)atlasH : 1.0f;", body)
        self.assertIn("a.whiteU   = a.hasAtlas ? 0.5f / 256.0f : 0.5f;", body)
        self.assertIn("a.whiteV   = a.hasAtlas ? (atlasH - 0.5f) / a.atlasH : 0.5f;", body)

    def test_back_only_polygons_get_no_back_quad(self) -> None:
        body = code_of(function_body(read("car_mesh_gpu.c"), "bool car_mesh_gpu_build_body("))
        back_loop = body.index("uint32 rawFront = pols[p].uiTex;")
        self.assertIn("if (!(rawFront & SURFACE_FLAG_FLIP_BACKFACE)) continue;", body[back_loop:])
        # Only the back loop reverses vertices, and only one back loop exists.
        self.assertEqual(body.count("verts[3 - v]"), 1)
        self.assertEqual(body.count("uint32 rawFront = pols[p].uiTex;"), 1)

    def test_software_draws_a_facing_away_polygon_only_with_flip_backface(self) -> None:
        # The rule the module follows: car.c (race) and func3.c (DrawCar).
        car = read("car.c")
        self.assertIn("if ((pPols->uiTex & SURFACE_FLAG_FLIP_BACKFACE) != 0 || fBackfaceDotProduct <= 0.0) {", car)
        func3 = read("func3.c")
        self.assertIn("if ((pPols->uiTex & SURFACE_FLAG_FLIP_BACKFACE) != 0 || dDotProduct <= 0.0)", func3)

    def test_listed_with_the_desktop_hardware_files(self) -> None:
        build = read_root("build.zig")
        self.assertIn('"PROJECTS/ROLLER/game_render_hardware.c",\n'
                      '                "PROJECTS/ROLLER/car_mesh_gpu.c",', build)
        self.assertEqual(build.count('"PROJECTS/ROLLER/car_mesh_gpu.c"'), 1)
        cmake = read_root("CMakeLists.txt")
        native = re.search(r"set\(ROLLER_GAME_NATIVE_SOURCES(.*?)\)", cmake, re.S).group(1)
        web = re.search(r"set\(ROLLER_GAME_WEB_SOURCES(.*?)\)", cmake, re.S).group(1)
        self.assertIn("PROJECTS/ROLLER/car_mesh_gpu.c", native)
        self.assertNotIn("car_mesh_gpu.c", web)
        self.assertIn("KEEP|PROJECTS/ROLLER/car_mesh_gpu.c", read_root("roller-core.srclist"))

    def test_vertex_layout_matches_the_car_pipeline_layout(self) -> None:
        header = code_of(read("car_mesh_gpu.h"))
        layout = re.search(r"typedef struct \{(.*?)\} CarMeshGpuVertex;", header, re.S).group(1)
        fields = re.findall(r"float\s+(\w+\[\d\]);", layout)
        self.assertEqual(fields, ["position[3]", "uv[2]", "color[4]"])
        internal = code_of(read("scene_render_gpu_internal.h"))
        scene = re.search(r"typedef struct \{(.*?)\} SceneGPUMeshVertex;", internal, re.S).group(1)
        self.assertEqual(re.findall(r"float\s+(\w+\[\d\]);", scene), fields)


if __name__ == "__main__":
    unittest.main()
