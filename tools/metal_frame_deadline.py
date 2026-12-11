#!/usr/bin/env python3
"""Join per-head copy, swap, latch, writer GPU, source PTS and vblank events."""
import argparse
from bisect import bisect_left, bisect_right
from collections import Counter, defaultdict
import ctypes
import json
import math
from pathlib import Path
import re
import sys


EVENTS = {"copy_begin", "copy_check", "swap", "latch", "writer_handoff",
          "gpu_done", "p010_upload", "p010_fence", "physical_vblank"}
WALL_TIME = re.compile(r"^(\d{4}-\d\d-\d\d \d\d:\d\d:\d\d\.\d+)")
FIELDS = re.compile(r"([A-Za-z_][A-Za-z_0-9]*)=([^\s]+)")
INTEGER_FIELDS = {"t", "head", "flip", "sid", "writer", "pipe", "valid", "ok",
                  "session", "cb", "part", "seed", "count", "epoch", "gpu", "wait_ns", "calls", "submit_seq",
                  "pub", "closed", "successor", "queue", "vkq"}
SOURCE_FIELDS = ("pid", "session", "frame", "pts", "scale", "epoch")
ENDPOINT_FIELDS = ("head", "flip", "sid", "writer", "pipe")


def read_records(path):
    """Read and deduplicate the small NMFRAME subset used by this report."""
    events = defaultdict(list)
    seen = set()
    with path.open() as stream:
        for line_number, line in enumerate(stream, 1):
            if "NMFRAME event=" not in line:
                continue
            wall_match = WALL_TIME.match(line)
            if not wall_match:
                continue
            _, _, tail = line.partition("NMFRAME event=")
            kind, _, body = tail.partition(" ")
            if kind not in EVENTS:
                continue
            fields = dict(FIELDS.findall(body))
            try:
                fields["t"] = int(fields["t"], 0)
                for name in INTEGER_FIELDS.intersection(fields):
                    if name != "t":
                        fields[name] = int(fields[name], 0)
                if "result" in fields and kind != "p010_fence":
                    fields["result"] = int(fields["result"], 0)
            except (KeyError, ValueError) as error:
                raise ValueError(f"invalid {kind} record on line {line_number}: {error}") from error
            fields["wall"] = wall_match.group(1)
            identity = (kind, tuple(sorted((key, value) for key, value in fields.items()
                                           if key != "wall")))
            if identity not in seen:
                seen.add(identity)
                events[kind].append(fields)
    return events


def _quantiles(values, ns_per_tick=1.0):
    ordered = sorted(values)
    if not ordered:
        return {"count": 0, "median_ms": None, "p95_ms": None, "max_ms": None}

    def percentile(fraction):
        index = max(0, math.ceil(fraction * len(ordered)) - 1)
        return ordered[index] * ns_per_tick / 1_000_000

    return {"count": len(ordered), "median_ms": percentile(0.5),
            "p95_ms": percentile(0.95),
            "max_ms": ordered[-1] * ns_per_tick / 1_000_000}


def _p010_fence_summary(events):
    """Report actual successful fence calls separately from deferred work."""
    result_counts = Counter(str(event.get("result", "missing")) for event in events)
    waits = [event["wait_ns"] for event in events
             if event.get("result") == "success" and event.get("calls", 0) > 0 and
             "wait_ns" in event]
    return {
        "p010_fence_event_count": len(events),
        "p010_fence_result_counts": dict(sorted(result_counts.items())),
        "p010_fence_wait_timed_event_count": len(waits),
        "p010_fence_wait_ms": _quantiles(waits) if waits else None,
    }


def _load_handoff_indexes(events):
    handoffs = defaultdict(list)
    completions = defaultdict(list)
    for event in events["writer_handoff"]:
        if event.get("proc") == "WindowServer":
            handoffs[event.get("sid"), event.get("writer")].append(event)
    for event in events["gpu_done"]:
        if event.get("proc") != "WindowServer":
            continue
        key = (event.get("session"), event.get("cb"), event.get("part"))
        completions[key].append(event)
    return handoffs, completions


def _writer_gpu_completion(copy_begin, handoffs, completions):
    sid, writer = copy_begin.get("sid"), copy_begin.get("writer")
    if not writer:
        return None, "writer_zero"
    matches = handoffs.get((sid, writer), [])
    if len(matches) != 1:
        return None, "handoff_missing" if not matches else "handoff_ambiguous"
    handoff, = matches
    if not all(field in handoff for field in ("session", "cb", "part", "submit_seq", "successor")):
        return None, "handoff_identity_incomplete"
    if handoff.get("pub") != 1 or handoff.get("closed") != 1:
        return None, "handoff_not_published_or_closed"
    if handoff.get("successor") != 0:
        return None, "writer_has_successor"
    key = (handoff.get("session"), handoff.get("cb"), handoff.get("part"))
    candidates = completions.get(key, [])
    if len(candidates) != 1:
        return None, "gpu_done_missing" if not candidates else "gpu_done_ambiguous"
    completion, = candidates
    if not all(field in completion for field in ("session", "cb", "part", "submit_seq", "ok", "result")):
        return None, "gpu_done_identity_incomplete"
    if completion.get("ok") != 1 or completion.get("result") != 0:
        return None, "gpu_done_not_successful"
    if ("submit_seq" not in completion or "submit_seq" not in handoff or
            completion["submit_seq"] != handoff["submit_seq"]):
        return None, "gpu_submit_sequence_mismatch"
    if completion["t"] > copy_begin["t"] or handoff["t"] > copy_begin["t"]:
        return None, "gpu_or_writer_handoff_after_copy_begin"
    return {"event": completion, "handoff": handoff}, "matched"


