"""Offline NMFRAME generation, queue, buffered handoff and head tests."""
from pathlib import Path
import re
import unittest

from metal_frame_trace import Capture, FIELDS, records


def event(kind, **fields):
    return "NMFRAME event=" + kind + " " + " ".join(f"{key}={value}" for key, value in fields.items())


def source(t=10, pid=77, session=100, frame=1, sid=10, seed=3,
           pts=500, scale=60000, origin="vt"):
    return event("source", t=t, pid=pid, session=session, frame=frame, sid=sid, seed=seed,
                 pts=pts, scale=scale, epoch=0, origin=origin)


def direct_flip(*, check_pipe=0, kms_head=3, flip=2, writer=11, include_check=True):
    rows = [
        event("edge", t=20, pid=90, session=5, cb=1, part=0, draw=1,
              src=10, srcseed=3, srcplane=0, dst=42, dstplane=0,
              vkq=1, srcw_cb=0, srcw_part=0, srcw_seed=0,
              srcw_matches=0, srcw_state="unobserved"),
        event("write", t=30, pid=90, session=5, cb=1, part=0, draw=1,
              sid=42, seed=8, plane=0, pub=1, writer=writer,
              vkq=1, submit_seq=2),
        event("gpu_done", t=29, pid=90, session=5, cb=1, part=0, ok=1,
              result=0, pub=1, pending=0, submitted=1, vkq=1, submit_seq=2),
        event("mark", t=31, pid=90, session=5, cb=1, sid=42, writer=writer),
        event("swap", t=40, head=kms_head, pipe=0, head_space="kms",
              flip=flip, sid=42, writer=writer),
        event("latch", t=45, head=kms_head, pipe=0, head_space="kms",
              flip=flip, sid=42, writer=writer),
    ]
    if include_check:
        rows.append(event("writer_check", t=50, sid=42, writer=writer,
                          pipe=check_pipe, head_space="pipe", flip=flip, valid=1))
    return rows


def buffered_multi_draw(*, consumer_seq=102, copy_op="private_gpu_vram_copy",
                        copy_head=0, writer_after_copy=False):
    rows = [source(t=100, pid=2956, session=387051507099, frame=13806,
                   sid=363, seed=760, pts=138660, scale=600)]
    # Three render draws in one WindowServer producer part. The bound seed is
    # 81378; publication increments it to 81379. Every draw must be followed.
    for draw, src, seed in ((2, 53, 4), (27, 363, 760), (31, 28, 20)):
        rows.append(event("edge", t=400 + draw, pid=205, session=69763824647,
                          cb=181296, part=0, draw=draw, src=src, srcseed=seed,
                          srcplane=0, dst=5, dstplane=0, vkq=1,
                          srcw_cb=0, srcw_part=0, srcw_seed=0,
                          srcw_matches=0, srcw_state="unobserved"))
        rows.append(event("write", t=900, pid=205, session=69763824647,
                          cb=181296, part=0, draw=draw, sid=5, seed=81378,
                          plane=0, pub=0, writer=1869, vkq=1, submit_seq=101))
        rows.append(event("write", t=910 + draw, pid=205, session=69763824647,
                          cb=181296, part=0, draw=draw, sid=5, seed=81379,
                          plane=0, pub=1, writer=1869, vkq=1, submit_seq=101))
    rows.append(event("gpu_done", t=890, pid=205, session=69763824647,
                      cb=181296, part=0, ok=1, result=0, pub=0, pending=3,
                      submitted=1, vkq=1, submit_seq=101))
    # The final WindowServer draw bound the pending producer while its CPU seed
    # was still 81378. Same-process accepted queue order makes it consume the
    # producer's eventual 81379 publication.
    rows.extend([
        event("edge", t=920, pid=205, session=69763824647, cb=181297,
              part=0, draw=1, src=5, srcseed=81378, srcplane=0, dst=6,
              dstplane=0, vkq=1, srcw_cb=181296, srcw_part=0,
              srcw_seed=81378, srcw_matches=1, srcw_state="pending_exact"),
        event("mark", t=925, pid=205, session=69763824647, cb=181297,
              sid=6, writer=1870),
        event("write", t=940, pid=205, session=69763824647, cb=181297,
              part=0, draw=1, sid=6, seed=35305, plane=0, pub=0,
              writer=1870, vkq=1, submit_seq=consumer_seq),
        event("write", t=950, pid=205, session=69763824647, cb=181297,
              part=0, draw=1, sid=6, seed=35306, plane=0, pub=1,
              writer=1870, vkq=1, submit_seq=consumer_seq),
        event("gpu_done", t=960, pid=205, session=69763824647,
              cb=181297, part=0, ok=1, result=0, pub=1, pending=0,
              submitted=1, vkq=1, submit_seq=consumer_seq),
        event("copy_begin", t=990, head=copy_head, sid=6, writer=1870,
              flip=488, route="buffered", head_space="kms", op=copy_op),
        event("copy", t=1010, head=copy_head, sid=6, writer=1870, flip=488,
              route="buffered", head_space="kms", op=copy_op,
              copy_begin=990, copy_end=1010),
        event("copy_check", t=1035, head=copy_head, sid=6, writer=1870,
              flip=488, valid=1, route="buffered", head_space="kms",
              op=copy_op, copy_begin=990, copy_end=1010),
        event("swap", t=1040, head=0, pipe=copy_head, head_space="kms",
              flip=488, sid=6, writer=1870),
        event("latch", t=1050, head=0, pipe=copy_head, head_space="kms",
              flip=488, sid=6, writer=1870),
    ])
    if writer_after_copy:
        # A later writer reuses the source IOSurface after its bytes were copied
        # and validated. The private scanout buffer still contains the old PTS.
        rows.extend([
            event("mark", t=1037, pid=205, session=69763824647, cb=181298,
                  sid=6, writer=1888),
            event("write", t=1038, pid=205, session=69763824647, cb=181298,
                  part=0, draw=1, sid=6, seed=35307, plane=0, pub=1,
                  writer=1888, vkq=1, submit_seq=consumer_seq + 1),
            event("gpu_done", t=1038, pid=205, session=69763824647,
                  cb=181298, part=0, ok=1, result=0, pub=1, pending=0,
                  submitted=1, vkq=1, submit_seq=consumer_seq + 1),
        ])
    return rows


