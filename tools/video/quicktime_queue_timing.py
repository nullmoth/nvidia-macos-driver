#!/usr/bin/env python3
"""Calibrate NVENCVT source PTS to QuickTime ImageQueue time using logged host-time anchors."""

from __future__ import annotations

import argparse
from bisect import bisect_left
from collections import Counter, defaultdict
from dataclasses import dataclass, field
from datetime import datetime
import json
import math
from pathlib import Path
import re
import statistics
from typing import Any


TIMESTAMP_RE = re.compile(r"^(\d{4}-\d\d-\d\d \d\d:\d\d:\d\d\.\d+)")
PROCESS_RE = re.compile(r"QuickTime Player\[(\d+):")
SOURCE_RE = re.compile(
    r"NMFRAME event=source origin=vt t=(\d+) pid=(\d+) session=(\d+) "
    r"frame=(\d+) sid=(\d+) seed=(\d+) pts=(-?\d+) scale=(\d+) epoch=(-?\d+)"
)
QUEUE_RE = re.compile(
    r"FIQCA\(([^)]+)\)\s+(\S+) client pid (\d+).*?"
    r"timebase rate: ([\d.]+), layer time: ([\d.]+) s, host: ([\d.]+) s"
)
COUNTERS_RE = re.compile(
    r"recent frames: enqueued: (\d+), displayed: (\d+), dropped: (\d+), "
    r"flushed: (\d+), evicted: (\d+), >16ms late: (\d+), skipped: (\d+)"
)
ENQUEUED_RE = re.compile(
    r"\{PTS: ([\d.]+) s, enqueued at: host ([\d.]+) s \(media ([\d.]+) s\)"
)
DISPLAYED_RE = re.compile(
    r"\{PTS: ([\d.]+) s, enqueued at : ([\d.]+) s, sampled at: host ([\d.]+) s "
    r"(?:\(media [\d.]+ s\), )?displayed at: ([\d.]+) s, on glass for: ([\d.]+) ms\}"
)
COUNTER_FIELDS = ("enqueued", "displayed", "dropped", "flushed", "evicted", "late", "skipped")
HOST_MATCH_EARLY_TOLERANCE_S = 0.002
HOST_MATCH_LATE_TOLERANCE_S = 0.0005
PTS_VALIDATION_TOLERANCE_S = 0.002
REPORT_CONTIGUOUS_MIN_S = 4.0
REPORT_CONTIGUOUS_MAX_S = 9.0
HOST_LAYER_JUMP_TOLERANCE_S = 0.005
ReportGroupKey = tuple[str, str, int, int, int, float, int]


@dataclass(frozen=True)
class SourceFrame:
    wall: datetime
    host_s: float
    pid: int
    session: int
    frame: int
    sid: int
    seed: int
    pts: int
    scale: int
    epoch: int

    @property
    def media_time(self) -> float:
        if self.scale <= 0:
            raise ValueError("source PTS scale must be positive")
        return self.pts / self.scale

    @property
    def identity(self) -> tuple[int, int, int, int, int, int, int, int]:
        return (self.pid, self.session, self.epoch, self.frame, self.pts, self.scale, self.sid, self.seed)


@dataclass
class QueueReport:
    index: int
    wall: datetime
    queue: str
    route: str
    pid: int
    rate: float
    layer_s: float
    host_s: float
    time_segment: int = 0
    counters: dict[str, int] = field(default_factory=dict)
    enqueued: list[tuple[float, float, float]] = field(default_factory=list)
    displayed: list[tuple[float, float, float, float, float]] = field(default_factory=list)


@dataclass(frozen=True)
class Anchor:
    report_index: int
    report_group: ReportGroupKey
    source: SourceFrame
    imagequeue_pts_s: float
    imagequeue_host_s: float
    host_delta_ms: float