def _head_flip_index(events, kinds):
    indexed = {kind: defaultdict(list) for kind in kinds}
    for kind in kinds:
        for event in events[kind]:
            if event.get("head_space") != "kms":
                continue
            if "head" in event and (kind == "physical_vblank" or "flip" in event):
                indexed[kind][event.get("gpu"), event["head"], event.get("flip")].append(event)
    return indexed


def _endpoint_tuple(event):
    if any(field not in event for field in ENDPOINT_FIELDS):
        return None
    if event["head"] < 0 or event["flip"] <= 0 or event["sid"] <= 0 or event["pipe"] < 0:
        return None
    return tuple(event[field] for field in ENDPOINT_FIELDS)


def _validated_physical_pair(swaps, latches):
    if len(swaps) != 1 or len(latches) != 1:
        return None
    swap, latch = swaps[0], latches[0]
    if _endpoint_tuple(swap) is None or _endpoint_tuple(swap) != _endpoint_tuple(latch):
        return None
    if swap.get("gpu") != latch.get("gpu"):
        return None
    if swap["t"] > latch["t"]:
        return None
    return swap, latch


def _endpoint_identity(phase, gpu, head, begin):
    return (str(phase), gpu, head, begin["flip"], begin["sid"], begin["writer"], begin["pipe"])


def _source_identity(source):
    if not all(field in source for field in SOURCE_FIELDS):
        return None
    if not isinstance(source.get("scale"), int) or source["scale"] <= 0:
        return None
    return tuple(source[field] for field in SOURCE_FIELDS)


def _endpoint_from_witness(phase, witness, endpoint, source, count, evidence, checks):
    events = (endpoint.get("begin"), endpoint.get("check"),
              endpoint.get("swap"), endpoint.get("latch"))
    if any(not isinstance(event, dict) for event in events):
        return None
    identities = [_endpoint_tuple(event) for event in events]
    if not identities[0] or any(identity != identities[0] for identity in identities[1:]):
        return None
    if ((witness.get("head") is not None and witness["head"] != identities[0][0]) or
            (witness.get("flip") is not None and witness["flip"] != identities[0][1])):
        return None
    check = endpoint["check"]
    copy_end = check.get("copy_end")
    if (check.get("valid") != 1 or check.get("copy_begin") != endpoint["begin"].get("t") or
            not isinstance(copy_end, int) or endpoint["begin"]["t"] > copy_end or
            copy_end > endpoint["swap"]["t"] or
            endpoint["swap"]["t"] > endpoint["latch"]["t"]):
        return None
    if not isinstance(checks, dict) or not checks or not all(value is True for value in checks.values()):
        return None
    identity = (str(phase), None, *identities[0])
    if _source_identity(source) is None:
        return None
    return {"identity": identity, "source": dict(source), "source_count": count,
            "evidence": evidence}


def read_witnesses(paths):
    """Read validated single-flip evidence without projecting phase totals."""
    witnesses = defaultdict(list)
    for path in paths:
        data = json.loads(Path(path).read_text())
        rows = []
        if isinstance(data.get("phases"), list):
            for phase in data["phases"]:
                for witness in phase.get("sampled_witnesses", []):
                    endpoint = {
                        "begin": witness.get("copy", {}).get("begin"),
                        "check": witness.get("copy", {}).get("check"),
                        "swap": witness.get("physical_flip", {}).get("swap"),
                        "latch": witness.get("physical_flip", {}).get("latch"),
                    }
                    rows.append((phase.get("phase"), witness, endpoint,
                                 witness.get("pts_frame"),
                                 witness.get("reached_source_count_for_flip"),
                                 witness.get("checks")))
        elif isinstance(data.get("witness"), list):
            for witness in data["witness"]:
                endpoint = witness.get("copy_endpoint", {})
                rows.append((data.get("phase"), witness, endpoint,
                             witness.get("source"), None,
                             witness.get("production_checks")))
        for phase, witness, endpoint, source, count, checks in rows:
            if not isinstance(phase, (str, int)) or not isinstance(endpoint, dict):
                continue
            normalized = _endpoint_from_witness(
                phase, witness, endpoint, source, count, Path(path).name, checks)
            if normalized:
                witnesses[normalized["identity"]].append(normalized)
    return witnesses


