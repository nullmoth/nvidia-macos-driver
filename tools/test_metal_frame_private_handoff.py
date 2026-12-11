"""Cross-CB private-texture handoff fixtures for the existing strict resolver."""
import unittest

from metal_frame_private_handoff import private_cross_cb_writer
from metal_frame_trace import Capture


PID = 420
SESSION = 9
PRODUCER_CB = 101
CONSUMER_CB = 202
TEXTURE = 900
GENERATION = 1
PRODUCER_DRAW = 11
PRODUCER_SEQ = 501
CONSUMER_SEQ = 502


def event(kind, **fields):
    payload = " ".join(f"{key}={value}" for key, value in fields.items())
    return f"2026-12-01 06:30:00.000 Test[{PID}:1] (fixture) NMFRAME event={kind} {payload}"


def fixture(*, write_t=150, producer_done_t=200, read_t=300,
            consumer_done_t=400, producer_result=0, consumer_result=0,
            check_t=None, check_gen=GENERATION, check_valid=1,
            check_seq=CONSUMER_SEQ, drawkind="blit_copy", full=1):
    if check_t is None:
        check_t = consumer_done_t
    rows = [
        event("write", t=write_t, pid=PID, session=SESSION, cb=PRODUCER_CB,
              part=0, draw=PRODUCER_DRAW, drawkind=drawkind, sid=0, plane=0,
              seed=0, pub=0, writer=0, vkq=1, submit_seq=0, submitted=0,
              tex=TEXTURE, tex_gen=GENERATION, phase="encode", stage="encoded",
              full=full, role="blit_destination"),
        event("gpu_done", t=producer_done_t, pid=PID, session=SESSION,
              cb=PRODUCER_CB, part=0, ok=int(producer_result == 0),
              result=producer_result, pub=1, pending=0, submitted=1, vkq=1,
              submit_seq=PRODUCER_SEQ),
        event("edge", t=read_t, pid=PID, session=SESSION, cb=CONSUMER_CB,
              part=0, draw=4, src=0, srcseed=0, srcplane=0, dst=0,
              dstplane=0, vkq=1, srcw_cb=0, srcw_part=0, srcw_seed=0,
              srcw_matches=0, srcw_state="unobserved", src_tex=TEXTURE,
              src_tex_draw=0, src_tex_gen=GENERATION,
              src_tex_cb=PRODUCER_CB, src_tex_part=0,
              src_tex_writer_draw=PRODUCER_DRAW, dst_tex=901,
              dst_tex_gen=1, access="bound", srcrole="blit_source",
              dstrole="blit_destination", drawkind="blit_copy"),
        event("gpu_done", t=consumer_done_t, pid=PID, session=SESSION,
              cb=CONSUMER_CB, part=0, ok=int(consumer_result == 0),
              result=consumer_result, pub=1, pending=0, submitted=1, vkq=1,
              submit_seq=CONSUMER_SEQ),
        event("tex_read_check", t=check_t, pid=PID, session=SESSION,
              cb=CONSUMER_CB, part=0, tex=TEXTURE, tex_gen=check_gen,
              valid=check_valid, submit_seq=check_seq, vkq=1),
    ]
    return rows


def parsed_case(rows):
    capture = Capture(rows)
    reads = [read for group in capture.inputs.values()
             for read, _order in group if read["cb"] == CONSUMER_CB]
    if len(reads) != 1:
        raise AssertionError(f"expected one read edge, got {len(reads)}")
    read = reads[0]
    completion = capture.completed[(PID, SESSION, CONSUMER_CB, 0)]
    if len(completion) != 1:
        raise AssertionError(f"expected one consumer completion, got {len(completion)}")
    return capture, read, completion[0]


