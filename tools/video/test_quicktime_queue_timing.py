#!/usr/bin/env python3
"""Regression tests for calibrated QuickTime queue timing analysis."""

from dataclasses import replace
from datetime import datetime, timedelta, timezone
import importlib.util
from pathlib import Path
import sys
import tempfile
import unittest


SCRIPT = Path(__file__).with_name("quicktime_queue_timing.py")
SPEC = importlib.util.spec_from_file_location("quicktime_queue_timing", SCRIPT)
timing = importlib.util.module_from_spec(SPEC)
sys.modules[SPEC.name] = timing
SPEC.loader.exec_module(timing)


def synthetic_log(report_count=14, corrupt_odd_pts=False, ambiguous_anchor=False, seek_at=None):
    rows = []
    start = datetime(2026, 12, 2, 20, 0, tzinfo=timezone(timedelta(hours=8)))
    pid = 1234
    for index in range(report_count):
        report_wall = start + timedelta(seconds=index * 6 + 0.5)
        layer = 30.0 + index * 6 + (100.0 if seek_at is not None and index >= seek_at else 0.0)
        queue_host = 1000.0 + index * 6
        source_media = (layer - 0.2 - 5.0) / 2.0
        source_pts = round(source_media * 1000)
        output_pts = 2 * source_pts / 1000 + 5.0
        if corrupt_odd_pts and index % 2:
            output_pts += 0.1
        source_t = round(queue_host * 1_000_000_000)

        rows.append(
            f"{(start + timedelta(seconds=index * 6)).strftime('%Y-%m-%d %H:%M:%S.%f')[:-3]} "
            f"I  QuickTime Player[{pid}:abcd] [org.nvenc.videodecoder:source-frame] "
            f"NMFRAME event=source origin=vt t={source_t} pid={pid} session=55 frame={1000-index} "
            f"sid={40+index} seed=2 pts={source_pts} scale=1000 epoch=1"
        )
        if ambiguous_anchor:
            rows.append(
                f"{(start + timedelta(seconds=index * 6, milliseconds=1)).strftime('%Y-%m-%d %H:%M:%S.%f')[:-3]} "
                f"I  QuickTime Player[{pid}:abce] [org.nvenc.videodecoder:source-frame] "
                f"NMFRAME event=source origin=vt t={source_t-1_000_000} pid={pid} session=56 "
                f"frame=7 sid={80+index} seed=2 pts={source_pts+1} scale=1000 epoch=1"
            )
        rows.extend([
            f"{report_wall.strftime('%Y-%m-%d %H:%M:%S.%f')[:-3]} Df QuickTime Player[{pid}:ffff] "
            f"[com.apple.coremedia:] <<<< IQ-CA >>>> piqca_gmstats_dump: "
            f"FIQCA(0xabc) P/UP:IQ/NGD client pid {pid} (QuickTime Player), timebase rate: 1.00, "
            f"layer time: {layer:.3f} s, host: {queue_host + 0.5:.3f} s, diff: 970.5 s; iq unconsumed: 4, min: 1, max: 5",
            f"{report_wall.strftime('%Y-%m-%d %H:%M:%S.%f')[:-3]} Df QuickTime Player[{pid}:ffff] "
            f"[com.apple.coremedia:] <<<< IQ-CA >>>> piqca_gmstats_dump: "
            f"FIQCA(0xabc) P/UP:IQ/NGD recent frames: enqueued: 180, displayed: 179, "
            f"dropped: {1 if index == 6 else 0}, flushed: 0, evicted: 0, >16ms late: 1, skipped: 0",
            f"{report_wall.strftime('%Y-%m-%d %H:%M:%S.%f')[:-3]} Df QuickTime Player[{pid}:ffff] "
            f"[com.apple.coremedia:] <<<< IQ-CA >>>> piqca_gmstats_dump: "
            f"FIQCA(0xabc) P/UP:IQ/NGD most recently enqueued:",
            f"Enqueued Pixel Buffer:x420, 3840 x 2160 [",
            f"{{PTS: {output_pts:.3f} s, enqueued at: host {queue_host:.3f} s (media {layer-0.7:.3f} s)}},",
            f"]",
            f"{report_wall.strftime('%Y-%m-%d %H:%M:%S.%f')[:-3]} Df QuickTime Player[{pid}:ffff] "
            f"[com.apple.coremedia:] <<<< IQ-CA >>>> piqca_gmstats_dump: "
            f"FIQCA(0xabc) P/UP:IQ/NGD most recently displayed:",
            f"DisplaySize: 1001.8 x 563.5 [",
            f"{{PTS: {output_pts:.3f} s, enqueued at : {layer-0.7:.3f} s, sampled at: host {queue_host+0.3:.3f} s "
            f"(media {layer-0.2:.3f} s), displayed at: {queue_host+0.31:.3f} s, on glass for: 50.003 ms}},",
            f"]",
        ])
    return "\n".join(rows) + "\n", start, start + timedelta(seconds=report_count * 6)