def _merge_source_attribution(identity, exact_witnesses, trace_sources, allow_gpu_fallback=True):
    source_rows = {}
    explicit_counts = set()
    evidence = []
    complete_trace = False
    trace_conflict = False
    exact_key = identity
    if exact_key not in exact_witnesses and identity[1] is not None and allow_gpu_fallback:
        exact_key = (identity[0], None, *identity[2:])
    trace_key = identity
    if trace_key not in trace_sources and identity[1] is not None and allow_gpu_fallback:
        trace_key = (identity[0], None, *identity[2:])
    for row in exact_witnesses.get(exact_key, []):
        source = row["source"]
        source_rows[_source_identity(source)] = source
        if row["source_count"] is not None:
            explicit_counts.add(int(row["source_count"]))
        evidence.append(row["evidence"])
    trace_rows = trace_sources.get(trace_key, [])
    complete_rows = [row for row in trace_rows if row["complete"]]
    if complete_rows:
        complete_sets = {tuple(sorted(_source_identity(source) for source in row["sources"]))
                         for row in complete_rows}
        if len(complete_sets) != 1:
            trace_conflict = True
        else:
            complete_trace = True
            for row in complete_rows:
                for source in row["sources"]:
                    source_rows[_source_identity(source)] = source
                evidence.append(row["evidence"])
    elif trace_rows:
        for row in trace_rows:
            for source in row["sources"]:
                source_rows[_source_identity(source)] = source
            evidence.append(row["evidence"])

    sources = sorted(source_rows.values(), key=lambda source: tuple(source[field] for field in SOURCE_FIELDS))
    if trace_conflict:
        source_count = max(max(explicit_counts, default=0), len(sources)) or None
        status = "multi_source" if source_count and source_count > 1 else "unknown"
    elif complete_trace:
        source_count = len(sources)
        if explicit_counts and max(explicit_counts) != source_count:
            source_count = None
            status = "unknown"
        else:
            status = "multi_source" if source_count > 1 else "single_source_verified" if source_count == 1 else "unknown"
    elif len(sources) > 1 or any(count > 1 for count in explicit_counts):
        source_count = max(max(explicit_counts, default=0), len(sources))
        status = "multi_source"
    elif len(sources) == 1 and explicit_counts == {1}:
        source_count = 1
        status = "single_source_verified"
    elif sources:
        source_count = None
        status = "verified_source_multiplicity_unknown"
    else:
        source_count = None
        status = "unknown"

    pts = []
    for source in sources:
        item = {field: source[field] for field in SOURCE_FIELDS}
        item["pts_seconds"] = source["pts"] / source["scale"] if source["scale"] else None
        for field in ("sid", "seed"):
            if field in source:
                item[field] = source[field]
        pts.append(item)
    return {"status": status, "source_count": source_count,
            "verified_source_frames": pts, "evidence": sorted(set(evidence))}


def _phase_windows(events, reachability):
    if reachability:
        phases = json.loads(Path(reachability).read_text()).get("phases", [])
        return [{"phase": str(phase.get("phase", i + 1)),
                 "gate": phase.get("gate"), "source_data": phase}
                for i, phase in enumerate(phases) if phase.get("gate")]
    walls = [event["wall"] for rows in events.values() for event in rows]
    if not walls:
        return []
    return [{"phase": "capture", "gate": None, "source_data": None}]


def _select_phase_events(events, phase):
    if phase["gate"] is None:
        return events
    start, end = phase["gate"]
    return {kind: [event for event in events.get(kind, ()) if start <= event["wall"] < end]
            for kind in EVENTS}


def _valid_refresh(adjacent):
    if not adjacent:
        return None
    previous, following = adjacent
    return following["count"] == previous["count"] + 1 and following["t"] > previous["t"]


def _assign_vblank_epochs(events):
    """Partition callback ticks by framebuffer lifetime or a detected count reset."""
    grouped = defaultdict(list)
    for event in events["physical_vblank"]:
        if "head" in event and "count" in event:
            grouped[event.get("gpu"), event["head"]].append(event)

    for (gpu, head), rows in grouped.items():
        rows.sort(key=lambda row: (row["t"], row["count"]))
        segment = 0
        epoch_generation = 0
        previous_count = None
        previous_epoch = None
        previous_time = None
        first_row = True
        for row in rows:
            explicit_epoch = row.get("epoch")
            if first_row:
                first_row = False
            elif explicit_epoch != previous_epoch:
                epoch_generation += 1
                segment = 0
                previous_count = None
                previous_time = None
                previous_epoch = explicit_epoch
            elif previous_count is not None and (row["count"] <= previous_count or
                                                 row["t"] <= previous_time):
                # Old captures may not carry epoch. A regression is a new local segment,
                # not evidence that callback counts continued across the reset.
                segment += 1
            row["_vblank_epoch_key"] = (explicit_epoch, epoch_generation, segment)
            row["_vblank_epoch_basis"] = (
                "kernel_epoch" if explicit_epoch is not None and segment == 0 else
                "count_regression_segment" if segment else "derived_no_epoch")
            previous_count = row["count"]
            previous_time = row["t"]
            previous_epoch = explicit_epoch