def cross_process_published_drawable(*, publish_t=25, done_t=24, bind_t=35):
    rows = [source(t=10, pid=77, session=100, sid=10, seed=3, pts=500)]
    for draw in (1, 2):
        rows.append(event("edge", t=19 + draw, pid=90, session=5, cb=1,
                          part=0, draw=draw, src=10, srcseed=3, srcplane=0,
                          dst=40, dstplane=0, vkq=1, srcw_cb=0, srcw_part=0,
                          srcw_seed=0, srcw_matches=0, srcw_state="unobserved"))
        rows.append(event("write", t=publish_t, pid=90, session=5, cb=1,
                          part=0, draw=draw, sid=40, seed=5, plane=0, pub=1,
                          writer=0, vkq=1, submit_seq=2))
    rows.extend([
        event("gpu_done", t=done_t, pid=90, session=5, cb=1, part=0,
              ok=1, result=0, pub=1, pending=0, submitted=1,
              vkq=1, submit_seq=2),
        # WindowServer consumes an already published shared drawable. This
        # edge has no local pending writer metadata, so only exact SID/seed,
        # successful publication and completion before bind may bridge it.
        event("edge", t=bind_t, pid=205, session=8, cb=2, part=0,
              draw=3, src=40, srcseed=5, srcplane=0, dst=42, dstplane=0,
              vkq=1, srcw_cb=0, srcw_part=0, srcw_seed=0,
              srcw_matches=0, srcw_state="unobserved"),
        event("mark", t=40, pid=205, session=8, cb=2, sid=42, writer=11),
        event("write", t=50, pid=205, session=8, cb=2, part=0,
              draw=3, sid=42, seed=8, plane=0, pub=1, writer=11,
              vkq=1, submit_seq=3),
        event("gpu_done", t=49, pid=205, session=8, cb=2, part=0,
              ok=1, result=0, pub=1, pending=0, submitted=1,
              vkq=1, submit_seq=3),
        event("writer_check", t=70, sid=42, writer=11, pipe=1,
              head_space="pipe", flip=6, valid=1),
        event("swap", t=60, head=3, pipe=1, head_space="kms",
              flip=6, sid=42, writer=11),
        event("latch", t=65, head=3, pipe=1, head_space="kms",
              flip=6, sid=42, writer=11),
    ])
    return rows