def parse_log(
    path: Path,
    pid: int,
    mach_timebase_numer: int,
    mach_timebase_denom: int,
    playback_start: datetime,
    playback_end: datetime,
) -> tuple[list[SourceFrame], list[QueueReport]]:
    if mach_timebase_numer <= 0 or mach_timebase_denom <= 0:
        raise ValueError("Mach timebase numerator and denominator must be positive")
    source_frames: list[SourceFrame] = []
    reports: list[QueueReport] = []
    active_report: QueueReport | None = None
    section: str | None = None
    with path.open(errors="replace") as stream:
        for line in stream:
            stamp_match = TIMESTAMP_RE.match(line)
            if stamp_match:
                section = None
                process_match = PROCESS_RE.search(line)
                if not process_match or int(process_match.group(1)) != pid:
                    active_report = None
                    continue
                wall = datetime.strptime(stamp_match.group(1), "%Y-%m-%d %H:%M:%S.%f").replace(
                    tzinfo=playback_start.tzinfo
                )
                if "NMFRAME event=source origin=vt" in line:
                    match = SOURCE_RE.search(line)
                    if match and playback_start <= wall <= playback_end:
                        tick, event_pid, session, frame, sid, seed, pts, scale, epoch = map(
                            int, match.groups()
                        )
                        if event_pid == pid and scale > 0:
                            host_s = tick * mach_timebase_numer / mach_timebase_denom / 1_000_000_000
                            source_frames.append(SourceFrame(
                                wall, host_s, event_pid, session, frame, sid, seed, pts, scale, epoch
                            ))
                if "piqca_gmstats_dump" in line:
                    match = QUEUE_RE.search(line)
                    if match:
                        event_pid = int(match.group(3))
                        if event_pid == pid and playback_start <= wall <= playback_end:
                            active_report = QueueReport(
                                index=len(reports),
                                wall=wall,
                                queue=match.group(1),
                                route=match.group(2),
                                pid=event_pid,
                                rate=float(match.group(4)),
                                layer_s=float(match.group(5)),
                                host_s=float(match.group(6)),
                            )
                            reports.append(active_report)
                        elif event_pid != pid:
                            active_report = None
                if active_report and "piqca_gmstats_dump" in line:
                    match = COUNTERS_RE.search(line)
                    if match:
                        active_report.counters = dict(
                            zip(COUNTER_FIELDS, map(int, match.groups()))
                        )
                    if "most recently enqueued:" in line:
                        section = "enqueued"
                    elif "most recently displayed:" in line:
                        section = "displayed"
                continue
            if active_report is None:
                continue
            if section == "enqueued" and (match := ENQUEUED_RE.search(line)):
                active_report.enqueued.append(tuple(map(float, match.groups())))
            elif section == "displayed" and (match := DISPLAYED_RE.search(line)):
                active_report.displayed.append(tuple(map(float, match.groups())))
    source_frames.sort(key=lambda event: event.host_s)
    assign_time_segments(reports)
    return source_frames, reports


def assign_time_segments(reports: list[QueueReport]) -> None:
    groups: dict[tuple[str, str, int], list[QueueReport]] = defaultdict(list)
    for report in reports:
        groups[(report.queue, report.route, report.pid)].append(report)
    for queue_reports in groups.values():
        ordered = sorted(queue_reports, key=lambda report: (report.host_s, report.index))
        segment = 0
        previous: QueueReport | None = None
        for report in ordered:
            if previous is not None:
                host_gap = report.host_s - previous.host_s
                previous_offset = previous.host_s - previous.layer_s / previous.rate if previous.rate > 0 else None
                current_offset = report.host_s - report.layer_s / report.rate if report.rate > 0 else None
                discontinuity = (
                    not REPORT_CONTIGUOUS_MIN_S <= host_gap <= REPORT_CONTIGUOUS_MAX_S
                    or not math.isclose(report.rate, previous.rate, rel_tol=0.0, abs_tol=1e-6)
                    or report.layer_s <= previous.layer_s
                    or previous_offset is None
                    or current_offset is None
                    or abs(current_offset - previous_offset) > HOST_LAYER_JUMP_TOLERANCE_S
                )
                if discontinuity:
                    segment += 1
            report.time_segment = segment
            previous = report


def report_group(
    report: QueueReport, session: int, epoch: int
) -> tuple[str, str, int, int, int, float, int]:
    return (report.queue, report.route, report.pid, session, epoch, report.rate, report.time_segment)


