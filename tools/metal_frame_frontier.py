#!/usr/bin/env python3
"""Fast static topology report for one gated NMFRAME capture.

This locates missing read/producer edges above real KMS swap+latch inputs. It
never proves a PTS-to-frame link; use metal_frame_trace.py for that proof.
"""
import argparse
from collections import Counter, defaultdict, deque
from datetime import datetime
import json
from pathlib import Path
import re
import sys
from metal_frame_trace import records

WALL = re.compile(r"^(\d{4}-\d\d-\d\d \d\d:\d\d:\d\d(?:\.\d+)?)")
PAIRS = re.compile(r"([A-Za-z_][A-Za-z_0-9]*)=([^\s]+)")


def _raw(line):
    _, sep, tail = line.partition("NMFRAME ")
    if not sep:
        return None, {}
    pairs = dict(PAIRS.findall(tail))
    kind = pairs.get("event")
    if not kind and tail.startswith("surface_info "):
        kind, pairs = "surface_info", dict(PAIRS.findall(tail[13:]))
    return kind, pairs


def _node(e, side):
    sid, tex = int(e.get(side, 0) or 0), int(e.get(side + "_tex", 0) or 0)
    pid, session = int(e.get("pid", 0)), int(e.get("session", 0))
    if sid and tex:
        return f"ambiguous:pid={pid}/session={session}/sid={sid}/tex={tex}/cb={e.get('cb', 0)}/draw={e.get('draw', 0)}/{side}"
    if sid:
        return f"sid:{sid}"
    if tex:
        return f"tex:pid={pid}/session={session}/id={tex}"
    return f"unknown:pid={pid}/session={session}/cb={e.get('cb', 0)}/draw={e.get('draw', 0)}/{side}"


def _walk(starts, graph):
    seen, queue = set(starts), deque(starts)
    while queue:
        for node in graph.get(queue.popleft(), ()):
            if node not in seen:
                seen.add(node)
                queue.append(node)
    return seen


def _parse(lines, start, end):
    events, info, seen, selected = [], defaultdict(list), set(), 0
    for number, line in enumerate(lines, 1):
        if start:
            stamp = WALL.match(line)
            if not stamp or not start <= datetime.fromisoformat(stamp.group(1)) < end:
                continue
        selected += 1
        kind, pairs = _raw(line)
        if not kind:
            continue
        if kind == "surface_info":
            fields = ("pid", "session", "cb", "sid", "plane", "width", "height", "planes")
            if any(key not in pairs for key in fields) or "format" not in pairs:
                raise ValueError(f"malformed surface_info on gated line {number}")
            meta = {key: int(pairs[key], 0) for key in fields}
            meta["format"] = pairs["format"]
            key = tuple(meta[name] for name in ("pid", "session", "cb", "sid", "plane"))
            if meta not in info[key]:
                info[key].append(meta)
            continue
        parsed = next(records([line]), None)
        if not parsed:
            continue
        event_kind, event = parsed
        event.update(_kind=event_kind, proc=pairs.get("proc", ""))
        key = (event_kind, tuple(sorted(event.items())))
        if key not in seen:
            seen.add(key)
            events.append(event)
    return events, info, selected


