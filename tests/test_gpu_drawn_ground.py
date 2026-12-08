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


class TrackSurfaceQuadAccessorTests(unittest.TestCase):
    """Source checks only: these read the code and cannot run the renderer.

    The hardware renderer reads the quads the track emitter draws through a
    read-only accessor in drawtrk3.c. The accessor runs the emitter itself, so
    the vertex order it returns is the drawn one by construction.
    """

    def test_accessor_runs_the_emitter_with_render_toggles(self) -> None:
        body = function_body(read("drawtrk3.c"), "bool drawtrk3_track_surface_quad(")
        self.assertIn("emit_track_chunk_surface(uiChunkId, unSurfaceClass, true,", body)
        self.assertIn("capture_track_surface_quad", body)
        self.assertIn("Capture.uiQuadCount != 1", body)

    def test_capture_callback_only_copies(self) -> None:
        body = function_body(read("drawtrk3.c"), "static bool capture_track_surface_quad(")
        self.assertNotIn("game_render", body)
        self.assertNotIn("ed_emit_surface", body)
        self.assertNotIn("TrakPt", body)
        self.assertIn("return true;", body)

    def test_emitter_call_sites(self) -> None:
        text = read("drawtrk3.c")
        calls = re.findall(r"(?<![\w])emit_track_chunk_surface\(", text)
        # definition, full-track walk, renderer path, accessor
        self.assertEqual(len(calls), 4)

    def test_road_strip_order_is_next_p3_next_p2_cur_p2_cur_p3(self) -> None:
        text = read("drawtrk3.c")
        cross = function_body(text, "static void world_verts_cross_first(")
        order = re.findall(r"verts\[(\d)\]\.x = (\w)->pointAy\[(\w+)\]\.fX", cross)
        self.assertEqual(order, [("0", "n", "ptA"), ("1", "n", "ptB"), ("2", "c", "ptB"), ("3", "c", "ptA")])
        emitter = function_body(text, "static bool emit_track_chunk_surface(")
        self.assertIn("aVertices, TrakPt, iNext, iCurrent, 3, 2);", emitter)

    def test_header_declares_the_accessor(self) -> None:
        self.assertIn("bool drawtrk3_track_surface_quad(uint32_t uiChunkId,", read("drawtrk3.h"))


if __name__ == "__main__":
    unittest.main()