def grouped_buffered_multi_draw(*, include_handoff=True, publish_return=980,
                                handoff_seed=35306, handoff_cb=181297):
    rows = buffered_multi_draw()
    mark = next(i for i, line in enumerate(rows)
                if "event=mark " in line and "sid=6 " in line and "writer=1870" in line)
    rows[mark] += " group=1 handoff=1"
    if include_handoff:
        rows.append(event("writer_handoff", t=max(970, publish_return),
                          publish_begin=970, publish_return=publish_return,
                          pid=205, session=69763824647, cb=handoff_cb, part=0,
                          sid=6, seed=handoff_seed, plane=0, writer=1870,
                          request=55, submit_seq=102, members=2, route=1,
                          queue=39321, backing=39322, pub=1, closed=1, successor=0))
    return rows


def private_buffered_scanout(*, producer_pid=90, producer_session=5, producer_cb=1,
                             producer_part=0, consumer_pid=None, consumer_session=None,
                             consumer_cb=None, consumer_part=None, producer_draw=1,
                             consumer_draw=2, src_tex_draw=None, src_tex_cb=None,
                             src_tex_part=None, producer_gen=1, read_gen=1,
                             access="bound", drawkind="render", full=1,
                             include_private_write=True, include_producer_done=True,
                             include_consumer_done=True, include_read_check=False,
                             output_head=0, flip=488):
    consumer_pid = producer_pid if consumer_pid is None else consumer_pid
    consumer_session = producer_session if consumer_session is None else consumer_session
    consumer_cb = producer_cb if consumer_cb is None else consumer_cb
    consumer_part = producer_part if consumer_part is None else consumer_part
    src_tex_draw = producer_draw if src_tex_draw is None else src_tex_draw
    src_tex_cb = producer_cb if src_tex_cb is None else src_tex_cb
    src_tex_part = producer_part if src_tex_part is None else src_tex_part
    producer_done_t = 28 if (producer_cb, producer_part) != (consumer_cb, consumer_part) else 40
    consumer_done_t = 40
    producer_seq = 1 if (producer_cb, producer_part) != (consumer_cb, consumer_part) else 2
    consumer_seq = 2

    rows = [source(t=10, pid=77, session=100, frame=1, sid=10, seed=3,
                   pts=500, scale=60000)]
    rows.append(event("edge", t=20, pid=producer_pid, session=producer_session,
                      cb=producer_cb, part=producer_part, draw=producer_draw,
                      src=10, srcseed=3, srcplane=0, dst=0, dst_tex=90,
                      dst_tex_gen=producer_gen, dstplane=0, access="bound",
                      vkq=1, srcw_cb=0, srcw_part=0, srcw_seed=0,
                      srcw_matches=0, srcw_state="unobserved"))
    if include_private_write:
        rows.append(event("write", t=22, pid=producer_pid, session=producer_session,
                          cb=producer_cb, part=producer_part, draw=producer_draw,
                          sid=0, tex=90, tex_gen=producer_gen, plane=0, seed=0,
                          pub=0, writer=0, phase="encode", drawkind=drawkind,
                          full=full, vkq=1, submit_seq=0, submitted=0))
    rows.append(event("edge", t=30, pid=consumer_pid, session=consumer_session,
                      cb=consumer_cb, part=consumer_part, draw=consumer_draw,
                      src=0, src_tex=90, src_tex_draw=src_tex_draw,
                      src_tex_gen=read_gen, src_tex_cb=src_tex_cb,
                      src_tex_part=src_tex_part, src_tex_writer_draw=producer_draw,
                      srcseed=0, srcplane=0, dst=42, dstplane=0,
                      access=access, vkq=1, srcw_cb=0, srcw_part=0,
                      srcw_seed=0, srcw_matches=0, srcw_state="unobserved"))
    rows.append(event("write", t=41, pid=consumer_pid, session=consumer_session,
                      cb=consumer_cb, part=consumer_part, draw=consumer_draw,
                      sid=42, seed=8, plane=0, pub=1, writer=11,
                      vkq=1, submit_seq=consumer_seq, submitted=1))
    if include_producer_done and (producer_cb, producer_part) != (consumer_cb, consumer_part):
        rows.append(event("gpu_done", t=producer_done_t, pid=producer_pid,
                          session=producer_session, cb=producer_cb,
                          part=producer_part, ok=1, result=0, submitted=1,
                          vkq=1, submit_seq=producer_seq))
    if include_consumer_done:
        rows.append(event("gpu_done", t=consumer_done_t, pid=consumer_pid,
                          session=consumer_session, cb=consumer_cb,
                          part=consumer_part, ok=1, result=0, submitted=1,
                          vkq=1, submit_seq=consumer_seq))
    if include_read_check:
        rows.append(event("tex_read_check", t=consumer_done_t, pid=consumer_pid,
                          session=consumer_session, cb=consumer_cb,
                          part=consumer_part, tex=90, tex_gen=read_gen,
                          valid=1, submit_seq=consumer_seq, vkq=1))
    rows.extend([
        event("mark", t=42, pid=consumer_pid, session=consumer_session,
              cb=consumer_cb, sid=42, writer=11),
        event("copy_begin", t=50, head=output_head, sid=42, writer=11,
              flip=flip, route="buffered", head_space="kms", op="private_gpu_vram_copy", pipe=0),
        event("copy", t=52, head=output_head, sid=42, writer=11,
              flip=flip, route="buffered", head_space="kms", op="private_gpu_vram_copy",
              copy_begin=50, copy_end=52, pipe=0),
        event("copy_check", t=53, head=output_head, sid=42, writer=11,
              flip=flip, valid=1, route="buffered", head_space="kms",
              op="private_gpu_vram_copy", copy_begin=50, copy_end=52, pipe=0),
        event("swap", t=55, head=output_head, pipe=0, head_space="kms",
              flip=flip, sid=42, writer=11),
        event("latch", t=56, head=output_head, pipe=0, head_space="kms",
              flip=flip, sid=42, writer=11),
    ])
    return rows


