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


class DrawnGroundShadowTests(unittest.TestCase):
    """The grounded shadow keeps its physics vertices and is pulled toward the
    eye by what it needs to clear the drawn ground triangles."""

    def test_drawn_triangles_split_as_the_renderer_splits(self) -> None:
        quads = read("scene_render_gpu_quads.c")
        self.assertIn("static const int orderA[6] = {0,1,2, 0,2,3};", quads)
        self.assertIn("static const int orderB[6] = {1,2,3, 1,3,0};", quads)
        uv = read("scene_render_gpu_uv.c")
        diagonal = uv.index("splitAValid = (sArea012 >= 0.0f) == (sArea023 >= 0.0f);")
        gate = uv.rindex("if ((surfaceFlags & SURFACE_FLAG_CONCAVE) != 0 && uIsFloorLike) {", 0, diagonal)
        self.assertLess(gate, diagonal)
        self.assertIn("bool layoutB = fabsf(verts[0].z - verts[3].z) < fabsf(verts[0].z - verts[1].z);", quads)
        self.assertIn("bool isWall = !isBuilding && (surfaceFlags & SURFACE_FLAG_TEXTURE_PAIR) && wide_on;", quads)
        self.assertIn("float vvzc = (vvz < 80.0f) ? 80.0f : vvz;", uv)
        text = read("game_render_hardware.c")
        build = function_body(text, "static void drawn_ground_build(")
        self.assertIn("drawtrk3_track_surface_quad(", build)
        self.assertIn("if (flags & SURFACE_FLAG_SKIP_RENDER) continue;", build)
        other = build.index("if (drawn_quad_other_split(quad, flags, vp)) {")
        self.assertLess(other, build.index("drawn_tri_add(d, q[1], q[2], q[3]);"))
        self.assertLess(build.index("drawn_tri_add(d, q[1], q[3], q[0]);"), build.index("drawn_tri_add(d, q[0], q[1], q[2]);"))
        self.assertIn("drawn_tri_add(d, q[0], q[2], q[3]);", build)
        split = function_body(text, "static bool drawn_quad_other_split(")
        for condition in ("SURFACE_FLAG_TEXTURE_PAIR", "SURFACE_FLAG_CONCAVE", "SURFACE_FLAG_APPLY_TEXTURE", "!wide_on",
                          "fabsf(quad[0][2] - quad[3][2]) < fabsf(quad[0][2] - quad[1][2])",
                          "fabsf(nz) > sqrtf(nx * nx + ny * ny)", "if (cw < 80.0f) cw = 80.0f;",
                          "return (area012 >= 0.0f) != (area023 >= 0.0f);"):
            self.assertIn(condition, split)

    def test_only_ground_classes_are_modelled(self) -> None:
        text = read("game_render_hardware.c")
        start = text.index("static const uint16_t kDrawnGroundClasses[GRHW_DRAWN_CLASSES] = {")
        table = text[start:text.index("};", start)]
        self.assertEqual(table.count("ROLLER_ED_SURFACE_CLASS_"), 8)
        for excluded in ("CLASS_LEFT_WALL", "CLASS_RIGHT_WALL", "CLASS_ROOF", "CLASS_SIGN", "CLASS_BUILDING"):
            self.assertNotIn(excluded + ",", table)

    def test_grounded_pieces_get_the_measured_pull(self) -> None:
        text = read("game_render_hardware.c")
        body = function_body(text, "void game_render_hw_draw_car(")
        self.assertIn("apply_sink_pull(shadowMvp, shadow_piece_pull(&ground, pieces[p], vp));", body)
        self.assertNotIn("shadow_pull_fraction(vp, centreWorld)", body)
        piece = function_body(text, "static float shadow_piece_pull(")
        self.assertIn("drawn_need_triangle(d, piece[0], piece[1], piece[2], g->eye, 0.0f)", piece)
        self.assertIn("drawn_need_triangle(d, piece[0], piece[2], piece[3], g->eye, 0.0f)", piece)
        self.assertIn("GRHW_DRAWN_MAX_PULL / farDepth", piece)
        self.assertIn("GRHW_SINK_MAX_FRACTION", piece)

    def test_shadow_vertices_stay_on_the_physics_ground(self) -> None:
        pieces = function_body(read("game_render_hardware.c"), "static int grounded_shadow_pieces(")
        self.assertIn("ground_height_below(", pieces)
        self.assertNotIn("drawn_", pieces)

    def test_need_follows_the_view_ray(self) -> None:
        need = function_body(read("game_render_hardware.c"), "static float drawn_point_need(")
        self.assertIn("if (!(eyeSide > 0.0f)) return 0.0f;", need)
        self.assertIn("return (h * t->n[2] / cosRay + GRHW_DRAWN_MARGIN) / len;", need)


class DrawnGroundBodyTests(unittest.TestCase):
    """The body pull keeps its physics term and adds the drawn ground term."""

    def test_body_pull_uses_the_larger_of_both_terms(self) -> None:
        body = function_body(read("game_render_hardware.c"), "static float car_sink_pull(")
        physics = body.index("float physicsPull = pull.pullFraction < limit ? pull.pullFraction : limit;")
        drawn = body.index("drawn_need_triangle(d, hitbox[0], hitbox[1], hitbox[2], g->eye, GRHW_SINK_MIN_DEPTH)")
        self.assertLess(physics, drawn)
        self.assertIn("drawn_need_triangle(d, hitbox[0], hitbox[2], hitbox[3], g->eye, GRHW_SINK_MIN_DEPTH)", body)
        self.assertIn("drawn_need_point(d, hitbox[k], g->eye, GRHW_SINK_MIN_DEPTH)", body)
        self.assertIn("GRHW_SINK_MAX_PULL / maxDepth", body)
        self.assertIn("GRHW_DRAWN_MAX_PULL / maxDepth", body)
        self.assertIn("return physicsPull > drawnPull ? physicsPull : drawnPull;", body)


if __name__ == "__main__":
    unittest.main()
