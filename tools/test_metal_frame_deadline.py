#!/usr/bin/env python3
"""Unit tests for the offline per-head refresh attribution report."""
import json
from pathlib import Path
import sys
import tempfile
import unittest

from metal_frame_deadline import (analyze_capture, read_records, read_witnesses,
                                  _p010_fence_summary, _writer_gpu_completion)


class DeadlineReportTests(unittest.TestCase):
    def test_missing_handoff_or_gpu_success_fields_fail_closed(self):
        begin = {"sid": 7, "writer": 10, "t": 100}
        completions = {(55, 8, 0): [{"session": 55, "cb": 8, "part": 0,
                                     "submit_seq": 99, "ok": 1, "result": 0, "t": 90}]}
        handoff_without_successor = {(7, 10): [{
            "session": 55, "cb": 8, "part": 0, "submit_seq": 99,
            "pub": 1, "closed": 1, "t": 95}]}
        _, status = _writer_gpu_completion(begin, handoff_without_successor, completions)
        self.assertEqual(status, "handoff_identity_incomplete")

        handoff = {(7, 10): [{
            "session": 55, "cb": 8, "part": 0, "submit_seq": 99,
            "pub": 1, "closed": 1, "successor": 0, "t": 95}]}
        missing_gpu_ok = {(55, 8, 0): [{
            "session": 55, "cb": 8, "part": 0, "submit_seq": 99, "result": 0, "t": 90}]}
        _, status = _writer_gpu_completion(begin, handoff, missing_gpu_ok)
        self.assertEqual(status, "gpu_done_identity_incomplete")

    def test_refresh_overrun_writer_join_and_missing_fence(self):
        with tempfile.TemporaryDirectory() as directory:
            capture = Path(directory)
            raw = capture / "capture"
            raw.mkdir()
            phase = {
                "timebase": {"numer": 1, "denom": 1},
                "phases": [{
                    "phase": "1", "gate": ["2026-12-02 14:11:59.000000", "2026-12-02 14:12:01.000000"],
                    "flips_with_verified_vt_pts_by_head": [2, 0],
                    "distinct_verified_pts_frames_by_head": [2, 0],
                }],
            }
            (raw / "dual-head-verified-reachability.json").write_text(json.dumps(phase))
            lines = []

            def record(seconds, kind, **fields):
                wall = f"2026-12-02 14:12:00.{int(seconds * 1000):06d}"
                body = " ".join(f"{key}={value}" for key, value in fields.items())
                lines.append(f"{wall} NMFRAME event={kind} t={int(seconds * 1_000_000_000)} {body}\n")

            for flip, sid, writer, base in ((1, 7, 10, 1), (2, 8, 20, 2)):
                record(base - 0.001, "writer_handoff", pid=205, proc="WindowServer", session=55,
                       cb=flip, part=0, sid=sid, writer=writer, pub=1, closed=1,
                       successor=0, submit_seq=flip)
                record(base - 0.002, "gpu_done", pid=205, proc="WindowServer", session=55,
                       cb=flip, part=0, ok=1, result=0, vkq=1, submit_seq=flip)
                record(base, "copy_begin", head=0, head_space="kms", flip=flip, sid=sid,
                       writer=writer, pipe=0)
                record(base + 0.0011, "copy_check", head=0, head_space="kms", flip=flip,
                       sid=sid, writer=writer, valid=1, copy_begin=int(base * 1e9),
                       copy_end=int((base + 0.001) * 1e9), pipe=0)
                record(base + 0.004, "swap", head=0, head_space="kms", flip=flip, sid=sid,
                       writer=writer, pipe=0)
                latch_delay = 0.016 if flip == 1 else 0.036
                record(base + 0.004 + latch_delay, "latch", head=0, head_space="kms", flip=flip,
                       sid=sid, writer=writer, pipe=0)
            record(1.005, "p010_upload", pid=205, proc="WindowServer", sid=70, seed=12, route="pool_cold")
            record(1.006, "p010_fence", pid=205, proc="WindowServer", sid=70, seed=12,
                   wait_ns=5000, calls=1, result="success")
            # A duplicate log-stream copy has the same event identity and must not inflate counts.
            lines.append(lines[0].replace("14:12:00.000000", "14:12:00.000100"))
            (raw / "frames.log").write_text("".join(lines))

            report = analyze_capture(capture, {(None, 0): 60.0})
            head = report["phases"][0]["heads"][0]
            self.assertEqual(head["valid_copy_check_count"], 2)
            self.assertEqual(head["observed_swap_to_latch"]["count"], 2)
            self.assertEqual(head["estimated_over_panel_period_flip_count"], 1)
            self.assertEqual(head["writer_gpu_done_status_counts"], {"matched": 2})
            self.assertEqual(head["phase_pts_aggregate"]["verified_source_pts_flips"], 2)
            self.assertEqual(report["p010_fence_event_count"], 1)
            self.assertEqual(report["p010_fence_result_counts"], {"success": 1})
            self.assertEqual(report["p010_fence_wait_timed_event_count"], 1)
            self.assertEqual(report["p010_fence_wait_ms"]["median_ms"], 0.005)
            self.assertIn("no per-flip attribution", head["phase_pts_aggregate"]["scope"])

    def test_deferred_p010_fence_is_not_counted_as_a_wait(self):
        with tempfile.TemporaryDirectory() as directory:
            frames = Path(directory) / "frames.log"
            frames.write_text(
                "2026-12-02 18:00:00.001000 NMFRAME event=p010_fence t=1000000 "
                "pid=205 sid=70 seed=12 plane=pair wait_ns=0 calls=0 result=deferred "
                "route=pool_async vk_result=0 rc=0\n"
                "2026-12-02 18:00:00.003000 NMFRAME event=p010_fence t=3000000 "
                "pid=205 sid=70 seed=12 plane=pair wait_ns=2089679 calls=1 result=success "
                "route=pool_async vk_result=0 rc=0\n")

            events = read_records(frames)["p010_fence"]
            self.assertEqual([event["result"] for event in events], ["deferred", "success"])
            summary = _p010_fence_summary(events)
            self.assertEqual(summary["p010_fence_event_count"], 2)
            self.assertEqual(summary["p010_fence_result_counts"], {"deferred": 1, "success": 1})
            self.assertEqual(summary["p010_fence_wait_timed_event_count"], 1)
            self.assertEqual(summary["p010_fence_wait_ms"]["median_ms"], 2.089679)

    def test_writer_zero_and_unpaired_flip_are_reported(self):
        with tempfile.TemporaryDirectory() as directory:
            capture = Path(directory)
            raw = capture / "capture"
            raw.mkdir()
            phase = {"timebase": {"numer": 1, "denom": 1},
                     "phases": [{"phase": "1", "gate": ["2026-12-02 14:11:59.000000",
                                                                    "2026-12-02 14:12:01.000000"],
                                  "flips_with_verified_vt_pts_by_head": [0, 0],
                                  "distinct_verified_pts_frames_by_head": [0, 0]}]}
            (raw / "dual-head-verified-reachability.json").write_text(json.dumps(phase))
            events = [
                "2026-12-02 14:12:00.000000 NMFRAME event=copy_begin t=1000000000 head=0 head_space=kms flip=1 sid=7 writer=0 pipe=0\n",
                "2026-12-02 14:12:00.001000 NMFRAME event=copy_check t=1001000000 head=0 head_space=kms flip=1 sid=7 writer=0 valid=0 copy_end=1000500000 pipe=0\n",
                "2026-12-02 14:12:00.002000 NMFRAME event=swap t=1002000000 head=0 head_space=kms flip=1 sid=7 writer=0 pipe=0\n",
                "2026-12-02 14:12:00.018000 NMFRAME event=latch t=1018000000 head=0 head_space=kms flip=1 sid=7 writer=0 pipe=0\n",
                "2026-12-02 14:12:00.019000 NMFRAME event=swap t=1019000000 head=0 head_space=kms flip=2 sid=9 writer=4 pipe=0\n",
            ]
            (raw / "frames.log").write_text("".join(events))
            report = analyze_capture(capture, {(None, 0): 60.0})
            head = report["phases"][0]["heads"][0]
            self.assertEqual(head["paired_physical_flip_count"], 1)
            self.assertEqual(head["incomplete_or_conflicting_copy_evidence_count"], 1)
            self.assertEqual(head["writer_zero_copy_begin_event_count"], 1)
            self.assertEqual(head["estimated_over_panel_period_flip_count"], 0)
            self.assertEqual(report["p010_fence_event_count"], 0)

    def test_exact_witness_pts_joins_each_head_and_keeps_unknown_rows_unknown(self):
        with tempfile.TemporaryDirectory() as directory:
            capture = Path(directory)
            raw = capture / "capture"
            raw.mkdir()
            reachability = {
                "timebase": {"numer": 1, "denom": 1},
                "phases": [{"phase": "1", "gate": ["2026-12-02 14:12:00.000000",
                                                             "2026-12-02 14:12:05.000000"],
                             "flips_with_verified_vt_pts_by_head": [0, 0],
                             "distinct_verified_pts_frames_by_head": [0, 0]}],
            }
            (raw / "dual-head-verified-reachability.json").write_text(json.dumps(reachability))
            events = []
            exact_witnesses = []
            source = {"pid": 77, "session": 88, "frame": 120, "pts": 6374000,
                      "scale": 240000, "epoch": 1, "sid": 270, "seed": 127}

            def emit(seconds, kind, **fields):
                ticks = int(seconds * 1_000_000_000)
                microseconds = int(seconds * 1_000_000) % 1_000_000
                wall = f"2026-12-02 14:12:00.{microseconds:06d}"
                body = " ".join(f"{key}={value}" for key, value in fields.items())
                events.append(f"{wall} NMFRAME event={kind} t={ticks} {body}\n")
                return {"t": ticks, **fields}

            for head, flip, sid, writer, pipe in ((0, 10, 7, 100, 0), (1, 11, 8, 101, 1),
                                                  (0, 12, 9, 102, 0)):
                cb = flip + 100
                emit(0.970 + flip * 0.01, "writer_handoff", pid=205, proc="WindowServer",
                     session=55, cb=cb, part=0, sid=sid, writer=writer,
                     pub=1, closed=1, successor=0, submit_seq=flip)
                emit(0.969 + flip * 0.01, "gpu_done", pid=205, proc="WindowServer",
                     session=55, cb=cb, part=0, ok=1, result=0, submit_seq=flip)
                begin = emit(1.000 + flip * 0.01, "copy_begin", head=head,
                             head_space="kms", flip=flip, sid=sid, writer=writer, pipe=pipe)
                check = emit(1.001 + flip * 0.01, "copy_check", head=head,
                             head_space="kms", flip=flip, sid=sid, writer=writer,
                             pipe=pipe, valid=1, copy_begin=begin["t"],
                             copy_end=begin["t"] + 500_000)
                swap = emit(1.004 + flip * 0.01, "swap", head=head,
                            head_space="kms", flip=flip, sid=sid, writer=writer, pipe=pipe)
                latch_seconds = 1.040 + flip * 0.01 if flip != 12 else 1.020 + flip * 0.01
                latch = emit(latch_seconds, "latch", head=head, head_space="kms",
                             flip=flip, sid=sid, writer=writer, pipe=pipe)
                if flip == 12:
                    continue
                checked = {"pts_source_unique": True, "pending_read_matches_upstream_writer": True,
                           "both_gpu_completions_successful": True, "copy_check_valid": True,
                           "swap_latch_identity_equal": True, "latch_after_swap": True}
                exact_witnesses.append({
                    "head": head, "flip": flip, "pts_frame": source,
                    "reached_source_count_for_flip": 1,
                    "copy": {"begin": begin, "check": check},
                    "physical_flip": {"swap": swap, "latch": latch},
                    "checks": checked,
                })
            (raw / "frames.log").write_text("".join(events))
            (capture / "witness-checked.json").write_text(json.dumps({
                "phases": [{"phase": "1", "sampled_witnesses": exact_witnesses}]}))
            self.assertEqual(len(read_witnesses([capture / "witness-checked.json"])), 2)

            report = analyze_capture(raw / "frames.log", {(None, 0): 60.0, (None, 1): 60.0}, 1.0)
            heads = {row["head"]: row for row in report["phases"][0]["heads"]}
            self.assertEqual(len(heads[0]["exact_witness_rows"]), 1)
            left = heads[0]["exact_witness_rows"][0]["pts_attribution"]
            right = heads[1]["exact_witness_rows"][0]["pts_attribution"]
            self.assertEqual(left["status"], "single_source_verified")
            self.assertEqual(right["status"], "single_source_verified")
            self.assertEqual(left["verified_source_frames"], right["verified_source_frames"])
            self.assertEqual(heads[0]["source_attribution_counts"], {
                "single_source_verified": 1, "unknown": 1})
            self.assertEqual(heads[0]["exact_witness_rows"][0]["writer_gpu_done_to_copy_begin_ms"], 31.0)

    def test_raw_log_only_dynamic_head_matches_hardware_vblank_count(self):
        with tempfile.TemporaryDirectory() as directory:
            frames = Path(directory) / "frames.log"

            def record(seconds, kind, **fields):
                ticks = int(seconds * 1_000_000_000)
                fraction = int(seconds * 1_000_000) % 1_000_000
                wall = f"2026-12-02 14:12:00.{fraction:06d}"
                body = " ".join(f"{key}={value}" for key, value in fields.items())
                return f"{wall} NMFRAME event={kind} t={ticks} {body}\n"

            rows = []
            rows += [record(tick, "physical_vblank", head=2, gpu=4, epoch=77,
                            count=count, source="hw", observation="interrupt_callback")
                     for tick, count in ((0.970, 100), (0.987, 101), (1.004, 102),
                                         (1.0207, 103), (1.0373, 104))]
            rows.extend([
                record(0.989, "writer_handoff", pid=205, proc="WindowServer", session=55,
                       cb=9, part=0, sid=7, writer=10, pub=1, closed=1,
                       successor=0, submit_seq=99),
                record(0.988, "gpu_done", pid=205, proc="WindowServer", session=55,
                       cb=9, part=0, ok=1, result=0, submit_seq=99),
                record(0.990, "copy_begin", head=2, head_space="kms", flip=1,
                       sid=7, writer=10, pipe=2),
                record(0.992, "copy_check", head=2, head_space="kms", flip=1,
                       sid=7, writer=10, pipe=2, valid=1, copy_begin=990_000_000,
                       copy_end=991_000_000),
                record(1.000, "swap", head=2, head_space="kms", flip=1,
                       sid=7, writer=10, pipe=2),
                record(1.038, "latch", head=2, head_space="kms", flip=1,
                       sid=7, writer=10, pipe=2),
            ])
            frames.write_text("".join(rows))

            report = analyze_capture(frames, {}, timebase_override=1.0)
            self.assertEqual(report["clock"]["timebase_source"], "explicit_cli_value")
            self.assertEqual(len(report["phases"][0]["heads"]), 1)
            head = report["phases"][0]["heads"][0]
            self.assertEqual((head["head"], head["gpu_id"]), (2, 4))
            self.assertEqual(head["later_recorded_callback_flip_count_proxy"], 1)
            self.assertEqual(head["later_recorded_callback_count_delta_proxy"], 2)
            self.assertEqual(head["late_basis"],
                             "hardware_vblank_callback_count_proxy_no_target_deadline_recorded")
            relation = head["late_rows"][0]["vblank_relation"]
            self.assertEqual(relation["vblank_epoch"], (77, 0, 0))
            self.assertEqual(relation["hard_deadline_status"],
                             "not_recorded_first_post_swap_callback_is_a_proxy")
            self.assertEqual(head["vblank_observation_counts"], {"interrupt_callback": 5})
            self.assertEqual(head["source_attribution_counts"], {"unknown": 1})

    @unittest.skipUnless(sys.platform == "darwin", "current-host timebase is queried on macOS")
    def test_raw_log_only_reads_current_host_timebase_explicitly(self):
        with tempfile.TemporaryDirectory() as directory:
            frames = Path(directory) / "frames.log"
            frames.write_text("2026-12-02 14:12:00.001000 NMFRAME event=copy_begin "
                              "t=1000000000 head=3 head_space=kms flip=1 sid=7 writer=10 pipe=0\n")
            report = analyze_capture(frames, {})
            self.assertEqual(report["clock"]["source"], "mach_absolute_time")
            self.assertEqual(report["clock"]["timebase_source"],
                             "current_host_mach_timebase_assumes_capture_was_recorded_here")
            self.assertGreater(report["clock"]["nanoseconds_per_tick"], 0)

    def test_hardware_vblank_counts_never_join_across_epochs(self):
        with tempfile.TemporaryDirectory() as directory:
            frames = Path(directory) / "frames.log"

            def record(seconds, kind, **fields):
                ticks = int(seconds * 1_000_000_000)
                fraction = int(seconds * 1_000_000) % 1_000_000
                wall = f"2026-12-02 14:12:00.{fraction:06d}"
                body = " ".join(f"{key}={value}" for key, value in fields.items())
                return f"{wall} NMFRAME event={kind} t={ticks} {body}\n"

            rows = [
                record(0.970, "physical_vblank", head=0, gpu=4, epoch=10,
                       count=10, source="hw", observation="interrupt_callback"),
                record(0.987, "physical_vblank", head=0, gpu=4, epoch=10,
                       count=11, source="hw", observation="interrupt_callback"),
                record(1.004, "physical_vblank", head=0, gpu=4, epoch=11,
                       count=1, source="hw", observation="interrupt_callback"),
                record(1.020, "physical_vblank", head=0, gpu=4, epoch=11,
                       count=2, source="hw", observation="interrupt_callback"),
                record(1.037, "physical_vblank", head=0, gpu=4, epoch=11,
                       count=3, source="hw", observation="interrupt_callback"),
                record(0.989, "writer_handoff", pid=205, proc="WindowServer", session=55,
                       cb=9, part=0, sid=7, writer=10, pub=1, closed=1,
                       successor=0, submit_seq=99),
                record(0.988, "gpu_done", pid=205, proc="WindowServer", session=55,
                       cb=9, part=0, ok=1, result=0, submit_seq=99),
                record(0.990, "copy_begin", head=0, gpu=4, head_space="kms", flip=1,
                       sid=7, writer=10, pipe=0),
                record(0.992, "copy_check", head=0, gpu=4, head_space="kms", flip=1,
                       sid=7, writer=10, pipe=0, valid=1, copy_begin=990_000_000,
                       copy_end=991_000_000),
                record(1.000, "swap", head=0, gpu=4, head_space="kms", flip=1,
                       sid=7, writer=10, pipe=0),
                record(1.038, "latch", head=0, gpu=4, head_space="kms", flip=1,
                       sid=7, writer=10, pipe=0),
            ]
            frames.write_text("".join(rows))

            report = analyze_capture(frames, {}, timebase_override=1.0)
            head = report["phases"][0]["heads"][0]
            self.assertEqual(head["vblank_epoch_count"], 2)
            self.assertEqual(head["hardware_vblank_matched_flip_count"], 0)
            self.assertEqual(head["hardware_vblank_unmatched_flip_count"], 1)
            self.assertEqual(head["later_recorded_callback_flip_count_proxy"], 0)
            self.assertEqual(head["late_rows"], [])
            self.assertEqual(head["writer_gpu_done_status_counts"], {"matched": 1})

    def test_exact_witness_without_gpu_is_unknown_when_head_is_multi_gpu(self):
        with tempfile.TemporaryDirectory() as directory:
            capture = Path(directory)
            frames = capture / "frames.log"
            witness_path = capture / "witness-checked.json"
            lines = []
            endpoints = []

            def record(gpu, seconds, kind, **fields):
                ticks = int(seconds * 1_000_000_000)
                fraction = int(seconds * 1_000_000) % 1_000_000
                wall = f"2026-12-02 14:12:00.{fraction:06d}"
                body = " ".join(f"{key}={value}" for key, value in fields.items())
                lines.append(f"{wall} NMFRAME event={kind} t={ticks} gpu={gpu} {body}\n")
                return {"t": ticks, "gpu": gpu, **fields}

            for gpu in (0, 1):
                begin = record(gpu, 0.990, "copy_begin", head=0, head_space="kms", flip=1,
                               sid=7, writer=10, pipe=0)
                check = record(gpu, 0.992, "copy_check", head=0, head_space="kms", flip=1,
                               sid=7, writer=10, pipe=0, valid=1,
                               copy_begin=begin["t"], copy_end=991_000_000)
                swap = record(gpu, 1.000, "swap", head=0, head_space="kms", flip=1,
                              sid=7, writer=10, pipe=0)
                latch = record(gpu, 1.018, "latch", head=0, head_space="kms", flip=1,
                               sid=7, writer=10, pipe=0)
                endpoints.append((begin, check, swap, latch))
            frames.write_text("".join(lines))
            begin, check, swap, latch = endpoints[0]
            witness_path.write_text(json.dumps({"phases": [{"phase": "capture",
                "sampled_witnesses": [{
                    "pts_frame": {"pid": 8, "session": 9, "frame": 4,
                                   "pts": 6000, "scale": 60000, "epoch": 1},
                    "reached_source_count_for_flip": 1,
                    "copy": {"begin": {key: value for key, value in begin.items() if key != "gpu"},
                             "check": {key: value for key, value in check.items() if key != "gpu"}},
                    "physical_flip": {
                        "swap": {key: value for key, value in swap.items() if key != "gpu"},
                        "latch": {key: value for key, value in latch.items() if key != "gpu"}},
                    "checks": {"pts_source_unique": True,
                               "pending_read_matches_upstream_writer": True,
                               "both_gpu_completions_successful": True,
                               "copy_check_valid": True,
                               "swap_latch_identity_equal": True,
                               "latch_after_swap": True},
                }]}]}))

            report = analyze_capture(frames, {}, timebase_override=1.0,
                                     witness_paths=[witness_path])
            heads = report["phases"][0]["heads"]
            self.assertEqual({row["gpu_id"] for row in heads}, {0, 1})
            self.assertEqual([row["source_attribution_counts"] for row in heads],
                             [{"unknown": 1}, {"unknown": 1}])
            self.assertEqual(sum(len(row["exact_witness_rows"]) for row in heads), 0)

    def test_head_without_gpu_is_not_paired_when_vblank_head_is_ambiguous(self):
        with tempfile.TemporaryDirectory() as directory:
            frames = Path(directory) / "frames.log"

            def record(seconds, kind, **fields):
                ticks = int(seconds * 1_000_000_000)
                fraction = int(seconds * 1_000_000) % 1_000_000
                wall = f"2026-12-02 14:12:00.{fraction:06d}"
                body = " ".join(f"{key}={value}" for key, value in fields.items())
                return f"{wall} NMFRAME event={kind} t={ticks} {body}\n"

            rows = [
                record(0.970, "physical_vblank", head=0, gpu=0, epoch=1, count=10, source="hw"),
                record(0.970, "physical_vblank", head=0, gpu=1, epoch=2, count=20, source="hw"),
                record(0.987, "physical_vblank", head=0, gpu=0, epoch=1, count=11, source="hw"),
                record(0.987, "physical_vblank", head=0, gpu=1, epoch=2, count=21, source="hw"),
                record(0.990, "copy_begin", head=0, head_space="kms", flip=1,
                       sid=7, writer=10, pipe=0),
                record(0.992, "copy_check", head=0, head_space="kms", flip=1,
                       sid=7, writer=10, pipe=0, valid=1,
                       copy_begin=990_000_000, copy_end=991_000_000),
                record(1.000, "swap", head=0, head_space="kms", flip=1,
                       sid=7, writer=10, pipe=0),
                record(1.018, "latch", head=0, head_space="kms", flip=1,
                       sid=7, writer=10, pipe=0),
            ]
            frames.write_text("".join(rows))
            report = analyze_capture(frames, {}, timebase_override=1.0)
            head, = report["phases"][0]["heads"]
            self.assertEqual(head["gpu_id"], None)
            self.assertEqual(head["gpu_join_status"], "ambiguous_missing_endpoint_gpu")
            self.assertEqual(head["paired_physical_flip_count"], 0)
            self.assertEqual(head["unpaired_or_conflicting_swap_event_count"], 1)

    def test_full_endpoint_trace_marks_multi_source_and_unknown_rows(self):
        with tempfile.TemporaryDirectory() as directory:
            capture = Path(directory)
            raw = capture / "capture"
            raw.mkdir()
            reachability = {
                "timebase": {"numer": 1, "denom": 1},
                "phases": [{"phase": "1", "gate": ["2026-12-02 14:12:00.000000",
                                                             "2026-12-02 14:12:05.000000"],
                             "flips_with_verified_vt_pts_by_head": [0],
                             "distinct_verified_pts_frames_by_head": [0]}],
            }
            (raw / "dual-head-verified-reachability.json").write_text(json.dumps(reachability))
            lines = []

            def record(seconds, kind, **fields):
                ticks = int(seconds * 1_000_000_000)
                fraction = int(seconds * 1_000_000) % 1_000_000
                wall = f"2026-12-02 14:12:00.{fraction:06d}"
                body = " ".join(f"{key}={value}" for key, value in fields.items())
                lines.append(f"{wall} NMFRAME event={kind} t={ticks} {body}\n")
                return {"t": ticks, **fields}

            for flip, writer in ((1, 10), (2, 20)):
                cb = flip + 30
                sid = flip + 50
                record(0.980 + flip * 0.01, "writer_handoff", pid=205, proc="WindowServer",
                       session=55, cb=cb, part=0, sid=sid, writer=writer,
                       pub=1, closed=1, successor=0, submit_seq=flip)
                record(0.979 + flip * 0.01, "gpu_done", pid=205, proc="WindowServer",
                       session=55, cb=cb, part=0, ok=1, result=0, submit_seq=flip)
                begin = record(1.000 + flip * 0.01, "copy_begin", head=0,
                               head_space="kms", flip=flip, sid=sid, writer=writer, pipe=0)
                record(1.001 + flip * 0.01, "copy_check", head=0, head_space="kms",
                       flip=flip, sid=sid, writer=writer, pipe=0, valid=1,
                       copy_begin=begin["t"],
                       copy_end=begin["t"] + 500_000)
                swap = record(1.004 + flip * 0.01, "swap", head=0, head_space="kms",
                              flip=flip, sid=sid, writer=writer, pipe=0)
                record(1.040 + flip * 0.01, "latch", head=0, head_space="kms",
                       flip=flip, sid=sid, writer=writer, pipe=0)
            (raw / "frames.log").write_text("".join(lines))
            trace = capture / "frames.jsonl"
            trace.write_text(json.dumps({
                "head": 0, "flip": 1, "swap": [{
                    "head": 0, "flip": 1, "sid": 51, "writer": 10, "pipe": 0,
                    "head_space": "kms", "t": 1_014_000_000}],
                "paths": [{"source": {"pid": 77, "session": 88, "frame": 1,
                                        "pts": 1000, "scale": 60000, "epoch": 1}},
                          {"source": {"pid": 77, "session": 88, "frame": 2,
                                        "pts": 2000, "scale": 60000, "epoch": 1}}],
                "gaps": [], "status": "linked"}) + "\n" + json.dumps({
                "head": 0, "flip": 2, "swap": [{"head": 0, "flip": 2, "sid": 52,
                                                     "writer": 20, "pipe": 0,
                                                     "head_space": "kms", "t": 1_024_000_000}],
                "paths": [], "gaps": ["no_recorded_input"], "status": "incomplete"}) + "\n")

            report = analyze_capture(raw / "frames.log", {(None, 0): 60.0}, 1.0,
                                     trace_jsonl=trace)
            head = report["phases"][0]["heads"][0]
            self.assertEqual(head["source_attribution_counts"], {"multi_source": 1, "unknown": 1})
            multi = next(row for row in head["late_rows"] if row["flip"] == 1)
            self.assertEqual(multi["pts_attribution"]["source_count"], 2)
            self.assertEqual(len(multi["pts_attribution"]["verified_source_frames"]), 2)


if __name__ == "__main__":
    unittest.main()
