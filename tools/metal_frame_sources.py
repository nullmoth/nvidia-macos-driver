"""Resolve a PTS observation to one exact IOSurface generation.

This module deliberately does not walk Metal lineage. It decides only whether
an input `(sid, seed, plane)` is itself a uniquely observed media source or is
ambiguous with a producer. Callers can recurse through a unique producer when
the returned source is ``None`` and ``gaps`` is empty.
"""

from collections import defaultdict


def _part_id(event):
    return event["pid"], event["session"], event["cb"], event["part"]


def _source_identity(source):
    return tuple(source.get(key) for key in (
        "pid", "sid", "seed", "session", "frame", "pts", "scale", "epoch", "origin"))


def _unique_events(events, identity):
    """Drop duplicated log copies while retaining distinct observations."""
    found = {}
    for event in events:
        key = identity(event)
        found.setdefault(key, event)
    return list(found.values())


def resolve_sources(sources_for_sid_seed, producers_for_sid_seed, *, sid, seed, plane, bound,
                    sources_for_sid=(), writes_for_sid=(), completions=None):
    """Return ``(unique_source_or_none, gaps)`` for one input edge.

    Source records are parsed ``source`` events. Producer records are parsed
    ``write`` events for the requested sid, seed, and plane. ``sources_for_sid``
    and ``writes_for_sid`` include the rest of that surface's history, so an
    observed overwrite before the consumer bind cannot be hidden by filtering
    to the requested seed. ``completions`` maps ``(pid, session, cb, part)`` to
    parsed ``gpu_done`` events.

    A source and producer may describe the same generation only for the probe
    boundary: exactly one producer part in the same PID must have published
    the generation and completed successfully before the PTS observation. Its
    producer session may differ from the AVAssetReader observation session.
    With no source observation, a unique producer is left for the caller to
    trace, including across process boundaries.
    """
    completions = completions or {}
    matching_sources = [s for s in sources_for_sid_seed
                        if s.get("sid") == sid and s.get("seed") == seed]
    exact_sources = [s for s in matching_sources if s.get("t", bound + 1) <= bound]
    exact_sources = _unique_events(exact_sources,
                                   lambda s: (*_source_identity(s), s.get("t")))
    exact_writes = [w for w in producers_for_sid_seed
                    if (w.get("sid") == sid and w.get("seed") == seed and
                        w.get("plane") == plane and w.get("t", bound + 1) <= bound)]

    # A generation must have at most one distinct GPU producer part. Multiple
    # draw records within that command-buffer part are one producer.
    write_parts = defaultdict(list)
    for write in exact_writes:
        write_parts[_part_id(write)].append(write)
    if len(write_parts) > 1:
        return None, {"ambiguous_surface_generation"}
    if len({part[0] for part in write_parts}) > 1:
        return None, {"ambiguous_surface_generation"}

    if not exact_sources:
        if matching_sources:
            return None, {"invalid_pts_or_source_order"}
        if not exact_writes:
            return None, {"input_generation_unobserved"}
        # A single producer is not itself a PTS source. Its caller may recurse
        # through its inputs, even when its consumer is in another process.
        return None, set()

    if len(exact_sources) != 1:
        return None, {"ambiguous_surface_generation"}
    source = exact_sources[0]
    if (source.get("pid", 0) <= 0 or source.get("session", 0) <= 0 or
            source.get("frame", -1) < 0 or source.get("scale", 0) <= 0 or
            source.get("t", bound + 1) > bound):
        return None, {"invalid_pts_or_source_order"}

    # Reject another observed sample on this IOSurface before the consumer
    # bind. Same PTS is not enough: frame and seek-session identity matter.
    source_id = _source_identity(source)
    for observed in sources_for_sid:
        observed_t = observed.get("t", bound + 1)
        if (observed.get("sid") != sid or observed_t < source["t"] or
                observed_t > bound):
            continue
        if _source_identity(observed) != source_id:
            return None, {"source_surface_reused_before_read"}

    # A later write to this plane means the observed pixels may have been
    # replaced before the edge sampled them. The exact probe converter part is
    # earlier than its source observation and is checked separately below.
    for write in writes_for_sid:
        if (write.get("sid") == sid and write.get("plane") == plane and
                source.get("t", bound + 1) <= write.get("t", -1) <= bound):
            return None, {"source_surface_overwritten_before_read"}

    if not exact_writes:
        return source, set()

    # The sole exception to source+producer ambiguity is the real probe's
    # converter: it publishes this same IOSurface generation, then AVAssetReader
    # observes the PTS in the same process (but a different session).
    part, writes = next(iter(write_parts.items()))
    if any(w.get("pid") != source["pid"] for w in writes):
        return None, {"ambiguous_surface_generation"}
    published = [w for w in writes if w.get("pub") == 1]
    if not published or any(w.get("pub") not in (0, 1) for w in writes):
        return None, {"ambiguous_surface_generation"}
    published_tick = max(w.get("t", bound + 1) for w in published)
    for write in writes_for_sid:
        if (write.get("sid") != sid or write.get("plane") != plane or
                not published_tick <= write.get("t", -1) <= source["t"]):
            continue
        if _part_id(write) != part or write.get("seed") != seed:
            return None, {"source_surface_overwritten_before_read"}
    # Conflicting completion payloads at the same timestamp are not duplicate
    # evidence; only exact repeated records from merged log streams collapse.
    done = _unique_events(completions.get(part, ()), lambda e: tuple(sorted(e.items())))
    if len(done) != 1:
        return None, {"ambiguous_surface_generation"}
    completion = done[0]
    successful = completion.get("ok") == 1
    if "result" in completion:
        successful &= completion["result"] == 0
    if "submitted" in completion:
        successful &= completion["submitted"] in (1, True)
    if "vkq" in completion:
        successful &= completion["vkq"] == 1

    # If queue submission identifiers are supplied, they must tie completion
    # to every published output. A completion-only sequence cannot prove that.
    done_seq = completion.get("submit_seq")
    write_seqs = {w.get("submit_seq") for w in published if "submit_seq" in w}
    completion_deferred = (("pub" in completion and completion["pub"] != 1) or
                           ("pending" in completion and completion["pending"] != 0))
    if any("vkq" in w and w["vkq"] != 1 for w in writes):
        successful = False
    if any("submitted" in w and w["submitted"] != 1 for w in published):
        successful = False
    if done_seq is not None and (not write_seqs or write_seqs != {done_seq}):
        successful = False
    if write_seqs and (done_seq is None or write_seqs != {done_seq} or
                       any("submit_seq" not in w for w in published) or
                       0 in write_seqs):
        successful = False
    if completion_deferred and (done_seq is None or done_seq == 0 or
                                write_seqs != {done_seq} or
                                any("submit_seq" not in w for w in published)):
        successful = False

    if (not successful or
            any(w.get("t", bound + 1) > source["t"] for w in published) or
            completion.get("t", bound + 1) > source["t"]):
        return None, {"ambiguous_surface_generation"}
    return source, set()