def collect_anchors(
    source_frames: list[SourceFrame],
    reports: list[QueueReport],
    early_tolerance_s: float = HOST_MATCH_EARLY_TOLERANCE_S,
    late_tolerance_s: float = HOST_MATCH_LATE_TOLERANCE_S,
) -> tuple[list[Anchor], dict[str, int]]:
    source_by_pid: dict[int, list[SourceFrame]] = defaultdict(list)
    for source in source_frames:
        source_by_pid[source.pid].append(source)
    source_times = {process: [event.host_s for event in events]
                    for process, events in source_by_pid.items()}
    anchors: list[Anchor] = []
    counts = Counter()
    for report in reports:
        sources = source_by_pid.get(report.pid, [])
        times = source_times.get(report.pid, [])
        if not sources:
            counts["no_source_events"] += len(report.enqueued)
            continue
        report_anchors: list[Anchor] = []
        for imagequeue_pts_s, imagequeue_host_s, _media_s in report.enqueued:
            low = bisect_left(times, imagequeue_host_s - early_tolerance_s - 1e-12)
            high = bisect_left(times, imagequeue_host_s + late_tolerance_s + 1e-12)
            candidate_indices = list(range(low, high))
            if len(candidate_indices) != 1:
                counts["ambiguous_host_anchor" if len(candidate_indices) > 1 else "no_host_anchor"] += 1
                continue
            source = sources[candidate_indices[0]]
            report_anchors.append(Anchor(
                report.index,
                report_group(report, source.session, source.epoch),
                source,
                imagequeue_pts_s,
                imagequeue_host_s,
                (imagequeue_host_s - source.host_s) * 1000,
            ))
        report_groups = {anchor.report_group for anchor in report_anchors}
        if len(report_groups) > 1:
            counts["multi_session_or_epoch_report_rejected"] += 1
            counts["rejected_report_anchors"] += len(report_anchors)
            continue
        anchors.extend(report_anchors)
        counts["unique_host_anchor"] += len(report_anchors)
    return anchors, dict(counts)


def deduplicate_source_frames(source_frames: list[SourceFrame]) -> tuple[list[SourceFrame], int]:
    unique: dict[tuple[int, int, int, int, int, int, int, int], SourceFrame] = {}
    for source in source_frames:
        unique.setdefault(source.identity, source)
    return sorted(unique.values(), key=lambda event: event.host_s), len(source_frames) - len(unique)


def linear_fit(points: list[tuple[float, float]]) -> tuple[float, float]:
    if len(points) < 2:
        raise ValueError("a timebase fit needs at least two anchors")
    mean_x = statistics.fmean(x for x, _ in points)
    mean_y = statistics.fmean(y for _, y in points)
    denominator = sum((x - mean_x) ** 2 for x, _ in points)
    if denominator <= 0:
        raise ValueError("source PTS anchors do not span a measurable interval")
    slope = sum((x - mean_x) * (y - mean_y) for x, y in points) / denominator
    return slope, mean_y - slope * mean_x


