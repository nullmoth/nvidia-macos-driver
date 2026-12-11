#!/usr/bin/env python3
"""Summarize observed P010 upload fence waits from one boot's NMFRAME log."""
import argparse
import fileinput
import json
from collections import Counter, defaultdict


def summarize(lines, pid=None):
    groups = defaultdict(list)
    seen = set()
    for number, line in enumerate(lines, 1):
        _, marker, tail = line.partition("NMFRAME ")
        if not marker or "event=p010_fence" not in tail:
            continue
        fields = dict(word.split("=", 1) for word in tail.split() if "=" in word)
        if fields.get("event") != "p010_fence":
            continue
        try:
            tick, process, sid, seed, calls, wait = (
                int(fields[key], 0) for key in ("t", "pid", "sid", "seed", "calls", "wait_ns")
            )
            route, plane, result = (fields[key] for key in ("route", "plane", "result"))
            if plane not in ("y", "uv", "pair") or not route or not result:
                raise ValueError("invalid route, plane or result")
            if min(tick, process, sid, seed, calls, wait) < 0 or (not calls and (wait or result == "success")):
                raise ValueError("inconsistent wait or call count")
        except (KeyError, ValueError) as exc:
            raise ValueError(f"invalid p010_fence on line {number}: {exc}") from exc
        if pid is not None and process != pid:
            continue
        record = tuple(sorted(fields.items()))
        if record in seen:
            continue
        seen.add(record)
        groups[route, plane].append((result, calls, wait))

    rows = []
    for (route, plane), samples in sorted(groups.items()):
        waits = sorted(wait for result, _, wait in samples if result == "success")
        count = len(waits)
        rows.append({
            "route": route,
            "plane": plane,
            "results": dict(sorted(Counter(result for result, _, _ in samples).items())),
            "fence_calls": sum(calls for _, calls, _ in samples),
            "successful_waits": count,
            "success_total_ns": sum(waits),
            "success_p50_ns": waits[(count * 50 + 99) // 100 - 1] if count else None,
            "success_p95_ns": waits[(count * 95 + 99) // 100 - 1] if count else None,
            "success_max_ns": waits[-1] if count else None,
        })
    return {"successful_waits": sum(row["successful_waits"] for row in rows), "groups": rows}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("logs", nargs="*", help="log stream/show files (default: stdin)")
    parser.add_argument("--pid", type=int, help="restrict to one process")
    args = parser.parse_args()
    try:
        with fileinput.input(files=args.logs if args.logs else ("-",)) as lines:
            print(json.dumps(summarize(lines, args.pid), indent=2))
    except (OSError, ValueError) as exc:
        parser.exit(1, f"{parser.prog}: {exc}\n")


if __name__ == "__main__":
    main()