def analyze(lines, *, source_pid, origin, head, gate_start=None, gate_end=None):
    start = datetime.fromisoformat(gate_start) if gate_start else None
    end = datetime.fromisoformat(gate_end) if gate_end else None
    if (start is None) != (end is None) or (start and end and end <= start):
        raise ValueError("gate start/end must be supplied as an increasing pair")
    events, info, selected = _parse(lines, start, end)
    edges = [e for e in events if e["_kind"] == "edge"]
    sources, writers, exact = defaultdict(set), defaultdict(list), defaultdict(set)
    for e in events:
        if e["_kind"] == "source" and e["pid"] == source_pid and e.get("origin", "vt") == origin:
            sources[e["sid"]].add(e["seed"])
        elif e["_kind"] == "write":
            node = f"sid:{e['sid']}" if e["sid"] and not e.get("tex", 0) else (
                f"tex:pid={e['pid']}/session={e['session']}/id={e['tex']}"
                if not e["sid"] and e.get("tex", 0) else None)
            if node:
                writers[node].append(e)
                exact[(node, e.get("seed", 0), e.get("plane", 0))].add(
                    (e["pid"], e["session"], e["cb"], e["part"]))

    forward, reverse, incoming = defaultdict(list), defaultdict(list), defaultdict(list)
    compositor, ambiguous = Counter(), 0
    for e in edges:
        src, dst = _node(e, "src"), _node(e, "dst")
        ambiguous += src.startswith("ambiguous:") or dst.startswith("ambiguous:")
        row = dict(e, src_node=src, dst_node=dst)
        forward[src].append(dst); reverse[dst].append(src); incoming[dst].append(row)
        if e["proc"] == "WindowServer" and e["dst"] > 0:
            compositor[e["dst"]] += 1

    swaps, latches = defaultdict(list), defaultdict(list)
    for e in events:
        if e["_kind"] in ("swap", "latch") and e.get("head_space") == "kms" and e["head"] == head:
            (swaps if e["_kind"] == "swap" else latches)[(e["head"], e["flip"])].append(e)
    paired, ambiguous_cookie, reversed_cookie = [], 0, 0
    for cookie in swaps.keys() & latches.keys():
        ss, ll = swaps[cookie], latches[cookie]
        if len(ss) != 1 or len(ll) != 1:
            ambiguous_cookie += 1
        elif (ss[0]["sid"], ss[0]["writer"]) != (ll[0]["sid"], ll[0]["writer"]):
            ambiguous_cookie += 1
        elif ll[0]["t"] <= ss[0]["t"]:
            reversed_cookie += 1
        else:
            paired.append((cookie[0], cookie[1], ss[0]["sid"], ss[0]["writer"]))
    paired.sort()
    root_nodes = {f"sid:{item[2]}" for item in paired}
    source_nodes = {f"sid:{sid}" for sid in sources}
    source_reachable, head_upstream = _walk(source_nodes, forward), _walk(root_nodes, reverse)

    def summarize(dst):
        groups = {}
        for e in incoming.get(dst, ()):
            key = (e["src_node"], e.get("role", ""), e.get("dstrole", ""),
                   e.get("srcplane", 0), e.get("dstplane", 0))
            row = groups.setdefault(key, {"input": key[0], "role": key[1], "destination_role": key[2],
                                           "source_plane": key[3], "destination_plane": key[4],
                                           "draw_operations": Counter(), "writer_states": Counter(),
                                           "read_edge_count": 0, "seeds": set(), "metadata": set()})
            row["read_edge_count"] += 1
            row["draw_operations"][e.get("drawkind", "unknown")] += 1
            row["writer_states"][e.get("srcw_state", "unavailable")] += 1
            row["seeds"].add(e.get("srcseed", 0))
            sid = int(e.get("src", 0) or 0)
            mkey = (e["pid"], e["session"], e["cb"], sid, int(e.get("srcplane", 0)))
            if sid and mkey in info:
                row["metadata"].add(mkey)
        out = []
        for row in groups.values():
            seeds = sorted(row.pop("seeds"))
            ops = dict(sorted(row.pop("draw_operations").items()))
            states, metas = dict(sorted(row.pop("writer_states").items())), row.pop("metadata")
            node = row["input"]
            missing = [seed for seed in seeds if not exact.get((node, seed, row["source_plane"]))]
            described = [info[key][0] for key in sorted(metas) if len(info[key]) == 1]
            conflicts = [key for key in metas if len(info[key]) > 1]
            row.update(draw_operations=ops, distinct_source_seed_count=len(seeds),
                       unproduced_source_seeds=missing,
                       source_writer_state_counts=states,
                       recorded_incoming_edge_count_for_input=len(incoming.get(node, ())),
                       recorded_writer_event_count_for_input=len(writers.get(node, ())),
                       surface_info_same_consuming_cb=described if missing else [],
                       surface_info_conflict_count=len(conflicts))
            out.append(row)
        return sorted(out, key=lambda row: (-row["read_edge_count"], row["input"], row["role"]))

    latch_roots = Counter(item[2] for item in paired)
    latch_inputs = [{"input_surface": f"sid:{sid}", "paired_flip_count": count,
                     "direct_inputs": summarize(f"sid:{sid}")} for sid, count in latch_roots.most_common()]
    compositor_summary = [{"destination": f"sid:{sid}", "read_edge_count": count,
                           "connected_to_selected_head_upstream": f"sid:{sid}" in head_upstream,
                           "inputs": summarize(f"sid:{sid}")}
                          for sid, count in compositor.most_common(12)]
    return {
        "interpretation": "static surface topology only; no confirmed PTS-to-frame or PTS-to-latch link",
        "capture": {"source_pid": source_pid, "origin": origin, "head": head,
                    "gate_start_inclusive": gate_start, "gate_end_exclusive": gate_end,
                    "gated_line_count": selected, "deduplicated_event_count": len(events),
                    "recorded_read_edge_count": len(edges), "surface_info_record_count": sum(map(len, info.values())),
                    "surface_info_conflict_key_count": sum(len(rows) > 1 for rows in info.values()),
                    "typed_private_edge_count": sum(bool(e.get("src_tex") or e.get("dst_tex")) for e in edges),
                    "ambiguous_sid_texture_edge_count": ambiguous},
        "source_surfaces": [{"surface": f"sid:{sid}", "distinct_seed_count": len(seeds)}
                            for sid, seeds in sorted(sources.items())],
        "paired_actual_swap_latch_count": len(paired),
        "ambiguous_swap_latch_cookie_count": ambiguous_cookie,
        "reversed_swap_latch_cookie_count": reversed_cookie,
        "latch_input_surfaces": latch_inputs,
        "static_source_graph_intersections": sorted(source_reachable & head_upstream),
        "windowserver_compositor_destinations_top12": compositor_summary,
        "scope": {"surface_info": "exact pid/session/cb/sid/plane only",
                  "private_textures": "src_tex/dst_tex scoped by pid/session; conflicting SID+texture is isolated"},
        "limits": ["SID reachability ignores generation timing and is not PTS evidence.",
                   "Unlogged blits, direct-surface scanout, or CoreAnimation overlays remain possible.",
                   "Use metal_frame_trace.py for strict frame attribution."],
    }


def main(argv=None):
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--raw", required=True, type=Path); p.add_argument("--source-pid", required=True, type=int)
    p.add_argument("--origin", required=True); p.add_argument("--head", required=True, type=int)
    p.add_argument("--gate-start"); p.add_argument("--gate-end"); p.add_argument("--output", type=Path)
    args = p.parse_args(argv)
    try:
        with args.raw.open(encoding="utf-8", errors="replace") as stream:
            report = analyze(stream, source_pid=args.source_pid, origin=args.origin, head=args.head,
                             gate_start=args.gate_start, gate_end=args.gate_end)
    except (OSError, ValueError) as error:
        print(f"metal_frame_frontier: {error}", file=sys.stderr); return 2
    text = json.dumps(report, indent=2, sort_keys=True) + "\n"
    if args.output:
        args.output.parent.mkdir(parents=True, exist_ok=True); args.output.write_text(text, encoding="utf-8")
    else:
        sys.stdout.write(text)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