def calibrate(
    anchors: list[Anchor],
) -> dict[ReportGroupKey, dict[str, Any]]:
    grouped: dict[ReportGroupKey, list[Anchor]] = defaultdict(list)
    for anchor in anchors:
        grouped[anchor.report_group].append(anchor)
    calibrations: dict[ReportGroupKey, dict[str, Any]] = {}
    for key, group_anchors in grouped.items():
        by_report: dict[int, list[Anchor]] = defaultdict(list)
        for anchor in group_anchors:
            by_report[anchor.report_index].append(anchor)
        report_indices = sorted(by_report)
        anchor_windows = [
            (min(anchor.imagequeue_host_s for anchor in by_report[index]),
             max(anchor.imagequeue_host_s for anchor in by_report[index]))
            for index in report_indices
        ]
        anchor_gaps = [current[0] - previous[1]
                       for previous, current in zip(anchor_windows, anchor_windows[1:])]
        if any(not REPORT_CONTIGUOUS_MIN_S <= gap <= REPORT_CONTIGUOUS_MAX_S for gap in anchor_gaps):
            calibrations[key] = {
                "status": "rejected_anchor_time_discontinuity",
                "anchor_count": len(group_anchors),
                "report_count_with_anchors": len(report_indices),
                "anchor_window_host_gaps_s": anchor_gaps,
            }
            continue
        train_indices = set(report_indices[::2])
        train = [anchor for anchor in group_anchors if anchor.report_index in train_indices]
        holdout = [anchor for anchor in group_anchors if anchor.report_index not in train_indices]
        if len(train) < 6 or len(holdout) < 4:
            calibrations[key] = {"status": "insufficient_independent_anchors", "anchor_count": len(group_anchors)}
            continue
        points = [(anchor.source.media_time, anchor.imagequeue_pts_s) for anchor in train]
        try:
            slope, intercept = linear_fit(points)
        except ValueError:
            calibrations[key] = {
                "status": "rejected_unmeasurable_source_pts",
                "anchor_count": len(group_anchors),
                "training_anchors": len(train),
                "holdout_anchors": len(holdout),
            }
            continue
        train_residuals = [anchor.imagequeue_pts_s - (slope * anchor.source.media_time + intercept)
                           for anchor in train]
        holdout_residuals = [anchor.imagequeue_pts_s - (slope * anchor.source.media_time + intercept)
                             for anchor in holdout]
        holdout_abs = [abs(value) for value in holdout_residuals]
        status = ("validated" if max(holdout_abs) <= PTS_VALIDATION_TOLERANCE_S
                  and max(map(abs, train_residuals)) <= PTS_VALIDATION_TOLERANCE_S
                  else "rejected_non_linear_or_discontinuous")
        calibrations[key] = {
            "status": status,
            "anchor_count": len(group_anchors),
            "training_anchors": len(train),
            "holdout_anchors": len(holdout),
            "slope": slope,
            "intercept": intercept,
            "training_max_abs_residual_ms": max(map(abs, train_residuals)) * 1000,
            "holdout_max_abs_residual_ms": max(holdout_abs) * 1000,
            "holdout_median_abs_residual_ms": statistics.median(holdout_abs) * 1000,
            "host_anchor_max_abs_ms": max(abs(anchor.host_delta_ms) for anchor in group_anchors),
            "source_pts_min_s": min(anchor.source.media_time for anchor in group_anchors),
            "source_pts_max_s": max(anchor.source.media_time for anchor in group_anchors),
            "validated_source_pts_min_s": min(anchor.source.media_time for anchor in group_anchors),
            "validated_source_pts_max_s": max(anchor.source.media_time for anchor in group_anchors),
            "fit_source_pts_min_s": min(anchor.source.media_time for anchor in train),
            "fit_source_pts_max_s": max(anchor.source.media_time for anchor in train),
        }
    return calibrations


def _source_output_time(
    source: SourceFrame,
    calibration: dict[str, Any],
) -> float | None:
    if calibration.get("status") != "validated":
        return None
    if not (calibration["validated_source_pts_min_s"] <= source.media_time <=
            calibration["validated_source_pts_max_s"]):
        return None
    return calibration["slope"] * source.media_time + calibration["intercept"]