class PrivateCrossCBHandoffTests(unittest.TestCase):
    def resolve(self, rows):
        capture, read, completion = parsed_case(rows)
        return private_cross_cb_writer(capture, read, completion)

    def test_accepts_completed_full_blit_and_exact_fence_read_check(self):
        capture, read, completion = parsed_case(fixture())
        self.assertEqual(read["src_tex_draw"], 0)
        self.assertEqual(read["src_tex_writer_draw"], PRODUCER_DRAW)
        writer, gap = private_cross_cb_writer(capture, read, completion)
        self.assertEqual(gap, "")
        self.assertIsNotNone(writer)
        self.assertEqual(writer["drawkind"], "blit_copy")
        self.assertEqual(writer["full"], 1)

    def test_requires_producer_fence_strictly_before_read(self):
        for producer_done_t in (300, 301):
            with self.subTest(producer_done_t=producer_done_t):
                writer, gap = self.resolve(fixture(producer_done_t=producer_done_t))
                self.assertIsNone(writer)
                self.assertEqual(gap, "private_resource_cross_cb_completion_unproven")

    def test_rejects_a_write_generation_change_before_consumer_fence(self):
        rows = fixture()
        rows.insert(-2, event(
            "write", t=350, pid=PID, session=SESSION, cb=303, part=0,
            draw=1, drawkind="blit_copy", sid=0, plane=0, seed=0, pub=0,
            writer=0, vkq=1, submit_seq=0, submitted=0, tex=TEXTURE,
            tex_gen=2, phase="encode", stage="encoded", full=1,
            role="blit_destination"))
        writer, gap = self.resolve(rows)
        self.assertIsNone(writer)
        self.assertEqual(gap, "private_resource_cross_cb_generation_changed")

    def test_rejects_unknown_mutation_before_consumer_fence(self):
        rows = fixture()
        rows.insert(-2, event(
            "tex_invalidate", t=350, pid=PID, session=SESSION, cb=303,
            part=0, draw=1, tex=TEXTURE, tex_gen=2,
            **{"global": 0, "reason": "unsupported_mutation"}))
        writer, gap = self.resolve(rows)
        self.assertIsNone(writer)
        self.assertEqual(gap, "private_resource_cross_cb_generation_changed")

    def test_other_destination_edge_without_write_record(self):
        rows = fixture()
        rows.insert(1, event("edge", t=240, pid=PID, session=SESSION, cb=303,
                             part=0, draw=1, src=7, srcseed=3, srcplane=0,
                             dst=0, dstplane=0, dst_tex=TEXTURE, dst_tex_gen=2))
        writer, gap = self.resolve(rows)
        self.assertIsNone(writer)
        self.assertEqual(gap, "private_resource_cross_cb_generation_changed")

    def test_requires_matching_read_check_at_consumer_fence(self):
        cases = (
            {"check_t": 399},
            {"check_gen": 2},
            {"check_valid": 0},
            {"check_seq": CONSUMER_SEQ + 1},
        )
        for changes in cases:
            with self.subTest(changes=changes):
                writer, gap = self.resolve(fixture(**changes))
                self.assertIsNone(writer)
                self.assertEqual(gap, "private_resource_cross_cb_consumer_check_unproven")

    def test_rejects_failed_producer_or_consumer_fence(self):
        for changes in ({"producer_result": -2}, {"consumer_result": -2}):
            with self.subTest(changes=changes):
                writer, gap = self.resolve(fixture(**changes))
                self.assertIsNone(writer)
                self.assertEqual(gap, "private_resource_cross_cb_completion_unproven")

    def test_rejects_partial_or_non_blit_producer(self):
        for changes in ({"full": 0}, {"drawkind": "direct"}):
            with self.subTest(changes=changes):
                writer, gap = self.resolve(fixture(**changes))
                self.assertIsNone(writer)
                self.assertEqual(gap, "private_resource_cross_cb_full_write_unproven")

    def test_rejects_ambiguous_generation_writers(self):
        rows = fixture()
        rows.insert(1, event(
            "write", t=160, pid=PID, session=SESSION, cb=104, part=0,
            draw=12, drawkind="blit_copy", sid=0, plane=0, seed=0, pub=0,
            writer=0, vkq=1, submit_seq=0, submitted=0, tex=TEXTURE,
            tex_gen=GENERATION, phase="encode", stage="encoded", full=1,
            role="blit_destination"))
        writer, gap = self.resolve(rows)
        self.assertIsNone(writer)
        self.assertEqual(gap, "private_resource_cross_cb_writer_ambiguous")

    def test_rejects_a_non_cross_cb_reference(self):
        rows = fixture()
        rows[2] = rows[2].replace(
            f"src_tex_cb={PRODUCER_CB}", f"src_tex_cb={CONSUMER_CB}")
        writer, gap = self.resolve(rows)
        self.assertIsNone(writer)
        self.assertEqual(gap, "private_resource_cross_cb_identity_unproven")


if __name__ == "__main__":
    unittest.main(verbosity=2)
