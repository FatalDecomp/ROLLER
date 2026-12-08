from pathlib import Path
import re
import unittest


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


def uv_table(body: str, name: str) -> list:
    """The four {u, v} pairs of a float name[4][2] initialiser, as strings."""
    match = re.search(re.escape(name) + r"\[4\]\[2\]\s*=\s*\{(.*?)\};", body, re.S)
    return re.findall(r"\{\s*(\w+)\s*,\s*(\w+)\s*\}", match.group(1))


class CarBackTwinUvTests(unittest.TestCase):
    """Source checks only: these read the code and cannot run the renderer.

    The hardware renderer draws the back side of a FLIP_BACKFACE car polygon as
    a second quad with the vertices in reverse order. SW draws that side with
    the polygon's own vertex order and texture corners (POLYTEX swaps vertices
    and u together for a polygon facing away), so every vertex keeps its front
    corner. The back quad must do the same, or the back texture is upside down
    (the inside of the wheel panels then shows black wedges below the car).
    """

    def test_front_corners_match_the_software_corners(self) -> None:
        body = function_body(read("game_render_hardware.c"), "static bool build_car_mesh(")
        self.assertEqual(uv_table(body, "uvs"), [("u1", "v0"), ("u0", "v0"), ("u0", "v1"), ("u1", "v1")])
        corners = function_body(read("editor_surface.c"), "bool ed_surface_compute_render_uvs(")
        self.assertIn("aiUCorner[ED_SURFACE_VERTEX_COUNT] = { 1, 0, 0, 1 };", corners)
        self.assertIn("aiVCorner[ED_SURFACE_VERTEX_COUNT] = { 0, 0, 1, 1 };", corners)

    def test_back_quad_vertices_keep_their_front_corners(self) -> None:
        body = function_body(read("game_render_hardware.c"), "static bool build_car_mesh(")
        self.assertIn("uint8 vi = pols[p].verts[3 - v];", body)
        front = uv_table(body, "uvs")
        back = uv_table(body, "uvsBack")
        self.assertEqual(len(back), 4)
        for slot in range(4):
            u, v = front[3 - slot]
            self.assertEqual(back[slot], (u + "b", v + "b"), "slot %d" % slot)

    def test_software_swap_moves_u_with_the_vertices(self) -> None:
        polytex = read("polytex.c")
        swap = polytex.index("if ((uiSurfaceType & (SURFACE_FLAG_FLIP_BACKFACE | SURFACE_FLAG_BACK)) != 0)")
        block = polytex[swap:polytex.index("// Apply vertical tex coord flipping", swap)]
        self.assertIn("iShouldFlipHoriz = iShouldFlipHoriz == 0;", block)
        self.assertIn("startsx[1] = startsx[0];", block)


if __name__ == "__main__":
    unittest.main()