def analyze(
    source_frames: list[SourceFrame],
    reports: list[QueueReport],
    mach_timebase_numer: int,
    mach_timebase_denom: int,
) -> dict[str, Any]:
    raw_source_count = len(source_frames)
    source_frames, duplicate_source_records = deduplicate_source_frames(source_frames)
    anchors, anchor_counts = collect_anchors(source_frames, reports)
    calibrations = calibrate(anchors)
    report_groups: dict[ReportGroupKey, list[QueueReport]] = defaultdict(list)
    source_groups: dict[ReportGroupKey, list[SourceFrame]] = defaultdict(list)
    groups_by_segment: dict[tuple[str, str, int, float, int], set[ReportGroupKey]] = defaultdict(set)
    for key in calibrations:
        groups_by_segment[(key[0], key[1], key[2], key[5], key[6])].add(key)
    for report in reports:
        segment_key = (report.queue, report.route, report.pid, report.rate, report.time_segment)
        candidates = groups_by_segment.get(segment_key, set())
        if len(candidates) == 1:
            key = next(iter(candidates))
            report_groups[key].append(report)
    for key in calibrations:
        for source in source_frames:
            if source.pid == key[2] and source.session == key[3] and source.epoch == key[4]:
                source_groups[key].append(source)

    drop_windows: list[dict[str, Any]] = []
    sample_links: list[dict[str, Any]] = []
    sample_link_counts = Counter()
    for key, queue_reports in report_groups.items():
        calibration = calibrations[key]
        ordered = sorted(queue_reports, key=lambda report: (report.host_s, report.index))
        frames = sorted(source_groups[key], key=lambda source: source.host_s)
        transformed = []
        duplicate_pts = Counter()
        for source in frames:
            output_pts = _source_output_time(source, calibration)
            if output_pts is not None:
                transformed.append((source, output_pts))
                duplicate_pts[round(output_pts, 6)] += 1
        if calibration.get("status") == "validated":
            for report in ordered:
                anchors_for_report = [
                    anchor for anchor in anchors
                    if anchor.report_index == report.index and anchor.report_group == key
                ]
                for anchor in anchors_for_report:
                    predicted_pts = calibration["slope"] * anchor.source.media_time + calibration["intercept"]
                    sample_links.append({
                        "kind": "enqueued",
                        "queue": key[0], "route": key[1], "pid": key[2],
                        "session": key[3], "epoch": key[4],
                        "time_segment": key[6],
                        "report_wall": report.wall.isoformat(),
                        "source": {
                            "frame_field": anchor.source.frame,
                            "pts": anchor.source.pts, "scale": anchor.source.scale,
                            "sid": anchor.source.sid, "seed": anchor.source.seed,
                            "source_host_s": anchor.source.host_s,
                        },
                        "imagequeue_pts_s": anchor.imagequeue_pts_s,
                        "calibrated_pts_s": predicted_pts,
                        "calibration_residual_ms": (anchor.imagequeue_pts_s - predicted_pts) * 1000,
                        "enqueue_host_s": anchor.imagequeue_host_s,
                        "source_to_enqueue_ms": anchor.host_delta_ms,
                    })
                    sample_link_counts["enqueued_unique_source"] += 1
                for pts, enqueue_media_s, sampled_host_s, displayed_host_s, on_glass_ms in report.displayed:
                    candidates = [
                        (source, output_pts) for source, output_pts in transformed
                        if abs(output_pts - pts) <= PTS_VALIDATION_TOLERANCE_S
                    ]
                    if len(candidates) != 1:
                        sample_link_counts[
                            "displayed_ambiguous_source" if len(candidates) > 1 else "displayed_source_unobserved"
                        ] += 1
                        continue
                    source, predicted_pts = candidates[0]
                    planned_host_s = (
                        report.host_s + (predicted_pts - report.layer_s) / report.rate
                        if report.rate > 0 else None
                    )
                    sample_links.append({
                        "kind": "displayed",
                        "queue": key[0], "route": key[1], "pid": key[2],
                        "session": key[3], "epoch": key[4],
                        "time_segment": key[6],
                        "report_wall": report.wall.isoformat(),
                        "source": {
                            "frame_field": source.frame,
                            "pts": source.pts, "scale": source.scale,
                            "sid": source.sid, "seed": source.seed,
                            "source_host_s": source.host_s,
                        },
                        "imagequeue_pts_s": pts,
                        "calibrated_pts_s": predicted_pts,
                        "calibration_residual_ms": (pts - predicted_pts) * 1000,
                        "enqueue_media_s": enqueue_media_s,
                        "sampled_host_s": sampled_host_s,
                        "displayed_host_s": displayed_host_s,
                        "planned_display_host_s": planned_host_s,
                        "observed_minus_planned_ms": (
                            (displayed_host_s - planned_host_s) * 1000 if planned_host_s is not None else None
                        ),
                        "source_to_display_ms": (displayed_host_s - source.host_s) * 1000,
                        "on_glass_ms": on_glass_ms,
                    })
                    sample_link_counts["displayed_unique_source"] += 1
        previous: QueueReport | None = None
        for report in ordered:
            dropped = report.counters.get("dropped", 0)
            if dropped > 0:
                interval_start = previous.layer_s if previous else None
                host_gap = report.host_s - previous.host_s if previous else None
                interval_valid = (
                    previous is not None
                    and REPORT_CONTIGUOUS_MIN_S <= host_gap <= REPORT_CONTIGUOUS_MAX_S
                    and report.layer_s > previous.layer_s
                    and math.isclose(report.rate, previous.rate, rel_tol=0.0, abs_tol=1e-6)
                )
                selected = [
                    (source, output_pts)
                    for source, output_pts in transformed
                    if interval_valid and interval_start <= output_pts < report.layer_s
                ]
                frame_details = []
                margins = []
                for source, output_pts in selected:
                    planned_host_s = (
                        report.host_s + (output_pts - report.layer_s) / report.rate
                        if report.rate > 0 else None
                    )
                    lead_s = planned_host_s - source.host_s if planned_host_s is not None else None
                    if lead_s is not None:
                        margins.append(lead_s)
                    generation_count = duplicate_pts[round(output_pts, 6)]
                    frame_details.append({
                        "source": {
                            "frame_field": source.frame,
                            "pts": source.pts,
                            "scale": source.scale,
                            "sid": source.sid,
                            "seed": source.seed,
                            "source_host_s": source.host_s,
                        },
                        "calibrated_queue_pts_s": output_pts,
                        "planned_display_host_s": planned_host_s,
                        "source_to_planned_display_lead_ms": lead_s * 1000 if lead_s is not None else None,
                        "deadline_already_passed_at_source": lead_s < 0 if lead_s is not None else None,
                        "deadline_within_16ms_at_source": 0 <= lead_s <= 0.016 if lead_s is not None else None,
                        "same_queue_pts_source_generations": generation_count,
                        "duplicate_source_generation": generation_count > 1,
                    })
                previous_host_s = previous.host_s if previous else None
                wall_interval_sources = [
                    source for source in frames
                    if interval_valid and previous_host_s <= source.host_s <= report.host_s
                ]
                mapped_source_ids = {source.identity for source, _ in selected}
                unmapped_in_wall_interval = [
                    {
                        "frame_field": source.frame,
                        "pts": source.pts,
                        "scale": source.scale,
                        "sid": source.sid,
                        "seed": source.seed,
                        "reason": (
                            "outside_anchor_covered_pts_range"
                            if calibration.get("status") == "validated"
                            else "queue_pts_calibration_not_validated"
                        ),
                    }
                    for source in wall_interval_sources
                    if source.identity not in mapped_source_ids and
                    _source_output_time(source, calibration) is None
                ]
                report_duplicates = [
                    {"output_pts_s": pts, "source_generations": count}
                    for pts, count in duplicate_pts.items() if count > 1 and
                    any(abs(output_pts - pts) <= 1e-6 for _, output_pts in selected)
                ]
                drop_windows.append({
                    "queue": key[0],
                    "route": key[1],
                    "pid": key[2],
                    "session": key[3],
                    "epoch": key[4],
                    "time_segment": key[6],
                    "rate": report.rate,
                    "report_wall": report.wall.isoformat(),
                    "previous_report_wall": previous.wall.isoformat() if previous else None,
                    "counter_interval_layer_s": [interval_start, report.layer_s],
                    "counter_interval_end_inclusive": False,
                    "report_window_host_gap_s": host_gap,
                    "report_window_timing_valid": interval_valid,
                    "interval_drop_count": dropped,
                    "interval_total_enqueued": report.counters.get("enqueued"),
                    "interval_late_count": report.counters.get("late"),
                    "source_records_in_timeline_interval": len(selected),
                    "source_timing_context": {
                        "planned_display_lead_s_min": min(margins) if margins else None,
                        "planned_display_lead_s_median": statistics.median(margins) if margins else None,
                        "planned_display_lead_s_max": max(margins) if margins else None,
                        "source_frame_timing": frame_details,
                        "unmapped_source_records_during_report_wall_interval": unmapped_in_wall_interval,
                        "source_timing_evidence_missing": previous is None or not selected,
                        "source_timing_evidence_unavailable_reason": (
                            None if interval_valid else "no adjacent same-route report pair with 4-9 s gap and increasing layer time"
                        ),
                        "per_drop_source_identity": None,
                        "deadline_already_passed_at_source_count": sum(value < 0 for value in margins),
                        "deadline_within_16ms_at_source_count": sum(0 <= value <= 0.016 for value in margins),
                        "source_pts_unobserved_in_interval": interval_start is None or not selected,
                        "duplicate_source_generations": report_duplicates,
                        "drop_pts_or_iosurface_identified": False,
                    },
                    "interpretation": "Aggregated drop counters have no per-drop PTS; these source-frame timings describe the report interval only.",
                })
            previous = report
    return {
        "schema_version": 1,
        "mach_timebase": {"numer": mach_timebase_numer, "denom": mach_timebase_denom},
        "matching": {
            "quicktime_pid": reports[0].pid if reports else None,
            "queue_identity": "per process, queue pointer, route, NVENCVT session, decoder epoch, rate, and contiguous time segment",
            "source_to_enqueue_anchor": "unique source event from 2.0 ms before through 0.5 ms after the millisecond-printed ImageQueue enqueued host timestamp",
            "report_time_segment": "adjacent same-queue reports with 4-9 s host gap, unchanged rate, increasing layer time, and <=5 ms host-minus-layer offset change",
            "fit": "ordinary least squares on alternating report windows; other windows held out",
            "holdout_acceptance": f"maximum absolute PTS residual <= {PTS_VALIDATION_TOLERANCE_S * 1000:.1f} ms",
            "frame_numbers_not_used_for_matching": True,
            "surface_ids_are_scoped_by_source_session_and_seed": True,
            "drop_counter_has_no_per_drop_identity": True,
            "anchor_counts": anchor_counts,
            "source_records_before_deduplication": raw_source_count,
            "exact_duplicate_source_records_suppressed": duplicate_source_records,
        },
        "calibrations": [
            {"queue": key[0], "route": key[1], "pid": key[2], "session": key[3], "epoch": key[4],
             "rate": key[5], "time_segment": key[6], **calibration}
            for key, calibration in calibrations.items()
        ],
        "sample_link_counts": dict(sample_link_counts),
        "queue_sample_source_links": sample_links,
        "drop_windows": drop_windows,
        "source_timing_limits": [
            "Only source records inside playback log boundaries are included.",
            "Only records within the holdout-validated source PTS range are mapped.",
            "A report drop count cannot identify a dropped PTS or surface.",
            "A missing mapped source record does not prove the frame was discarded.",
        ],
    }