def report(rows, origin=None):
    return list(Capture(["prefix " + row for row in rows], origin).report())


class FrameTraceTests(unittest.TestCase):
    def test_direct_flip_uses_kms_head_and_pipe_mapping(self):
        rows = report([source()] + direct_flip())
        flip = next(row for row in rows if row.get("flip") == 2)
        self.assertEqual(flip["head"], 3)
        self.assertEqual(flip["pipe"], 0)
        self.assertEqual(flip["status"], "linked")
        self.assertEqual(flip["paths"][0]["source"]["pts"], 500)

    def test_one_pts_generation_can_reach_two_physical_heads(self):
        rows = report([source()] + direct_flip(flip=2, kms_head=0)
                       + direct_flip(flip=3, kms_head=3))
        flips = [row for row in rows if row.get("flip") in (2, 3)]
        self.assertEqual([(row["head"], row["status"]) for row in flips],
                         [(0, "linked"), (3, "linked")])
        self.assertEqual({row["paths"][0]["source"]["frame"] for row in flips}, {1})

    def test_distinct_sources_in_one_final_surface_are_not_collapsed(self):
        rows = [source(), source(t=11, frame=2, sid=11, seed=4, pts=600)]
        rows.extend(direct_flip())
        rows.append(event("edge", t=21, pid=90, session=5, cb=1, part=0,
                          draw=1, src=11, srcseed=4, srcplane=0, dst=42,
                          dstplane=0, vkq=1, srcw_cb=0, srcw_part=0,
                          srcw_seed=0, srcw_matches=0, srcw_state="unobserved"))
        flip = next(row for row in report(rows) if row.get("flip") == 2)
        self.assertEqual(flip["status"], "multiple_sources")
        self.assertEqual({path["source"]["pts"] for path in flip["paths"]}, {500, 600})

    def test_wrong_framebuffer_pipe_cannot_bind_to_kms_head(self):
        rows = report([source()] + direct_flip(check_pipe=1))
        flip = next(row for row in rows if row.get("flip") == 2)
        self.assertEqual(flip["status"], "incomplete")
        self.assertIn("display_pipe_to_kms_head_mismatch_or_unobserved", flip["gaps"])

    def test_no_writer_or_no_accepted_swap_latch_never_links(self):
        for rows in ([source()] + direct_flip(include_check=False),
                     [source()] + direct_flip()[:-2]):
            flip = next(row for row in report(rows) if row.get("flip") == 2)
            self.assertEqual(flip["status"], "incomplete")
            self.assertFalse(flip["paths"])

    def test_probe_source_and_same_pid_publication_are_one_generation(self):
        rows = [
            source(t=20, pid=4213, session=484187339145, frame=0,
                   sid=475, seed=1, pts=0, origin="probe"),
            event("write", t=15, pid=4213, session=488590521555, cb=1,
                  part=0, draw=1, sid=475, seed=1, plane=0, pub=1,
                  writer=0, vkq=1, submit_seq=1),
            event("gpu_done", t=14, pid=4213, session=488590521555, cb=1,
                  part=0, ok=1, result=0, pub=1, pending=0,
                  submitted=1, vkq=1, submit_seq=1),
            event("edge", t=30, pid=4213, session=488590521555, cb=2,
                  part=0, draw=1, src=475, srcseed=1, srcplane=0,
                  dst=40, dstplane=0, vkq=1, srcw_cb=0, srcw_part=0,
                  srcw_seed=0, srcw_matches=0, srcw_state="unobserved"),
            event("write", t=40, pid=4213, session=488590521555, cb=2,
                  part=0, draw=1, sid=40, seed=5, plane=0, pub=1,
                  writer=9, vkq=1, submit_seq=2),
            event("gpu_done", t=39, pid=4213, session=488590521555, cb=2,
                  part=0, ok=1, result=0, pub=1, pending=0,
                  submitted=1, vkq=1, submit_seq=2),
            event("mark", t=41, pid=4213, session=488590521555, cb=2,
                  sid=40, writer=9),
            event("writer_check", t=55, sid=40, writer=9, pipe=0,
                  head_space="pipe", flip=4, valid=1),
            event("swap", t=45, head=1, pipe=0, head_space="kms",
                  flip=4, sid=40, writer=9),
            event("latch", t=50, head=1, pipe=0, head_space="kms",
                  flip=4, sid=40, writer=9),
        ]
        flip = next(row for row in report(rows, "probe") if row.get("flip") == 4)
        self.assertEqual(flip["status"], "linked")
        self.assertEqual(flip["paths"][0]["source"]["pts"], 0)
        self.assertEqual(flip["paths"][0]["source"]["session"], 484187339145)

    def test_published_app_drawable_can_cross_process_into_windowserver(self):
        rows = report(cross_process_published_drawable())
        flip = next(row for row in rows if row.get("flip") == 6)
        self.assertEqual(flip["status"], "linked")
        self.assertEqual(flip["head"], 3)
        self.assertEqual(flip["pipe"], 1)
        self.assertEqual({path["source"]["pts"] for path in flip["paths"]}, {500})
        self.assertGreaterEqual(len(flip["paths"]), 2)

    def test_published_drawable_after_bind_without_pending_identity_is_rejected(self):
        rows = report(cross_process_published_drawable(publish_t=40, done_t=41,
                                                       bind_t=35))
        flip = next(row for row in rows if row.get("flip") == 6)
        self.assertEqual(flip["status"], "incomplete")
        self.assertFalse(flip["paths"])

    def test_private_texture_two_pass_reaches_buffered_flip_with_typed_hops(self):
        flip = next(row for row in report(private_buffered_scanout())
                    if row.get("head") == 0 and row.get("flip") == 488)
        self.assertEqual(flip["status"], "linked")
        self.assertEqual({path["source"]["pts"] for path in flip["paths"]}, {500})
        hop_types = [(hop["src_resource_type"], hop["dst_resource_type"])
                     for hop in flip["paths"][0]["metal"]]
        self.assertEqual(hop_types, [("iosurface", "private_texture"),
                                     ("private_texture", "iosurface")])
        private_read = flip["paths"][0]["metal"][1]
        self.assertEqual((private_read["src_tex"], private_read["src_tex_gen"],
                          private_read["src_tex_draw"], private_read["src_access"]),
                         (90, 1, 1, "bound"))

    def test_private_texture_unknown_read_is_gap_without_poisoning_proven_path(self):
        rows = private_buffered_scanout()
        rows.append(event("edge", t=31, pid=90, session=5, cb=1, part=0,
                          draw=2, src=0, srcseed=0, srcplane=0, dst=42,
                          dstplane=0, access="bound", vkq=1))
        flip = next(row for row in report(rows) if row.get("head") == 0
                    and row.get("flip") == 488)
        self.assertEqual(flip["status"], "partial")
        self.assertEqual({path["source"]["pts"] for path in flip["paths"]}, {500})
        self.assertIn("private_resource_identity_unobserved", flip["gaps"])

    def test_private_texture_identity_is_scoped_to_pid_and_session(self):
        cases = [
            private_buffered_scanout(consumer_pid=91),
            private_buffered_scanout(consumer_session=6),
        ]
        for rows in cases:
            with self.subTest(owner=next(line for line in rows if "src_tex=" in line)):
                flip = next(row for row in report(rows) if row.get("flip") == 488)
                self.assertEqual(flip["status"], "incomplete")
                self.assertFalse(flip["paths"])
                self.assertIn("private_resource_cross_process_dependency", flip["gaps"])

    def test_private_texture_requires_explicit_unique_write_and_successful_submit(self):
        base = private_buffered_scanout()
        duplicate_same_draw = list(base)
        write = next(line for line in duplicate_same_draw
                     if "event=write " in line and "tex=90" in line)
        duplicate_same_draw.append(write.replace(" full=1", " full=0"))
        duplicate_generation = list(base)
        duplicate_generation.append(write.replace("draw=1", "draw=0"))
        failed_done = [line.replace("ok=1 result=0 submitted=1 vkq=1 submit_seq=2",
                                   "ok=0 result=1 submitted=1 vkq=1 submit_seq=2")
                       if "event=gpu_done " in line and "cb=1" in line else line
                       for line in base]
        missing_done = [line for line in base if "event=gpu_done " not in line]
        cases = [
            (private_buffered_scanout(include_private_write=False),
             "private_resource_writer_unobserved"),
            (private_buffered_scanout(src_tex_draw=0),
             "private_resource_writer_draw_unobserved"),
            (private_buffered_scanout(read_gen=2),
             "private_resource_generation_mismatch"),
            (duplicate_same_draw, "private_resource_writer_ambiguous"),
            (duplicate_generation, "private_resource_writer_ambiguous"),
            (failed_done, "failed_gpu_completion"),
            (missing_done, "missing_or_conflicting_gpu_completion"),
        ]
        for rows, expected_gap in cases:
            with self.subTest(expected_gap=expected_gap):
                flip = next(row for row in report(rows) if row.get("flip") == 488)
                self.assertEqual(flip["status"], "incomplete")
                self.assertFalse(flip["paths"])
                self.assertIn(expected_gap, flip["gaps"])

    def test_private_texture_invalidation_blocks_later_consumer(self):
        rows = private_buffered_scanout()
        rows.append(event("tex_invalidate", t=25, pid=90, session=5,
                          cb=1, part=0, draw=1, tex=90, tex_gen=1,
                          **{"global": 1, "reason": "unknown_write"}))
        flip = next(row for row in report(rows) if row.get("flip") == 488)
        self.assertEqual(flip["status"], "incomplete")
        self.assertFalse(flip["paths"])
        self.assertIn("private_resource_invalidated", flip["gaps"])

        rows = private_buffered_scanout()
        rows.append(event("tex_invalidate", t=60, pid=90, session=5,
                          cb=1, part=0, draw=3, tex=90, tex_gen=2,
                          **{"global": 1, "reason": "later_reuse"}))
        flip = next(row for row in report(rows) if row.get("flip") == 488)
        self.assertEqual(flip["status"], "linked")
        self.assertEqual({path["source"]["pts"] for path in flip["paths"]}, {500})

    def test_private_texture_cross_cb_requires_exact_completion_readback(self):
        incomplete = private_buffered_scanout(
            consumer_cb=2, src_tex_draw=0, include_read_check=False,
            drawkind="blit_copy", full=1)
        rejected = next(row for row in report(incomplete) if row.get("flip") == 488)
        self.assertEqual(rejected["status"], "incomplete")
        self.assertFalse(rejected["paths"])
        self.assertIn("private_resource_cross_cb_consumer_check_unproven", rejected["gaps"])

        complete = private_buffered_scanout(
            consumer_cb=2, src_tex_draw=0, include_read_check=True,
            drawkind="blit_copy", full=1)
        accepted = next(row for row in report(complete) if row.get("flip") == 488)
        self.assertEqual(accepted["status"], "linked")
        self.assertEqual({path["source"]["pts"] for path in accepted["paths"]}, {500})

    def test_private_buffered_copy_evidence_is_per_display_head(self):
        rows = private_buffered_scanout()
        rows.extend([
            event("copy_begin", t=50, head=1, sid=42, writer=11, flip=489,
                  route="buffered", head_space="kms", op="private_gpu_vram_copy", pipe=1),
            event("copy", t=52, head=1, sid=42, writer=11, flip=489,
                  route="buffered", head_space="kms", op="private_gpu_vram_copy",
                  copy_begin=50, copy_end=52, pipe=1),
            event("swap", t=55, head=1, pipe=1, head_space="kms",
                  flip=489, sid=42, writer=11),
            event("latch", t=56, head=1, pipe=1, head_space="kms",
                  flip=489, sid=42, writer=11),
        ])
        rows_by_head = {(row.get("head"), row.get("flip")): row for row in report(rows)}
        self.assertEqual(rows_by_head[(0, 488)]["status"], "linked")
        self.assertEqual(rows_by_head[(1, 489)]["status"], "incomplete")
        self.assertFalse(rows_by_head[(1, 489)]["paths"])
        rows.append(event("copy_check", t=53, head=1, sid=42, writer=11,
                          flip=489, valid=1, route="buffered", head_space="kms",
                          op="private_gpu_vram_copy", copy_begin=50, copy_end=52, pipe=1))
        per_head = {r["head"]: r for r in report(rows) if r.get("flip") in (488, 489)}
        for head in (0, 1):
            self.assertEqual(per_head[head]["status"], "linked")
            self.assertEqual(per_head[head]["paths"][0]["source"]["pts"], 500)

    def test_negative_pts_is_valid_but_zero_timescale_is_not(self):
        negative = next(row for row in report([source(pts=-500)] + direct_flip())
                        if row.get("flip") == 2)
        self.assertEqual(negative["status"], "linked")
        self.assertEqual(negative["paths"][0]["source"]["pts"], -500)
        invalid = next(row for row in report([source(scale=0)] + direct_flip())
                       if row.get("flip") == 2)
        self.assertEqual(invalid["status"], "incomplete")
        self.assertFalse(invalid["paths"])

    def test_buffered_multidraw_pending_generation_and_delayed_publication(self):
        rows = report(buffered_multi_draw())
        flip = next(row for row in rows if row.get("flip") == 488)
        self.assertIn(flip["status"], ("partial", "linked"))
        self.assertEqual([flip[stage][0]["t"] for stage in
                          ("copy_begin", "buffered_copy", "copy_check", "swap", "latch")],
                         [990, 1010, 1035, 1040, 1050])
        self.assertIn((138660, 600), {(p["source"]["pts"], p["source"]["scale"])
                                      for p in flip["paths"]})
        self.assertTrue(any(any(hop["sid"] == 5 for hop in p["metal"])
                            for p in flip["paths"]))

    def test_group_writer_handoff_links_buffered_copy_to_final_surface_output(self):
        copies = [row for row in report(grouped_buffered_multi_draw())
                  if row.get("copy_route") == "buffered"]
        self.assertEqual(len(copies), 1)
        self.assertEqual(copies[0]["status"], "partial")
        self.assertEqual(copies[0]["paths"][0]["source"]["pts"], 138660)
        self.assertEqual(copies[0]["paths"][0]["source"]["sid"], 363)

    def test_group_writer_handoff_rejects_missing_late_or_mismatched_proof(self):
        cases = [
            (grouped_buffered_multi_draw(include_handoff=False),
             "missing_or_conflicting_writer_handoff"),
            (grouped_buffered_multi_draw(publish_return=995),
             "writer_handoff_after_source_selection"),
            (grouped_buffered_multi_draw(handoff_seed=35307),
             "writer_handoff_output_lineage_mismatch"),
            (grouped_buffered_multi_draw(handoff_cb=181296),
             "writer_handoff_mark_identity_mismatch"),
        ]
        for rows, expected_gap in cases:
            with self.subTest(expected_gap=expected_gap):
                paired = next(row for row in report(rows)
                              if row.get("copy_route") == "buffered")
                self.assertFalse(paired["paths"])
                self.assertIn(expected_gap, paired["gaps"])

    def test_buffered_copy_keeps_old_pts_after_surface_reuse(self):
        rows = report(buffered_multi_draw(writer_after_copy=True))
        flip = next(row for row in rows if row.get("flip") == 488)
        pts = {(p["source"]["pts"], p["source"]["frame"]) for p in flip["paths"]}
        self.assertIn((138660, 13806), pts)
        self.assertNotIn((999999, 99999), pts)

    def test_buffered_copy_rejects_wrong_sequence_partial_gpu_and_bad_check(self):
        cases = [
            buffered_multi_draw(consumer_seq=100),
            [line.replace("valid=1", "valid=0") if "event=copy_check " in line
             else line for line in buffered_multi_draw()],
            [line.replace("ok=1 result=0 pub=1 pending=0 submitted=1 vkq=1 submit_seq=102",
                          "ok=0 result=1 pub=0 pending=2 submitted=1 vkq=1 submit_seq=102")
             if "event=gpu_done " in line and "cb=181297" in line else line
             for line in buffered_multi_draw()],
            [line.replace("srcw_state=pending_exact", "srcw_state=seed_changed")
             if "event=edge " in line and "cb=181297" in line else line
             for line in buffered_multi_draw()],
            [line.replace("srcw_state=pending_exact", "srcw_state=pending_ambiguous")
             if "event=edge " in line and "cb=181297" in line else line
             for line in buffered_multi_draw()],
            [line for line in buffered_multi_draw()
             if not ("event=write " in line and "cb=181296" in line and "pub=1" in line)],
            [line.replace("pub=1", "pub=0") if "event=write " in line and "cb=181297" in line
             else line for line in buffered_multi_draw()],
        ]
        for rows in cases:
            with self.subTest(case=rows[0]):
                flip = next(row for row in report(rows) if row.get("flip") == 488)
                self.assertFalse(flip["paths"])

    def test_buffered_requires_all_three_timing_records(self):
        rows = [line for line in buffered_multi_draw() if "event=copy_begin " not in line]
        flip = next(row for row in report(rows) if row.get("flip") == 488)
        self.assertEqual(flip["status"], "incomplete")
        self.assertIn("missing_or_conflicting_buffered_copy_begin_end_check", flip["gaps"])

    def test_pending_cross_pid_and_intervening_surface_rewrite_are_rejected(self):
        cross_pid = [line.replace("pid=205 session=69763824647 cb=181296",
                                  "pid=206 session=69763824647 cb=181296")
                     if "event=write " in line and "cb=181296" in line else line
                     for line in buffered_multi_draw()]
        rewrite = buffered_multi_draw(consumer_seq=103)
        rewrite.append(event("write", t=930, pid=205, session=69763824647,
                             cb=181298, part=0, draw=1, sid=5, seed=900,
                             plane=0, pub=1, writer=1900, vkq=1, submit_seq=102))
        for rows in (cross_pid, rewrite):
            flip = next(row for row in report(rows) if row.get("flip") == 488)
            self.assertFalse(flip["paths"])

    def test_active_aperture_copy_is_not_a_kms_flip(self):
        rows = [source()] + direct_flip()[:4] + [
            event("copy", t=60, queued=40, ready=42, source_ready=43, begin=45,
                  sid=42, writer=11, writer0=11, writer_ready=11, pipe=1,
                  kmshead=3, op=7001, dst="active_aperture", phase="complete",
                  src="iosurface", route="active_aperture", head_space="pipe",
                  identity="writer")]
        output = report(rows)
        copies = [row for row in output if row.get("status") == "copy_without_flip"]
        self.assertEqual(len(copies), 1)
        self.assertEqual(copies[0]["source_status"], "linked")
        self.assertEqual((copies[0]["pipe"], copies[0]["kms_head"]), (1, 3))
        self.assertNotIn("head", copies[0])
        self.assertNotIn("flip", copies[0])

    def test_buffered_copy_op_is_string_and_active_copy_op_is_numeric(self):
        buffered = [kind for kind, data in records(
            [event("copy", t=10, head=0, sid=2, writer=3, flip=4,
                   route="buffered", head_space="kms", op="private_cpu_mapped_copy")])]
        active = [kind for kind, data in records(
            [event("copy", t=10, sid=2, writer=3, pipe=0, kmshead=1, op=4,
                   dst="active_aperture", phase="complete", src="resource", head_space="pipe")])]
        self.assertEqual(buffered, ["copy"])
        self.assertEqual(active, ["copy"])

    def test_source_frame_identity_and_reuse_are_not_collapsed(self):
        rows = [source(t=10, frame=1), source(t=11, frame=2)] + direct_flip()
        flip = next(row for row in report(rows) if row.get("flip") == 2)
        self.assertEqual(flip["status"], "incomplete")
        self.assertFalse(flip["paths"])

    def test_production_log_formats_supply_required_fields(self):
        root = Path(__file__).resolve().parents[1]
        files = ["plugin/NVMTLObjects.m", "kexts/NVRM/accel/nvrm-accel.cpp",
                 "plugin/nvmtl_frame_private_completion.h",
                 "kexts/NVRMFB/fb/nvrm-fb.cpp", "vendor/nvenc/vt/nvencvt_dec.c",
                 "tools/video/metal_frame_probe.m"]
        covered = set()
        for name in files:
            for kind, tail in re.findall(r'"NMFRAME event=(\w+|%s) ([^"]+)"', (root / name).read_text()):
                kinds = ("swap", "latch") if kind == "%s" else (kind,)
                provided = set(re.findall(r"\b(\w+)=", tail))
                for item in kinds:
                    if item in FIELDS:
                        self.assertFalse(set(FIELDS[item].split()) - provided, (name, item, tail))
                        covered.add(item)
        self.assertTrue(set(FIELDS) - {"copy_begin", "copy_check"} <= covered)

    def test_truncated_recognized_event_fails(self):
        with self.assertRaisesRegex(ValueError, "line 1"):
            list(records(["NMFRAME event=copy t=12 sid=1"]))


if __name__ == "__main__":
    unittest.main()