def _hardware_vblank_rows(swaps, vblanks, ns_per_tick):
    grouped = defaultdict(list)
    for event in vblanks:
        grouped[event.get("_vblank_epoch_key")].append(event)
    ordered_groups = {}
    intervals = []
    for epoch_key, rows in grouped.items():
        ordered = sorted(rows, key=lambda event: (event["t"], event.get("count", -1)))
        ordered_groups[epoch_key] = (ordered, [event["t"] for event in ordered])
        intervals.extend(right["t"] - left["t"]
                         for left, right in zip(ordered, ordered[1:])
                         if right["count"] == left["count"] + 1 and right["t"] > left["t"])
    period = sorted(intervals)[len(intervals) // 2] if intervals else None
    results = {}
    for key, (swap, latch) in swaps.items():
        valid_epochs = []
        failures = []
        saw_tick_after_swap = False
        for epoch_key, (ordered, by_time) in ordered_groups.items():
            target_index = bisect_right(by_time, swap["t"])
            if target_index >= len(ordered):
                continue
            saw_tick_after_swap = True
            target = ordered[target_index]
            base = {"candidate_first_recorded_after_swap_count": target.get("count"),
                    "vblank_epoch": epoch_key,
                    "hard_deadline_status": "not_recorded"}
            if target_index == 0 or not _valid_refresh((ordered[target_index - 1], target)):
                failures.append({"status": "post_swap_callback_sequence_gap", **base})
                continue
            local_intervals = [right["t"] - left["t"]
                               for left, right in zip(ordered, ordered[1:])
                               if right["count"] == left["count"] + 1 and right["t"] > left["t"]]
            local_period = (sorted(local_intervals)[len(local_intervals) // 2]
                            if local_intervals else period)
            tolerance = max(500_000 / ns_per_tick,
                            local_period * 0.2 if local_period is not None else 0)
            latch_index = bisect_left(by_time, latch["t"])
            nearest_indices = [index for index in (latch_index - 1, latch_index)
                               if 0 <= index < len(ordered)]
            nearest = (min(nearest_indices,
                           key=lambda index: abs(ordered[index]["t"] - latch["t"]))
                       if nearest_indices else None)
            if nearest is None or abs(ordered[nearest]["t"] - latch["t"]) > tolerance:
                failures.append({"status": "latch_not_near_hardware_vblank",
                                 **base})
                continue
            observed = ordered[nearest]
            if observed["count"] < target["count"]:
                failures.append({"status": "latch_before_first_recorded_post_swap_callback",
                                 "first_recorded_after_swap_count": target["count"],
                                 "callback_near_latch_count": observed["count"],
                                 "vblank_epoch": epoch_key,
                                 "hard_deadline_status": "not_recorded"})
                continue
            intervening = ordered[target_index:nearest + 1]
            if any(right["count"] != left["count"] + 1
                   for left, right in zip(intervening, intervening[1:])):
                failures.append({"status": "vblank_trace_gap_after_first_post_swap_callback",
                                 "first_recorded_after_swap_count": target["count"],
                                 "callback_near_latch_count": observed["count"],
                                 "vblank_epoch": epoch_key,
                                 "hard_deadline_status": "not_recorded"})
                continue
            valid_epochs.append((epoch_key, target, observed, latch))
        if len(valid_epochs) > 1:
            results[key] = {"status": "vblank_epoch_ambiguous",
                            "candidate_epochs": [candidate[0] for candidate in valid_epochs],
                            "hard_deadline_status": "not_recorded"}
            continue
        if not valid_epochs:
            if failures:
                results[key] = failures[0]
            else:
                results[key] = {"status": "no_hardware_vblank_after_swap"
                                if not saw_tick_after_swap else "vblank_epoch_unmatched",
                                "hard_deadline_status": "not_recorded"}
            continue
        epoch_key, target, observed, _ = valid_epochs[0]
        results[key] = {
            "status": "matched_hardware_vblank_callbacks",
            "first_recorded_callback_after_swap_count": target["count"],
            "callback_near_observed_latch_count": observed["count"],
            "callback_count_delta_after_first_post_swap": observed["count"] - target["count"],
            "later_recorded_callback_count_proxy": observed["count"] - target["count"],
            "vblank_epoch": epoch_key,
            "vblank_epoch_basis": target.get("_vblank_epoch_basis"),
            "hard_deadline_status": "not_recorded_first_post_swap_callback_is_a_proxy",
            "latch_to_callback_ms": round((latch["t"] - observed["t"]) * ns_per_tick / 1e6, 3),
        }
    return results, period, intervals


def _resolve_inputs(input_path, reachability_path, witness_paths):
    input_path = Path(input_path)
    if input_path.is_dir():
        raw = input_path / "capture" / "frames.log"
        default_reach = input_path / "capture" / "dual-head-verified-reachability.json"
        witness_roots = (input_path / "capture", input_path)
    else:
        raw = input_path
        default_reach = raw.parent / "dual-head-verified-reachability.json"
        witness_roots = (raw.parent, raw.parent.parent)
    if reachability_path is None and default_reach.is_file():
        reachability_path = default_reach
    witnesses = [Path(path) for path in (witness_paths or [])]
    for root in witness_roots:
        for name in ("fragment-bound-midpoint-witness.json", "witness-checked.json"):
            candidate = root / name
            if candidate.is_file() and candidate not in witnesses:
                witnesses.append(candidate)
    return raw, Path(reachability_path) if reachability_path else None, witnesses


def _host_timebase():
    if sys.platform != "darwin":
        raise ValueError("provide --timebase NUM/DEN for captures on this host")

    class TimebaseInfo(ctypes.Structure):
        _fields_ = [("numer", ctypes.c_uint32), ("denom", ctypes.c_uint32)]

    info = TimebaseInfo()
    library = ctypes.CDLL("/usr/lib/libSystem.B.dylib")
    status = library.mach_timebase_info(ctypes.byref(info))
    if status != 0 or not info.numer or not info.denom:
        raise ValueError("could not query this host's mach timebase; provide --timebase NUM/DEN")
    return info.numer / info.denom, "current_host_mach_timebase_assumes_capture_was_recorded_here"


def _parse_timebase(value):
    try:
        numerator, denominator = (int(part) for part in value.split("/", 1))
    except (ValueError, TypeError) as error:
        raise argparse.ArgumentTypeError("expected NUM/DEN, such as 1/1") from error
    if numerator <= 0 or denominator <= 0:
        raise argparse.ArgumentTypeError("timebase numerator and denominator must be positive")
    return numerator / denominator


def _read_timebase(reachability, override):
    if override:
        return override, "explicit_cli_value"
    if reachability:
        data = json.loads(Path(reachability).read_text())
        timebase = data.get("timebase", {})
        if timebase.get("numer", 0) > 0 and timebase.get("denom", 0) > 0:
            return timebase["numer"] / timebase["denom"], "capture_reachability_metadata"
    return _host_timebase()


def _read_trace_sources(path, swap_phase_index, unique_gpu_by_head):
    index = defaultdict(list)
    if not path:
        return index
    with Path(path).open() as stream:
        for line_number, line in enumerate(stream, 1):
            if not line.strip():
                continue
            row = json.loads(line)
            swaps = row.get("swap", [])
            if len(swaps) != 1:
                continue
            swap = swaps[0]
            endpoint = _endpoint_tuple(swap)
            if endpoint is None or swap.get("head_space") != "kms":
                continue
            gpu = swap.get("gpu")
            if gpu is None:
                gpu = unique_gpu_by_head.get(endpoint[0])
            phase = swap_phase_index.get((gpu, *endpoint, swap.get("t")))
            if phase is None:
                continue
            sources = {}
            for path_row in row.get("paths", []):
                source = path_row.get("source", {})
                identity = _source_identity(source)
                if identity:
                    sources[identity] = source
            key = (phase, gpu, *endpoint)
            index[key].append({"sources": list(sources.values()),
                               "complete": (row.get("status") == "linked" and
                                            row.get("gaps") == [] and
                                            isinstance(row.get("paths"), list)),
                               "evidence": "metal_frame_trace.jsonl",
                               "line": line_number})
    return index


def analyze_capture(input_path, refresh_rates, timebase_override=None,
                    reachability_path=None, witness_paths=None, trace_jsonl=None):
    raw_path, reachability_path, witness_paths = _resolve_inputs(
        input_path, reachability_path, witness_paths)
    events = read_records(raw_path)
    ns_per_tick, timebase_source = _read_timebase(reachability_path, timebase_override)
    phases = _phase_windows(events, reachability_path)
    if not phases:
        raise ValueError("no NMFRAME events found")
    exact_witnesses = read_witnesses(witness_paths)
    handoffs, completions = _load_handoff_indexes(events)
    endpoint_gpus_by_head = defaultdict(set)
    for kind in ("copy_begin", "copy_check", "swap", "latch", "physical_vblank"):
        for event in events[kind]:
            if "head" in event and event.get("gpu") is not None:
                endpoint_gpus_by_head[event["head"]].add(event["gpu"])
    unique_gpu_by_head = {head: next(iter(gpus)) for head, gpus in endpoint_gpus_by_head.items()
                          if len(gpus) == 1}
    ambiguous_gpu_heads = {head for head, gpus in endpoint_gpus_by_head.items() if len(gpus) > 1}
    for kind in ("copy_begin", "copy_check", "swap", "latch", "physical_vblank"):
        for event in events[kind]:
            if "gpu" not in event and event.get("head") in unique_gpu_by_head:
                event["gpu"] = unique_gpu_by_head[event["head"]]
    _assign_vblank_epochs(events)

    swap_phase_index = {}
    for phase in phases:
        phase_name = str(phase["phase"])
        selected = _select_phase_events(events, phase)
        for swap in selected["swap"]:
            endpoint = _endpoint_tuple(swap)
            if endpoint:
                swap_phase_index[(swap.get("gpu"), *endpoint, swap["t"])] = phase_name
    source_index = _read_trace_sources(trace_jsonl, swap_phase_index, unique_gpu_by_head)

    output = {
        "clock": {"source": "mach_absolute_time", "nanoseconds_per_tick": ns_per_tick,
                  "timebase_source": timebase_source},
        "latch_semantics": "latch.t is an observed KMS latch record. It does not carry the requested target-vblank timestamp.",
        "refresh_estimate_semantics": "A supplied panel rate compares swap.t with observed latch.t and estimates over-period intervals. It is not a recorded target-vblank deadline.",
        "hardware_callback_semantics": "physical_vblank source=hw records an interrupt-callback observation. Callback counts are scoped to traced framebuffer epochs and do not encode a requested target-vblank deadline.",
        "p010_upload_event_count": len(events["p010_upload"]),
        "phases": [],
    }
    output.update(_p010_fence_summary(events["p010_fence"]))
    for phase in phases:
        phase_name = str(phase["phase"])
        selected = _select_phase_events(events, phase)
        event_kinds = ("copy_begin", "copy_check", "swap", "latch", "physical_vblank")
        indexed = _head_flip_index(selected, event_kinds)
        head_groups = sorted({(gpu, head) for kind in event_kinds[:-1]
                              for gpu, head, _ in indexed[kind]})
        aggregate_head_ids = {head for _, head in head_groups}
        aggregate_gpu_ids = {gpu for gpu, _ in head_groups}
        aggregate_head_mapping_known = (
            len(aggregate_gpu_ids) <= 1 and
            aggregate_head_ids == set(range(len(aggregate_head_ids))))
        phase_result = {"phase": phase_name, "gate": phase.get("gate"), "heads": []}

        for gpu, head in head_groups:
            swap_keys = {key for key in indexed["swap"] if key[:2] == (gpu, head)}
            latch_keys = {key for key in indexed["latch"] if key[:2] == (gpu, head)}
            paired = {}
            if not (gpu is None and head in ambiguous_gpu_heads):
                for key in sorted(swap_keys & latch_keys):
                    pair = _validated_physical_pair(indexed["swap"][key], indexed["latch"][key])
                    if pair:
                        paired[key] = pair
            hw_vblanks = [event for event in selected["physical_vblank"]
                          if event.get("head") == head and event.get("gpu") == gpu and event.get("source") == "hw"
                          and "count" in event]
            timer_ticks = [event for event in selected["physical_vblank"]
                           if event.get("head") == head and event.get("gpu") == gpu and event.get("source") == "timer"]
            vblank_by_key, hw_period_ticks, hw_intervals = _hardware_vblank_rows(
                paired, hw_vblanks, ns_per_tick) if hw_vblanks else ({}, None, [])

            valid_rows = []
            incomplete = 0
            gpu_status = Counter()
            gpu_done_to_copy = []
            copy_end_to_swap = []
            swap_to_latch = []
            copy_to_latch = []
            exact_witness_rows = []
            refresh_hz = refresh_rates.get((gpu, head), refresh_rates.get((None, head)))
            panel_period_ticks = (1_000_000_000 / refresh_hz / ns_per_tick
                                  if refresh_hz and not (gpu is None and head in ambiguous_gpu_heads)
                                  else None)
            estimated_over_period = []
            later_callback_rows = []
            hw_unmatched = 0
            copy_begin_event_count = sum(len(rows) for event_key, rows in indexed["copy_begin"].items()
                                         if event_key[:2] == (gpu, head))
            copy_check_event_count = sum(len(rows) for event_key, rows in indexed["copy_check"].items()
                                         if event_key[:2] == (gpu, head))
            writer_zero = sum(row.get("writer") == 0
                              for event_key, rows in indexed["copy_begin"].items()
                              if event_key[:2] == (gpu, head) for row in rows)
            swap_event_count = sum(len(rows) for event_key, rows in indexed["swap"].items()
                                   if event_key[:2] == (gpu, head))
            latch_event_count = sum(len(rows) for event_key, rows in indexed["latch"].items()
                                    if event_key[:2] == (gpu, head))
            paired_copy_begin_key_count = sum(len(indexed["copy_begin"].get(event_key, [])) == 1
                                              for event_key in paired)
            paired_copy_check_key_count = sum(len(indexed["copy_check"].get(event_key, [])) == 1
                                              for event_key in paired)

            for key, (swap, latch) in paired.items():
                begin_rows = indexed["copy_begin"].get(key, [])
                check_rows = indexed["copy_check"].get(key, [])
                if len(begin_rows) != 1 or len(check_rows) != 1:
                    incomplete += 1
                    continue
                begin, check = begin_rows[0], check_rows[0]
                identity = _endpoint_tuple(begin)
                if (identity is None or _endpoint_tuple(check) != identity or
                        begin.get("gpu") != gpu or check.get("gpu") != gpu or
                        identity != _endpoint_tuple(swap) or identity != _endpoint_tuple(latch) or
                        check.get("valid") != 1):
                    incomplete += 1
                    continue
                check_end = int(check.get("copy_end", check["t"]))
                begin_tick, swap_tick, latch_tick = begin["t"], swap["t"], latch["t"]
                if (check.get("copy_begin") is None or int(check["copy_begin"]) != begin_tick or
                        begin_tick > check_end or check_end > check["t"] or check_end > swap_tick):
                    incomplete += 1
                    continue
                completion, gpu_status_name = _writer_gpu_completion(
                    begin, handoffs, completions)
                gpu_status[gpu_status_name] += 1
                completion_event = completion["event"] if completion else None
                handoff = completion["handoff"] if completion else None
                writer_gap = ((begin_tick - completion_event["t"]) * ns_per_tick
                              if completion_event else None)
                if writer_gap is not None:
                    gpu_done_to_copy.append(writer_gap)
                copy_swap_gap = (swap_tick - check_end) * ns_per_tick
                copy_end_to_swap.append(copy_swap_gap)
                swap_latch_ns = (latch_tick - swap_tick) * ns_per_tick
                swap_to_latch.append(swap_latch_ns)
                copy_to_latch.append((latch_tick - begin_tick) * ns_per_tick)

                vblank_link = vblank_by_key.get(key)
                if hw_vblanks:
                    if vblank_link and vblank_link.get("status") == "matched_hardware_vblank_callbacks":
                        missed = vblank_link["later_recorded_callback_count_proxy"]
                        if missed > 0:
                            later_callback_rows.append(key)
                    else:
                        hw_unmatched += 1
                elif panel_period_ticks and swap_latch_ns / ns_per_tick > panel_period_ticks:
                    estimated_over_period.append(key)

                row_identity = _endpoint_identity(phase_name, gpu, head, begin)
                if gpu is None and head in ambiguous_gpu_heads:
                    attribution = {"status": "unknown", "source_count": None,
                                   "verified_source_frames": [], "evidence": []}
                else:
                    attribution = _merge_source_attribution(
                        row_identity, exact_witnesses, source_index,
                        allow_gpu_fallback=head not in ambiguous_gpu_heads)
                if attribution["status"] != "unknown":
                    exact_witness_rows.append({
                        "phase": phase_name, "head": head, "gpu_id": gpu,
                        "flip": key[2], "sid": begin["sid"], "writer": begin["writer"],
                        "pipe": begin["pipe"], "pts_attribution": attribution,
                        "writer_gpu_done_tick": completion_event["t"] if completion_event else None,
                        "writer_gpu_done_to_copy_begin_ms":
                            round(writer_gap / 1e6, 3) if writer_gap is not None else None,
                        "swap_tick": swap_tick, "observed_latch_tick": latch_tick,
                        "swap_to_observed_latch_ms": round(swap_latch_ns / 1e6, 3),
                        "vblank_relation": vblank_link,
                    })

                valid_rows.append({
                    "phase": phase_name, "head": head, "gpu_id": gpu,
                    "flip": key[2], "sid": begin["sid"],
                    "writer": begin["writer"], "pipe": begin["pipe"],
                    "windowserver_session": handoff.get("session") if handoff else None,
                    "writer_gpu_done_status": gpu_status_name,
                    "writer_gpu_done_tick": completion_event["t"] if completion_event else None,
                    "writer_gpu_done_to_copy_begin_ms":
                        round(writer_gap / 1e6, 3) if writer_gap is not None else None,
                    "copy_begin_tick": begin_tick,
                    "copy_end_tick": check_end,
                    "swap_tick": swap_tick,
                    "observed_latch_tick": latch_tick,
                    "copy_end_to_swap_ms": round(copy_swap_gap / 1e6, 3),
                    "swap_to_observed_latch_ms": round(swap_latch_ns / 1e6, 3),
                    "vblank_relation": vblank_link,
                    "pts_attribution": attribution,
                })

            period_ms = hw_period_ticks * ns_per_tick / 1e6 if hw_period_ticks else None
            if hw_vblanks:
                late_keys = set(later_callback_rows)
                late_basis = "hardware_vblank_callback_count_proxy_no_target_deadline_recorded"
            elif panel_period_ticks:
                late_keys = set(estimated_over_period)
                late_basis = ("supplied_panel_rate_estimate_with_timer_observations"
                              if timer_ticks else "supplied_panel_rate_estimate")
            elif timer_ticks:
                late_keys = set()
                late_basis = "timer_vblank_events_only_no_physical_deadline_claim"
            else:
                late_keys = set()
                late_basis = "unavailable"

            for row in valid_rows:
                row["late_basis"] = late_basis
                row["hard_deadline_status"] = "not_recorded"
                row["late_classification"] = (
                    "late_by_callback_count_proxy" if (gpu, head, row["flip"]) in late_keys
                    and hw_vblanks else
                    "over_panel_period_estimate" if (gpu, head, row["flip"]) in late_keys
                    else "not_marked_late")
            for row in exact_witness_rows:
                row["late_basis"] = late_basis
                row["hard_deadline_status"] = "not_recorded"
                row["late_classification"] = (
                    "late_by_callback_count_proxy" if (gpu, head, row["flip"]) in late_keys
                    and hw_vblanks else
                    "over_panel_period_estimate" if (gpu, head, row["flip"]) in late_keys
                    else "not_marked_late")

            late_rows = [row for row in valid_rows if (gpu, head, row["flip"]) in late_keys]
            late_rows.sort(key=lambda row: row["swap_to_observed_latch_ms"], reverse=True)
            late_rows = list(late_rows)

            hw_counts = Counter(event.get("source", "unknown") for event in selected["physical_vblank"]
                                if event.get("head") == head and event.get("gpu") == gpu)
            source_data = phase.get("source_data") or {}
            pts_counts = source_data.get("flips_with_verified_vt_pts_by_head")
            distinct_counts = source_data.get("distinct_verified_pts_frames_by_head")
            aggregate_pts = None
            if (aggregate_head_mapping_known and pts_counts and distinct_counts and
                    head < len(pts_counts) and head < len(distinct_counts)
                    and not (gpu is None and head in ambiguous_gpu_heads)):
                aggregate_pts = {
                    "verified_source_pts_flips": pts_counts[head],
                    "distinct_verified_pts_frames": distinct_counts[head],
                    "head_mapping": "contiguous zero-based KMS head ID",
                    "scope": "phase aggregate only; no per-flip attribution is inferred from it",
                }
            phase_result["heads"].append({
                "head": head,
                "gpu_id": gpu,
                "gpu_join_status": ("ambiguous_missing_endpoint_gpu"
                                    if gpu is None and head in ambiguous_gpu_heads
                                    else "legacy_endpoint_has_no_gpu_field" if gpu is None
                                    else "gpu_identity_available"),
                "physical_swap_event_count": sum(len(rows) for key, rows in indexed["swap"].items()
                                                  if key[:2] == (gpu, head)),
                "physical_latch_event_count": sum(len(rows) for key, rows in indexed["latch"].items()
                                                   if key[:2] == (gpu, head)),
                "unpaired_or_conflicting_swap_event_count": swap_event_count - len(paired),
                "unpaired_or_conflicting_latch_event_count": latch_event_count - len(paired),
                "paired_physical_flip_count": len(paired),
                "copy_begin_event_count": copy_begin_event_count,
                "copy_check_event_count": copy_check_event_count,
                "copy_begin_events_in_unique_paired_groups": paired_copy_begin_key_count,
                "copy_check_events_in_unique_paired_groups": paired_copy_check_key_count,
                "copy_begin_event_count_unmatched_or_ambiguous":
                    copy_begin_event_count - paired_copy_begin_key_count,
                "copy_check_event_count_unmatched_or_ambiguous":
                    copy_check_event_count - paired_copy_check_key_count,
                "valid_copy_check_count": len(valid_rows),
                "incomplete_or_conflicting_copy_evidence_count": incomplete,
                "writer_zero_copy_begin_event_count": writer_zero,
                "late_basis": late_basis,
                "supplied_refresh_hz": refresh_hz,
                "observed_hardware_vblank_event_count": hw_counts.get("hw", 0),
                "timer_vblank_event_count": hw_counts.get("timer", 0),
                "vblank_observation_counts": dict(Counter(
                    event.get("observation", "unknown") for event in selected["physical_vblank"]
                    if event.get("head") == head and event.get("gpu") == gpu)),
                "vblank_epoch_count": len({event.get("_vblank_epoch_key")
                                            for event in hw_vblanks}),
                "hardware_vblank_callback_median_interval_ms": round(period_ms, 6) if period_ms else None,
                "hardware_vblank_callback_interval_stats": _quantiles(hw_intervals, ns_per_tick),
                "hardware_vblank_matched_flip_count":
                    sum((row.get("vblank_relation") or {}).get("status") == "matched_hardware_vblank_callbacks"
                        for row in valid_rows) if hw_vblanks else None,
                "hardware_vblank_unmatched_flip_count": hw_unmatched if hw_vblanks else None,
                "later_recorded_callback_flip_count_proxy": len(later_callback_rows) if hw_vblanks else None,
                "later_recorded_callback_count_delta_proxy":
                    sum(valid_rows_by_key["vblank_relation"]["later_recorded_callback_count_proxy"]
                        for valid_rows_by_key in valid_rows
                        if valid_rows_by_key.get("vblank_relation", {}).get("status") == "matched_hardware_vblank_callbacks")
                    if hw_vblanks else None,
                "estimated_over_panel_period_flip_count":
                    len(estimated_over_period) if not hw_vblanks and panel_period_ticks else None,
                "estimated_over_panel_period_fraction":
                    round(len(estimated_over_period) / len(valid_rows), 4)
                    if not hw_vblanks and panel_period_ticks and valid_rows else None,
                "estimated_over_panel_period_denominator_count":
                    len(valid_rows) if not hw_vblanks and panel_period_ticks else None,
                "late_row_count": len(late_rows),
                "observed_swap_to_latch": _quantiles(swap_to_latch, ns_per_tick),
                "copy_begin_to_observed_latch": _quantiles(copy_to_latch, ns_per_tick),
                "copy_end_to_swap": _quantiles(copy_end_to_swap, ns_per_tick),
                "writer_gpu_done_to_copy_begin": _quantiles(gpu_done_to_copy, ns_per_tick),
                "writer_gpu_done_status_counts": dict(sorted(gpu_status.items())),
                "source_attribution_counts": dict(Counter(row["pts_attribution"]["status"]
                                                           for row in valid_rows)),
                "exact_witness_rows": exact_witness_rows,
                "late_rows": late_rows,
                "phase_pts_aggregate": aggregate_pts,
            })
        phase_result["p010_upload_routes"] = dict(Counter(
            event.get("route", "missing") for event in selected["p010_upload"]))
        phase_result.update(_p010_fence_summary(selected["p010_fence"]))
        output["phases"].append(phase_result)
    return output


def _refresh(value):
    try:
        group, hz = value.split("=", 1)
        if ":" in group:
            gpu, head = (int(part) for part in group.split(":", 1))
        else:
            gpu, head = None, int(group)
        hz = float(hz)
    except ValueError as error:
        raise argparse.ArgumentTypeError("expected HEAD=HZ or GPU:HEAD=HZ, such as 0=60") from error
    if head < 0 or gpu is not None and gpu < 0 or not math.isfinite(hz) or hz <= 0:
        raise argparse.ArgumentTypeError("GPU and head must be nonnegative and Hz must be positive")
    return (gpu, head), hz


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("input", type=Path, help="frames.log or a postboot capture directory")
    parser.add_argument("--head-refresh", action="append", type=_refresh, default=[],
                        metavar="[GPU:]HEAD=HZ", help="verified panel rate for fallback estimates")
    parser.add_argument("--timebase", type=_parse_timebase, metavar="NUM/DEN",
                        help="capture-host mach timebase; required for cross-host raw logs")
    parser.add_argument("--reachability", type=Path,
                        help="optional phase gates and aggregate PTS validator output")
    parser.add_argument("--witness", action="append", type=Path, default=[],
                        help="optional exact single-flip witness JSON, repeatable")
    parser.add_argument("--trace-jsonl", type=Path,
                        help="optional complete metal_frame_trace.py endpoint output")
    parser.add_argument("--output", type=Path, help="write JSON to this path instead of stdout")
    args = parser.parse_args(argv)
    if len(dict(args.head_refresh)) != len(args.head_refresh):
        parser.error("each head may be specified only once")
    report = analyze_capture(args.input, dict(args.head_refresh), args.timebase,
                             args.reachability, args.witness, args.trace_jsonl)
    rendered = json.dumps(report, indent=2) + "\n"
    if args.output:
        args.output.write_text(rendered)
    else:
        sys.stdout.write(rendered)


if __name__ == "__main__":
    main()