def parse_wall_time(value: str) -> datetime:
    parsed = datetime.fromisoformat(value.replace("Z", "+00:00"))
    if parsed.tzinfo is None:
        raise ValueError("playback bounds must contain a timezone offset")
    return parsed


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--log", type=Path, required=True)
    parser.add_argument("--pid", type=int, required=True)
    parser.add_argument("--mach-timebase-numer", type=int, required=True)
    parser.add_argument("--mach-timebase-denom", type=int, required=True)
    parser.add_argument("--playback-start", required=True, help="ISO 8601 playback start, including timezone")
    parser.add_argument("--playback-end", required=True, help="ISO 8601 playback end, including timezone")
    parser.add_argument("--output", type=Path, required=True)
    args = parser.parse_args()
    start, end = parse_wall_time(args.playback_start), parse_wall_time(args.playback_end)
    if end <= start:
        parser.error("playback end must follow playback start")
    source_frames, reports = parse_log(
        args.log, args.pid, args.mach_timebase_numer, args.mach_timebase_denom, start, end
    )
    report = analyze(source_frames, reports, args.mach_timebase_numer, args.mach_timebase_denom)
    args.output.parent.mkdir(parents=True, exist_ok=True)
    args.output.write_text(json.dumps(report, indent=2, ensure_ascii=False) + "\n")
    print(f"REPORT={args.output.resolve()}")
    print(f"SOURCE_EVENTS={len(source_frames)} QUEUE_REPORTS={len(reports)} DROPPED_WINDOWS={len(report['drop_windows'])}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
