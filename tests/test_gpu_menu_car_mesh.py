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
    """The body of a top-level function: up to the first closing brace in column 0."""
    start = text.index(signature)
    opening = text.index("{", start)
    closing = text.index("\n}", opening)
    return text[opening + 1:closing]


def code_of(text: str) -> str:
    return gpu_renderer_sources.mask_code(text)


class MenuCarMeshTests(unittest.TestCase):
    """Source checks only: these read the code and cannot run the renderer.

    The menu car preview builds its car body with the shared builder
    (car_mesh_gpu.c), the same one the race uses. It keeps its own atlas
    upload, pipelines and shadow quad.
    """

    def test_menu_builds_the_body_with_the_shared_builder(self) -> None:
        body = code_of(function_body(read("menu_render_gpu.c"),
                                     "void menu_render_gpu_load_car_mesh_variant("))
        self.assertIn("BuildCarTextureAtlas(r, carIdx, pal,", body)
        self.assertIn("car_mesh_gpu_atlas(atlas != NULL, numTiles, atlasH)", body)
        self.assertIn("car_mesh_gpu_build_body(carIdx, 0, bodyVariant, pal, wantAdvanced, &atlasInfo,", body)
        # The car select preview passes body variant 0.
        plain = function_body(read("menu_render_gpu.c"), "void menu_render_gpu_load_car_mesh(")
        self.assertIn("menu_render_gpu_load_car_mesh_variant(r, carIdx, 0, pal);", plain)
        self.assertIn("mv->color[3] = 0.5f;", body)  # own shadow quad

    def test_menu_has_no_copy_of_the_polygon_loops(self) -> None:
        code = code_of(read("menu_render_gpu.c"))
        for gone in ("verts[3 - v]", "pBacks", "framesAy", "SURFACE_FLAG_BACK",
                     "SURFACE_FLAG_FLIP_BACKFACE", "car_flat_remap"):
            self.assertNotIn(gone, code)

    def test_menu_vertex_is_the_shared_vertex(self) -> None:
        self.assertIn("typedef CarMeshGpuVertex MeshVertex;", read("menu_render_gpu.c"))

    def test_preview_maps_car_space_to_the_preview_space(self) -> None:
        body = function_body(read("menu_render_gpu.c"), "void menu_render_gpu_draw_car_preview(")
        self.assertIn("static const float carToYUp[16] = {", body)
        self.assertIn("Mat4Multiply(model, yawModel, carToYUp);", body)
        # GPU X = car Y, GPU Y = car Z, GPU Z = car X (column-major columns).
        table = body[body.index("carToYUp[16] = {"):body.index("};", body.index("carToYUp[16] = {"))]
        numbers = [float(n) for n in re.findall(r"(-?\d+\.\d+)f", table)]
        self.assertEqual(numbers, [0, 0, 1, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 1])

    def test_software_preview_draws_animation_frame_zero(self) -> None:
        sw = read("menu_render_software.c")
        self.assertIn("DrawCar(sw->scene, sw->loadedCarIdx, distance, (int)angle, 0);", sw)


if __name__ == "__main__":
    unittest.main()
