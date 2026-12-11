"""Core identity, gate, metadata, and frontier tests."""
import unittest

from metal_frame_frontier import analyze


def line(kind, **fields):
    return "2026-12-01 06:54:17.000 Df test[1:2] (test) NMFRAME event=" + kind + " " + " ".join(
        f"{key}={value}" for key, value in fields.items())


def edge(src, dst, *, pid=90, session=5, cb=1, draw=1, seed=3,
         srcplane=0, dstplane=0, role="fragment0", drawkind="direct", extra=""):
    row = line("edge", t=50, pid=pid, session=session, cb=cb, part=0, draw=draw,
               src=src, srcseed=seed, srcplane=srcplane, dst=dst, dstplane=dstplane,
               srcrole=role, dstrole="color0", drawkind=drawkind)
    return row + (" " + extra if extra else "")


def base(rows):
    return analyze(rows, source_pid=77, origin="vt", head=1,
                   gate_start="2026-12-01T06:54:16", gate_end="2026-12-01T06:54:18")


def flips(sid=42, head=1, flip=8, writer=10, swap_t=100, latch_t=110):
    return [line("swap", t=swap_t, head=head, pipe=head, head_space="kms", flip=flip, sid=sid, writer=writer),
            line("latch", t=latch_t, head=head, pipe=head, head_space="kms", flip=flip, sid=sid, writer=writer)]


def source(sid=10, seed=3):
    return line("source", t=10, pid=77, session=100, frame=1, sid=sid, seed=seed,
                pts=500, scale=60000, epoch=0, origin="vt")


class FrontierTests(unittest.TestCase):
    def test_static_reachability_never_claims_a_pts_link(self):
        result = base([source(), edge(10, 42), edge(10, 43, draw=2, extra="src_tex=77"),
                       *flips(), *flips(sid=43, flip=9)])
        self.assertEqual(result["static_source_graph_intersections"], ["sid:10", "sid:42"])
        self.assertIn("no confirmed PTS-to-frame", result["interpretation"])
        self.assertNotIn("pts", str(result["source_surfaces"]).lower())
        self.assertEqual(result["capture"]["ambiguous_sid_texture_edge_count"], 1)

    def test_roles_planes_seed_count_and_missing_writer_are_reported(self):
        rows = [edge(127, 42, seed=71, srcplane=1, role="fragment3", drawkind="indexed"),
                edge(127, 42, cb=2, draw=2, seed=72, srcplane=1, role="fragment3", drawkind="indexed"),
                *flips()]
        result = base(rows)
        item = result["latch_input_surfaces"][0]["direct_inputs"][0]
        self.assertEqual((item["role"], item["source_plane"], item["destination_plane"]),
                         ("fragment3", 1, 0))
        self.assertEqual(item["distinct_source_seed_count"], 2)
        self.assertEqual(item["unproduced_source_seeds"], [71, 72])

    def test_surface_info_is_tied_to_the_exact_consuming_cb(self):
        rows = [edge(10, 42, cb=1), edge(10, 42, cb=2, draw=2),
                line("surface_info", pid=90, session=5, cb=1, sid=10, plane=0,
                     format="P010", width=3840, height=2160, planes=2), *flips()]
        result = base(rows)
        item = result["latch_input_surfaces"][0]["direct_inputs"][0]
        metadata = item["surface_info_same_consuming_cb"]
        self.assertEqual([(row["pid"], row["session"], row["cb"], row["format"], row["width"])
                          for row in metadata], [(90, 5, 1, "P010", 3840)])

    def test_conflicting_surface_info_for_one_use_is_not_selected(self):
        rows = [edge(127, 42),
                line("surface_info", pid=90, session=5, cb=1, sid=127, plane=0,
                     format="P010", width=3840, height=2160, planes=2),
                line("surface_info", pid=90, session=5, cb=1, sid=127, plane=0,
                     format="P010", width=1920, height=1080, planes=2), *flips()]
        result = base(rows)
        item = result["latch_input_surfaces"][0]["direct_inputs"][0]
        self.assertEqual(item["surface_info_same_consuming_cb"], [])
        self.assertEqual(item["surface_info_conflict_count"], 1)

    def test_private_texture_nodes_are_process_session_scoped(self):
        rows = [edge(0, 42, pid=90, session=5, extra="src_tex=7"),
                edge(0, 0, pid=91, session=5, draw=2, extra="src_tex=7 dst_tex=8"), *flips()]
        result = base(rows)
        inputs = {item["input"] for item in result["latch_input_surfaces"][0]["direct_inputs"]}
        self.assertIn("tex:pid=90/session=5/id=7", inputs)
        self.assertNotIn("tex:pid=91/session=5/id=7", inputs)

    def test_head_filter_and_blit_draw_operation(self):
        rows = [source(), edge(10, 42, drawkind="blit_copy", role="blit_source"),
                *flips(sid=99, head=0), *flips(),
                *flips(sid=43, flip=9, swap_t=200, latch_t=190),
                line("swap", t=300, head=1, pipe=1, head_space="kms", flip=10, sid=44, writer=10),
                line("swap", t=301, head=1, pipe=1, head_space="kms", flip=10, sid=45, writer=10),
                line("latch", t=310, head=1, pipe=1, head_space="kms", flip=10, sid=44, writer=10)]
        result = base(rows)
        self.assertEqual(result["paired_actual_swap_latch_count"], 1)
        self.assertEqual(result["reversed_swap_latch_cookie_count"], 1)
        self.assertEqual(result["ambiguous_swap_latch_cookie_count"], 1)
        ops = result["latch_input_surfaces"][0]["direct_inputs"][0]["draw_operations"]
        self.assertEqual(ops, {"blit_copy": 1})

    def test_wall_clock_gate_excludes_rows_outside_interval(self):
        rows = ["2026-12-01 06:54:15.999 " + source(5, 1), source(10, 3), edge(10, 42),
                *flips(), "2026-12-01 06:54:18.000 " + source(20, 5)]
        result = base(rows)
        self.assertEqual([row["surface"] for row in result["source_surfaces"]], ["sid:10"])


if __name__ == "__main__":
    unittest.main()