class QuickTimeQueueTimingTests(unittest.TestCase):
    def parse_and_analyze(self, content, start, end):
        with tempfile.TemporaryDirectory() as temporary:
            path = Path(temporary) / "coremedia.log"
            path.write_text(content)
            sources, reports = timing.parse_log(path, 1234, 1, 1, start, end)
        return sources, reports, timing.analyze(sources, reports, 1, 1)

    def test_timebase_fit_and_displayed_source_link(self):
        content, start, end = synthetic_log()
        sources, reports, result = self.parse_and_analyze(content, start, end)
        self.assertEqual(len(sources), 14)
        self.assertEqual(len(reports), 14)
        calibration, = result["calibrations"]
        self.assertEqual(calibration["status"], "validated")
        self.assertAlmostEqual(calibration["slope"], 2.0, places=8)
        self.assertAlmostEqual(calibration["intercept"], 5.0, places=8)
        self.assertEqual(calibration["training_anchors"], 7)
        self.assertEqual(calibration["holdout_anchors"], 7)
        self.assertEqual(result["sample_link_counts"]["displayed_unique_source"], 14)
        displayed = [row for row in result["queue_sample_source_links"] if row["kind"] == "displayed"]
        self.assertAlmostEqual(displayed[0]["source_to_display_ms"], 310.0, places=3)
        drop, = result["drop_windows"]
        self.assertEqual(drop["interval_drop_count"], 1)
        self.assertEqual(drop["source_timing_context"]["deadline_already_passed_at_source_count"], 0)
        self.assertAlmostEqual(drop["source_timing_context"]["planned_display_lead_s_median"], 0.3, places=3)
        self.assertFalse(drop["source_timing_context"]["drop_pts_or_iosurface_identified"])
        self.assertFalse(drop["counter_interval_end_inclusive"])
        self.assertTrue(drop["report_window_timing_valid"])
        source_timing, = drop["source_timing_context"]["source_frame_timing"]
        self.assertIn("source_to_planned_display_lead_ms", source_timing)
        self.assertIn("deadline_already_passed_at_source", source_timing)
        self.assertIn("duplicate_source_generation", source_timing)
        self.assertIsNone(drop["source_timing_context"]["per_drop_source_identity"])

    def test_holdout_rejects_discontinuous_timebase(self):
        content, start, end = synthetic_log(corrupt_odd_pts=True)
        _, _, result = self.parse_and_analyze(content, start, end)
        calibration, = result["calibrations"]
        self.assertEqual(calibration["status"], "rejected_non_linear_or_discontinuous")
        self.assertEqual(result["queue_sample_source_links"], [])

    def test_ambiguous_host_anchor_is_not_used(self):
        content, start, end = synthetic_log(ambiguous_anchor=True)
        _, _, result = self.parse_and_analyze(content, start, end)
        self.assertEqual(result["matching"]["anchor_counts"]["ambiguous_host_anchor"], 14)
        self.assertEqual(result["calibrations"], [])

    def test_source_later_than_half_millisecond_after_printed_host_is_rejected(self):
        content, start, end = synthetic_log()
        content = content.replace("t=1000000000000", "t=1000001000000", 1)
        _, _, result = self.parse_and_analyze(content, start, end)
        self.assertEqual(result["matching"]["anchor_counts"]["no_host_anchor"], 1)
        calibration, = result["calibrations"]
        self.assertEqual(calibration["anchor_count"], 13)
        self.assertEqual(calibration["status"], "validated")

    def test_exact_duplicate_source_log_record_is_suppressed_before_counting(self):
        content, start, end = synthetic_log()
        first_source = next(line for line in content.splitlines() if "NMFRAME event=source" in line)
        content = content.replace(first_source + "\n", first_source + "\n" + first_source + "\n", 1)
        sources, _, result = self.parse_and_analyze(content, start, end)
        self.assertEqual(len(sources), 15)
        self.assertEqual(result["matching"]["exact_duplicate_source_records_suppressed"], 1)
        self.assertEqual(result["matching"]["source_records_before_deduplication"], 15)
        calibration, = result["calibrations"]
        self.assertEqual(calibration["anchor_count"], 14)

    def test_repeated_pts_from_distinct_source_generation_is_reported_as_duplicate(self):
        content, start, end = synthetic_log()
        sources, reports, _ = self.parse_and_analyze(content, start, end)
        duplicate = replace(
            sources[6],
            host_s=sources[6].host_s + 0.1,
            frame=sources[6].frame + 1000,
            sid=sources[6].sid + 1000,
        )
        result = timing.analyze(sources + [duplicate], reports, 1, 1)
        drop, = result["drop_windows"]
        repeated = [
            frame for frame in drop["source_timing_context"]["source_frame_timing"]
            if frame["duplicate_source_generation"]
        ]
        self.assertEqual(len(repeated), 2)
        self.assertTrue(all(frame["same_queue_pts_source_generations"] == 2 for frame in repeated))

    def test_host_layer_jump_splits_time_segments(self):
        content, start, end = synthetic_log(seek_at=7)
        _, reports, result = self.parse_and_analyze(content, start, end)
        self.assertEqual({report.time_segment for report in reports}, {0, 1})
        self.assertEqual({item["time_segment"] for item in result["calibrations"]}, {0, 1})
        self.assertTrue(all(item["status"] == "insufficient_independent_anchors"
                            for item in result["calibrations"]))

    def test_anchor_time_gap_rejects_cross_gap_calibration(self):
        content, start, end = synthetic_log()
        content = "\n".join(
            line for line in content.splitlines()
            if "enqueued at: host 1042.000" not in line
        )
        _, _, result = self.parse_and_analyze(content, start, end)
        calibration, = result["calibrations"]
        self.assertEqual(calibration["status"], "rejected_anchor_time_discontinuity")
        self.assertTrue(any(gap > 9.0 for gap in calibration["anchor_window_host_gaps_s"]))


if __name__ == "__main__":
    unittest.main()
