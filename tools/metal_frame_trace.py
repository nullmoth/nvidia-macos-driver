#!/usr/bin/env python3
"""Join NMFRAME records from one boot. Read macOS log stream/show text on stdin."""
import argparse
from collections import defaultdict
import json
import sys
from metal_frame_sources import resolve_sources
from metal_frame_private_handoff import private_cross_cb_writer


def part_id(event):
    return (event["pid"], event["session"], event["cb"], event["part"])


# Required fields remain compatible with the original trace. New attribution data
# is parsed when present; old captures never gain submit-order or copy-begin proof
# from nearby wall-clock timestamps.
FIELDS = {
    "source": "t pid session frame sid seed pts scale epoch",
    "edge": "t pid session cb part draw src srcseed srcplane dst dstplane",
    "write": "t pid session cb part draw sid seed plane pub writer",
    "gpu_done": "t pid session cb part ok",
    "tex_invalidate": "t pid session cb part draw tex",
    "tex_read_check": "t pid session cb part tex tex_gen valid submit_seq vkq",
    "mark": "t pid session cb sid writer",
    "writer_handoff": "t pid session cb part sid seed plane writer request submit_seq pub closed successor members",
    "writer_check": "t sid writer flip valid",
    "copy_begin": "t head sid writer flip",
    "copy": "t sid writer",
    "copy_check": "t head sid writer flip valid",
    "swap": "t head flip sid writer",
    "latch": "t head flip sid writer",
}

OPTIONAL_FIELDS = {
    "source": "origin",
    "edge": "vkq srcw_cb srcw_part srcw_seed srcw_matches srcw_state src_tex src_tex_draw src_tex_gen src_tex_cb src_tex_part src_tex_writer_draw dst_tex dst_tex_gen access",
    "write": "vkq submit_seq submitted tex tex_gen phase stage full",
    "gpu_done": "result pub pending submitted vkq submit_seq",
    "tex_invalidate": "tex_gen global reason",
    "writer_check": "pipe kmshead head_space",
    "copy_begin": "route head_space op copy_begin pipe",
    "copy": "route head_space op phase dst begin copy_begin copy_end queued writer0 ready writer_ready source_ready pipe kmshead head flip src trace_version gpu_ready selection select check mapped_kmshead kmshead_source fbindex",
    "copy_check": "route head_space op copy_begin copy_end pipe",
    "mark": "group handoff seed part submit_seq request",
    "writer_handoff": "queue backing publish_begin publish_return",
    "swap": "head_space pipe",
    "latch": "head_space pipe",
}

STRING_FIELDS = {
    "origin", "role", "drawkind", "dstrole", "srcw_state", "head_space",
    "route", "phase", "stage", "reason", "access", "dst", "identity", "src", "queue", "backing", "selection", "kmshead_source",
}


def _resource_type(event, side):
    """Return the explicitly typed resource on an edge or write endpoint."""
    sid = event.get(side, 0)
    tex = event.get("tex" if side == "sid" else f"{side}_tex", 0)
    if sid > 0 and not tex:
        return "iosurface"
    if sid == 0 and tex > 0:
        return "private_texture"
    if sid == 0 and tex == 0:
        return "unknown_private"
    return "ambiguous_resource"


def _resource_key(event, side):
    """Resource key for a graph node; private IDs are process-session scoped."""
    kind = _resource_type(event, side)
    if kind == "iosurface":
        return event[side]
    if kind == "private_texture":
        tex = event.get("tex" if side == "sid" else f"{side}_tex", 0)
        generation = event.get("tex_gen" if side == "sid" else f"{side}_tex_gen", 0)
        return ("private_texture", event["pid"], event["session"], tex, generation)
    return (kind, event.get("pid", 0), event.get("session", 0))


def _edge_node(event):
    return (part_id(event), event["draw"], _resource_key(event, "dst"), event["dstplane"])


def _write_node(event):
    return (part_id(event), event["draw"], _resource_key(event, "sid"), event["plane"])


def _private_token(pid, session, tex):
    return pid, session, tex


def records(lines):
    for lineno, line in enumerate(lines, 1):
        _, separator, tail = line.partition("NMFRAME ")
        if not separator:
            continue
        pairs = dict(field.split("=", 1) for field in tail.split() if "=" in field)
        kind = pairs.get("event")
        if kind not in FIELDS:
            continue
        try:
            event = {key: int(pairs[key], 0) for key in FIELDS[kind].split()}
            for key in OPTIONAL_FIELDS.get(kind, "").split():
                if key in pairs:
                    if key in STRING_FIELDS:
                        event[key] = pairs[key]
                    elif key == "op":
                        try:
                            event[key] = int(pairs[key], 0)
                        except ValueError:
                            event[key] = pairs[key]
                    else:
                        event[key] = int(pairs[key], 0)
        except (KeyError, ValueError) as error:
            raise ValueError(f"invalid {kind} record on line {lineno}: {error}") from error
        if kind == "source":
            event.setdefault("origin", "vt")
        if kind in ("edge", "write"):
            event["role"] = pairs.get("srcrole", "") if kind == "edge" else pairs.get("role", "")
            event["drawkind"] = pairs.get("drawkind", "unknown")
        if kind == "edge":
            event["dstrole"] = pairs.get("dstrole", "")
        if kind == "copy":
            # An old route=buffered record came from NVRMFB and its head was KMS.
            # New aperture copies say dst=active_aperture/head_space=pipe explicitly.
            if "head_space" not in event and event.get("route") == "buffered":
                event["head_space"] = "kms"
            if "head_space" not in event:
                event["head_space"] = "pipe" if event.get("dst") == "active_aperture" else "unknown"
            # Legacy accelerator copy: head was a pipe slot and flip was only
            # an operation cookie. Never feed it into the physical flip table.
            if event.get("head_space") == "pipe" and "pipe" not in event and "head" in event:
                event["pipe"] = event["head"]
            if event.get("head_space") == "pipe" and "op" not in event and "flip" in event:
                event["op"] = event["flip"]
        if kind in ("copy_begin", "copy_check"):
            if "head_space" not in event and event.get("route") == "buffered":
                event["head_space"] = "kms"
            if "head_space" not in event:
                event["head_space"] = "unknown"
        if kind == "writer_check":
            # Before the explicit pipe field, `head` was the NVAccel fFB slot.
            if "pipe" not in event and "head" in pairs:
                event["pipe"] = int(pairs["head"], 0)
            event.setdefault("head_space", "pipe")
        if kind in ("swap", "latch"):
            event.setdefault("head_space", "kms")
        yield kind, event


def unique_events(events, identity):
    """Collapse duplicate logstream copies while preserving real conflicts."""
    return {identity(event): event for event in events}.values()


class Capture:
    def __init__(self, lines, origin=None):
        self.sources = defaultdict(list)
        self.sources_by_sid = defaultdict(list)
        self.writes_by_sid = defaultdict(list)
        self.versions = defaultdict(list)
        self.outputs = defaultdict(list)
        self.inputs = defaultdict(list)
        self.completed = defaultdict(list)
        self.private_writes = defaultdict(list)
        self.private_writes_by_id = defaultdict(list)
        self.private_destination_edges = defaultdict(list)
        self.private_invalidations = defaultdict(list)
        self.private_read_checks = defaultdict(list)
        self.private_unknown_parts = set()
        self.marks = defaultdict(list)
        self.writer_handoffs = defaultdict(list)
        self.checks = defaultdict(list)
        self.copies = []
        self.buffered_copies = defaultdict(list)
        self.copy_begins = defaultdict(list)
        self.copy_checks = defaultdict(list)
        self.flips = defaultdict(lambda: {"swap": [], "latch": []})
        seen = set()
        event_order = 0
        for kind, event in records(lines):
            key = (kind, tuple(sorted(event.items())))
            if key in seen:  # IOLog/kprintf or duplicated input files.
                continue
            seen.add(key)
            event_order += 1
            if kind == "source":
                if origin is None or event["origin"] == origin:
                    self.sources[event["sid"], event["seed"]].append(event)
                    self.sources_by_sid[event["sid"]].append(event)
            elif kind == "edge":
                self.inputs[_edge_node(event)].append((event, event_order))
                source_type = _resource_type(event, "src")
                destination_type = _resource_type(event, "dst")
                owner_part = part_id(event)
                # An untracked read is a gap for that particular lineage, but
                # it cannot have written over a known private generation.
                # Untracked destinations are different: they may be writes to
                # an unidentifiable private resource and must fail closed for
                # the owning command-buffer part.
                if destination_type in ("unknown_private", "ambiguous_resource"):
                    self.private_unknown_parts.add(owner_part)
                if destination_type == "private_texture":
                    token = _private_token(event["pid"], event["session"], event["dst_tex"])
                    self.private_destination_edges[token].append((event, event_order))
                    if event.get("dst_tex_gen", 0) <= 0:
                        self.private_unknown_parts.add(owner_part)
            elif kind == "write":
                self.outputs[(event["pid"], event["session"], event["cb"])].append(event)
                resource_type = _resource_type(event, "sid")
                if resource_type == "iosurface":
                    self.writes_by_sid[event["sid"]].append(event)
                    self.versions[event["sid"], event["seed"], event["plane"]].append(event)
                elif resource_type == "private_texture":
                    token = _private_token(event["pid"], event["session"], event["tex"])
                    indexed = (event, event_order)
                    self.private_writes[token].append(indexed)
                    self.private_writes_by_id[event["tex"]].append((token, *indexed))
                    if event.get("tex_gen", 0) <= 0:
                        self.private_unknown_parts.add(part_id(event))
                else:
                    self.private_unknown_parts.add(part_id(event))
            elif kind == "gpu_done":
                self.completed[part_id(event)].append(event)
            elif kind == "tex_invalidate":
                token = _private_token(event["pid"], event["session"], event["tex"])
                if event["tex"] > 0:
                    self.private_invalidations[token].append((event, event_order))
                else:
                    self.private_unknown_parts.add(part_id(event))
            elif kind == "tex_read_check":
                key = (event["pid"], event["session"], event["cb"],
                       event["part"], event["tex"])
                self.private_read_checks[key].append(event)
            elif kind == "mark":
                self.marks[event["sid"], event["writer"]].append(event)
            elif kind == "writer_handoff":
                self.writer_handoffs[event["sid"], event["writer"]].append(event)
            elif kind == "writer_check":
                self.checks[event["flip"]].append(event)
            elif kind == "copy":
                self.copies.append(event)
                if event.get("route") == "buffered" and event.get("head_space") == "kms":
                    self.buffered_copies[event["head"], event.get("flip")].append(event)
            elif kind == "copy_begin":
                self.copy_begins[event["head"], event["flip"]].append(event)
            elif kind == "copy_check":
                self.copy_checks[event["head"], event["flip"]].append(event)
            else:
                if event["head_space"] == "kms":
                    self.flips[event["head"], event["flip"]][kind].append(event)

    def _resolve_source(self, sid, seed, plane, bound):
        return resolve_sources(
            self.sources.get((sid, seed), ()), self.versions.get((sid, seed, plane), ()),
            sid=sid, seed=seed, plane=plane, bound=bound,
            sources_for_sid=self.sources_by_sid.get(sid, ()),
            writes_for_sid=self.writes_by_sid.get(sid, ()), completions=self.completed)

    @staticmethod
    def _completed_ok(done):
        if len(done) != 1:
            return False, "missing_or_conflicting_gpu_completion"
        item = done[0]
        if item["ok"] != 1 or item.get("result", 0) != 0:
            return False, "failed_gpu_completion"
        if item.get("submitted", 1) != 1:
            return False, "gpu_submit_not_accepted"
        if "vkq" in item and (item["vkq"] != 1 or item.get("submit_seq", 0) <= 0):
            return False, "gpu_submit_order_unavailable"
        return True, ""

    @staticmethod
    def _private_write_error(write):
        if write.get("phase") != "encode" and write.get("stage") != "encoded":
            return "private_resource_write_phase_unproven"
        if (write.get("sid") != 0 or write.get("tex", 0) <= 0
                or write.get("tex_gen", 0) <= 0
                or write.get("plane") != 0 or write.get("seed") != 0
                or write.get("pub") != 0 or write.get("submit_seq") != 0
                or write.get("submitted") != 0):
            return "private_resource_write_identity_invalid"
        return ""

    @staticmethod
    def _private_gpu_done_ok(completion):
        return (completion.get("ok") == 1 and completion.get("result") == 0
                and completion.get("submitted") == 1 and completion.get("vkq") == 1
                and completion.get("submit_seq", 0) > 0)

    def _private_source_writer(self, read, completion):
        """Resolve one explicit same-part private producer reference.

        `src_tex_draw` is a producer credential supplied by the trace hook. We
        never choose a writer by timestamp, last bind, or a bare texture ID.
        Private texture IDs are scoped to one PID/session and cannot cross a
        command-buffer part without a separate synchronization proof.
        """
        tex = read.get("src_tex", 0)
        producer_draw = read.get("src_tex_draw", 0)
        token = _private_token(read["pid"], read["session"], tex)
        owner_part = part_id(read)
        if tex <= 0:
            return None, "private_resource_identity_unobserved"
        if owner_part in self.private_unknown_parts:
            return None, "private_resource_part_incomplete"
        if read.get("access") != "bound":
            return None, "private_resource_binding_unverified"
        if read.get("srcplane") != 0 or read.get("srcseed") != 0:
            return None, "private_resource_identity_invalid"
        if read.get("src_tex_gen", 0) <= 0:
            return None, "private_resource_generation_unobserved"
        if not self._private_gpu_done_ok(completion):
            return None, "private_resource_submission_unproven"

        producer_cb = read.get("src_tex_cb", 0)
        producer_part = read.get("src_tex_part")
        writer_draw = read.get("src_tex_writer_draw", 0)
        if producer_cb <= 0:
            return None, "private_resource_writer_cb_unobserved"
        if producer_cb != read["cb"]:
            return private_cross_cb_writer(self, read, completion)
        if producer_draw <= 0:
            return None, "private_resource_writer_draw_unobserved"
        if producer_part is None or producer_part != read["part"]:
            return None, "private_resource_cross_part_dependency"
        if writer_draw <= 0 or writer_draw != producer_draw:
            return None, "private_resource_writer_draw_mismatch"

        writes = self.private_writes.get(token, ())
        cross_part = [write for write, _ in writes if part_id(write) != owner_part]
        cross_part_edges = [edge for edge, _ in self.private_destination_edges.get(token, ())
                            if part_id(edge) != owner_part]
        if cross_part or cross_part_edges:
            return None, "private_resource_cross_part_dependency"
        same_generation = [(write, order) for write, order in writes
                           if (part_id(write) == owner_part
                               and write.get("tex_gen") == read["src_tex_gen"])]
        if len(same_generation) > 1:
            return None, "private_resource_writer_ambiguous"
        same_draw = [(write, order) for write, order in writes
                     if part_id(write) == owner_part and write["draw"] == producer_draw]
        if len(same_draw) > 1:
            return None, "private_resource_writer_ambiguous"
        exact = [(write, order) for write, order in same_draw
                 if write.get("tex_gen") == read["src_tex_gen"]]
        if not exact:
            if not writes and self.private_writes_by_id.get(tex):
                return None, "private_resource_cross_process_dependency"
            if any(part_id(write) == owner_part and write["draw"] == producer_draw
                   for write, _ in writes):
                return None, "private_resource_generation_mismatch"
            return None, "private_resource_writer_unobserved"
        write, _ = exact[0]
        if producer_draw >= read["draw"]:
            return None, "private_resource_not_written_before_read"
        error = self._private_write_error(write)
        if error:
            return None, error
        if any(candidate["draw"] > producer_draw and candidate["draw"] <= read["draw"]
               for candidate, _ in writes):
            return None, "private_resource_overwritten_before_read"
        if any(edge["draw"] > producer_draw and edge["draw"] <= read["draw"]
               for edge, _ in self.private_destination_edges.get(token, ())):
            return None, "private_resource_overwritten_before_read"
        for invalidation, _ in self.private_invalidations.get(token, ()):
            if part_id(invalidation) != owner_part:
                return None, "private_resource_invalidated_or_cross_part"
            if invalidation["draw"] <= read["draw"]:
                return None, "private_resource_invalidated"
        return write, ""

    def _part_writes(self, pid, session, cb, part, sid, pending_seed, plane):
        """Join each registered draw to its final published draw/version."""
        writes = [w for w in self.outputs.get((pid, session, cb), ())
                  if w["part"] == part and w["sid"] == sid and w["plane"] == plane]
        by_draw = defaultdict(lambda: {0: [], 1: []})
        for write in writes:
            if write["pub"] in (0, 1):
                by_draw[write["draw"]][write["pub"]].append(write)
        joined = []
        for draw, pair in by_draw.items():
            pending = [w for w in pair[0] if w["seed"] == pending_seed]
            published = pair[1]
            if pending or published or pair[0]:
                if len(pending) != 1 or len(published) != 1:
                    return None
                joined.append((pending[0], published[0]))
        published_seeds = {published["seed"] for _, published in joined}
        if len(published_seeds) > 1:
            return None
        return joined

    def _pending_source_writer(self, read):
        sid, seed, plane = read["src"], read["srcseed"], read["srcplane"]
        pid, session = read["pid"], read["session"]
        cb, part = read.get("srcw_cb"), read.get("srcw_part")
        writer_seed = read.get("srcw_seed")
        matches, state, vkq = (read.get("srcw_matches"), read.get("srcw_state"),
                               read.get("vkq"))
        if state == "seed_changed":
            return None, "source_generation_changed_during_bind"
        if state == "pending_ambiguous" or (state == "pending_exact" and matches != 1):
            return None, "ambiguous_pending_source_writer"
        if state == "unobserved":
            return None, "source_writer_unobserved"
        if state != "pending_exact" or vkq != 1 or not cb or part is None or writer_seed != seed:
            return None, "invalid_pending_source_writer_identity"
        writes = self._part_writes(pid, session, cb, part, sid, writer_seed, plane)
        if writes is None or not writes:
            return None, "pending_source_writer_not_unique"
        w = writes[0][1]
        if w["pid"] != pid or w["session"] != session:
            return None, "cross_process_source_writer_binding"
        done = self.completed.get(part_id(w), ())
        ok, reason = self._completed_ok(done)
        if not ok:
            return None, reason
        completion = done[0]
        seqs = set()
        for pending, published in writes:
            if (pending.get("vkq") != 1 or pending.get("submit_seq", 0) <= 0
                    or published.get("vkq") != 1
                    or published.get("submit_seq") != pending["submit_seq"]):
                return None, "producer_submission_identity_mismatch"
            seqs.add(pending["submit_seq"])
        if len(seqs) != 1 or completion.get("submit_seq") not in seqs:
            return None, "producer_submission_identity_mismatch"
        return (writes, completion), ""

    def _queue_order(self, producer_done, consumer_done):
        if "submit_seq" not in producer_done or "submit_seq" not in consumer_done:
            return False
        return (producer_done.get("vkq") == consumer_done.get("vkq") == 1
                and producer_done["submit_seq"] > 0
                and consumer_done["submit_seq"] > producer_done["submit_seq"])

    def _intervening_write(self, sid, plane, producer, consumer_done):
        """A later write to the same IOSurface generation invalidates the join."""
        first = self.completed.get(part_id(producer), ())
        if len(first) != 1 or "submit_seq" not in first[0] or "submit_seq" not in consumer_done:
            return False
        low, high = first[0]["submit_seq"], consumer_done["submit_seq"]
        for candidate in self.writes_by_sid.get(sid, ()):
            if (candidate["plane"] != plane or candidate["pid"] != producer["pid"]
                    or candidate["session"] != producer["session"] or part_id(candidate) == part_id(producer)):
                continue
            seq = candidate.get("submit_seq", 0)
            if low < seq < high:
                return True
        return False

    def lineage(self, writes, deadline, visited):
        paths, gaps = [], set()
        for write in writes:
            part = part_id(write)
            node = _write_node(write)
            destination_type = _resource_type(write, "sid")
            if destination_type == "unknown_private":
                gaps.add("private_resource_identity_unobserved")
                continue
            if destination_type == "ambiguous_resource":
                gaps.add("private_resource_identity_ambiguous")
                continue
            if node in visited or len(visited) >= 32:
                gaps.add("cyclic_or_deep_dependency")
                continue
            done = self.completed.get(part, ())
            ok, reason = self._completed_ok(done)
            if not ok:
                gaps.add(reason)
                continue
            completion = done[0]
            if write["t"] > deadline or completion["t"] > deadline:
                gaps.add("gpu_completion_after_copy_begin")
                continue
            if destination_type == "private_texture":
                error = self._private_write_error(write)
                if error:
                    gaps.add(error)
                    continue
                if not self._private_gpu_done_ok(completion):
                    gaps.add("private_resource_submission_unproven")
                    continue
            elif "submit_seq" in write and write["submit_seq"] != completion.get("submit_seq"):
                gaps.add("producer_submission_identity_mismatch")
                continue
            reads = self.inputs.get(node, ())
            if not reads:
                gaps.add("no_recorded_input")
            for read, _ in sorted(reads, key=lambda item: item[1]):
                if len(paths) >= 256:
                    return paths, gaps | {"path_limit"}
                source_type = _resource_type(read, "src")
                sid, seed, plane, bound = (read["src"], read["srcseed"],
                                           read["srcplane"], read["t"])
                if source_type == "unknown_private":
                    gaps.add("private_resource_identity_unobserved")
                    continue
                if source_type == "ambiguous_resource":
                    gaps.add("private_resource_identity_ambiguous")
                    continue
                if bound > completion["t"]:
                    gaps.add("invalid_input_or_bind_after_completion")
                    continue
                hop = dict(write, src=sid, srcseed=seed, srcplane=plane, bound=bound,
                           srcrole=read.get("role", ""), dstrole=read.get("dstrole", ""),
                           gpu_done=completion["t"], submit_seq=completion.get("submit_seq"),
                           src_resource_type=source_type, dst_resource_type=destination_type,
                           src_access=read.get("access", "unknown"))
                if source_type == "private_texture":
                    hop.update(src_tex=read.get("src_tex", 0),
                               src_tex_gen=read.get("src_tex_gen", 0),
                               src_tex_draw=read.get("src_tex_draw", 0),
                               src_tex_cb=read.get("src_tex_cb", 0),
                               src_tex_part=read.get("src_tex_part"),
                               src_tex_writer_draw=read.get("src_tex_writer_draw", 0))
                    producer, error = self._private_source_writer(read, completion)
                    if error:
                        gaps.add(error)
                        continue
                    if destination_type == "private_texture":
                        hop.update(dst_tex=write.get("tex", 0),
                                   dst_tex_gen=write.get("tex_gen", 0))
                    else:
                        hop["dst_sid"] = write["sid"]
                    upstream, missing = self.lineage(
                        [producer], completion["t"], visited | {node})
                    remaining = 256 - len(paths)
                    paths.extend({**path, "metal": path["metal"] + [hop]}
                                 for path in upstream[:remaining])
                    gaps.update(missing)
                    if len(upstream) > remaining:
                        gaps.add("path_limit")
                    continue

                hop["src_sid"] = sid
                if destination_type == "private_texture":
                    hop.update(dst_tex=write.get("tex", 0),
                               dst_tex_gen=write.get("tex_gen", 0))
                else:
                    hop["dst_sid"] = write["sid"]
                srcw_state = read.get("srcw_state")
                if srcw_state in ("seed_changed", "pending_ambiguous"):
                    gaps.add("source_generation_changed_during_bind" if srcw_state == "seed_changed"
                             else "ambiguous_pending_source_writer")
                    continue
                source, source_gaps = self._resolve_source(sid, seed, plane, bound)
                if srcw_state == "pending_exact":
                    if source_gaps - {"input_generation_unobserved"}:
                        gaps.update(source_gaps)
                        continue
                    resolved, error = self._pending_source_writer(read)
                    if error:
                        gaps.add(error)
                        continue
                    pairs, producer_done = resolved
                    draws = [published for _, published in pairs]
                    producer = draws[0]
                    if (read["pid"], read["session"]) != (producer["pid"], producer["session"]):
                        gaps.add("cross_process_source_writer_binding")
                        continue
                    if not self._queue_order(producer_done, completion):
                        gaps.add("submission_order_unobserved_or_invalid")
                        continue
                    if self._intervening_write(sid, plane, producer, completion):
                        gaps.add("source_surface_rewritten_before_consumer")
                        continue
                    # A sample observed before this producer wrote the surface describes
                    # older pixels. Follow the proven producer even when the seed matches.
                    if (source and source["origin"] == "probe" and source["pid"] == producer["pid"]
                            and producer_done["t"] <= source["t"]
                            and all(d["seed"] == seed and d["t"] <= source["t"] for d in draws)):
                        paths.append({"source": source, "metal": [hop]})
                        continue
                    # A pending writer can land after CPU binding. Its actual submission on
                    # the consumer's VkQueue, successful fence and publication prove this hop.
                    upstream_deadline = completion["t"]
                else:
                    if source_gaps:
                        gaps.update(source_gaps)
                        continue
                    if source:
                        paths.append({"source": source, "metal": [hop]})
                        continue
                    # An already published drawable crosses into WindowServer by
                    # IOSurface ID/plane/seed and publication before the bind.
                    draws = [w for w in self.versions.get((sid, seed, plane), ())
                             if w["pub"] == 1 and w["t"] <= bound]
                    producers = {part_id(w) for w in draws}
                    if len(producers) != 1:
                        gaps.add("ambiguous_surface_generation" if producers else "input_generation_unobserved")
                        continue
                    first_publish = min(w["t"] for w in draws)
                    if any(w["plane"] == plane and part_id(w) not in producers
                           and first_publish <= w["t"] <= bound for w in self.writes_by_sid.get(sid, ())):
                        gaps.add("source_surface_rewritten_before_consumer")
                        continue
                    upstream_deadline = bound
                upstream, missing = self.lineage(draws, upstream_deadline, visited | {node})
                remaining = 256 - len(paths)
                paths.extend({**path, "metal": path["metal"] + [hop]} for path in upstream[:remaining])
                gaps.update(missing)
                if len(upstream) > remaining:
                    gaps.add("path_limit")
        return paths, gaps

    def _group_handoff_for_mark(self, sid, writer, mark, consume_time):
        if mark.get("group", 0) != 1:
            return None, "group_writer_mark_missing_or_invalid"
        if "handoff" in mark and mark["handoff"] != 1:
            return None, "group_writer_mark_not_handed_off"
        handoffs = list(unique_events(
            self.writer_handoffs.get((sid, writer), ()),
            lambda event: tuple(sorted(event.items()))))
        if len(handoffs) != 1:
            return None, "missing_or_conflicting_writer_handoff"
        handoff = handoffs[0]
        publish_begin = handoff.get("publish_begin", 0)
        publish_return = handoff.get("publish_return", handoff.get("t", 0))
        if (handoff.get("sid") != sid or handoff.get("writer") != writer
                or handoff.get("plane") != 0 or handoff.get("pub") != 1
                or handoff.get("closed") != 1 or handoff.get("successor") != 0
                or handoff.get("request", 0) <= 0 or handoff.get("submit_seq", 0) <= 0
                or handoff.get("members", 0) <= 0 or handoff.get("seed", 0) <= 0
                or handoff.get("part", -1) < 0 or publish_begin <= 0 or publish_return < publish_begin
                or handoff.get("t", 0) < publish_return
                or not handoff.get("queue") or handoff["queue"] == "0"
                or not handoff.get("backing") or handoff["backing"] == "0"):
            return None, "invalid_writer_handoff_identity"
        if publish_return > consume_time or mark["t"] > consume_time:
            return None, "writer_handoff_after_source_selection"
        if ((mark.get("pid"), mark.get("session"), mark.get("cb")) !=
                (handoff.get("pid"), handoff.get("session"), handoff.get("cb"))):
            return None, "writer_handoff_mark_identity_mismatch"
        for field in ("part", "seed", "submit_seq", "request"):
            if field in mark and mark[field] != handoff[field]:
                return None, f"writer_handoff_mark_{field}_mismatch"
        return handoff, ""

    def trace_writer(self, endpoint, consume_time=None):
        sid, writer = endpoint["sid"], endpoint["writer"]
        marks = list(unique_events(self.marks.get((sid, writer), ()),
                                   lambda e: tuple(sorted(e.items()))))
        if not sid or not writer or len(marks) != 1:
            return [], {"missing_or_conflicting_writer_mark"}
        mark = marks[0]
        if consume_time is None:
            consume_time = endpoint["t"]
        if mark["t"] > consume_time:
            return [], {"writer_mark_after_copy_begin"}
        group = mark.get("group", 0)
        handoff = None
        if group == 1:
            handoff, error = self._group_handoff_for_mark(sid, writer, mark, consume_time)
            if error:
                return [], {error}
        elif group != 0:
            return [], {"group_writer_mark_missing_or_invalid"}
        cb = (mark["pid"], mark["session"], mark["cb"])
        writes = {}
        for output in self.outputs.get(cb, ()):
            if (output["sid"] != sid or output["plane"] != 0 or output["writer"] != writer or output["pub"] != 1
                    or output["t"] > consume_time):
                continue
            if handoff and (output["part"] != handoff["part"] or output["seed"] != handoff["seed"]
                            or output.get("submit_seq", 0) != handoff["submit_seq"]):
                continue
            node = (output["part"], output["draw"])
            if node in writes and writes[node] != output:
                return [], {"conflicting_output_writer"}
            writes[node] = output
        if not writes:
            return [], {"writer_handoff_output_lineage_mismatch" if handoff
                        else "missing_writer_publication_before_copy_begin"}
        return self.lineage(writes.values(), consume_time, set())

    def _copy_identity_matches(self, *events):
        first = events[0]
        fields = ("head", "sid", "writer", "flip", "head_space", "route", "op")
        return all(all(event.get(field) == first.get(field) for field in fields)
                   for event in events[1:])

    def _buffered_copy_path(self, begins, copies, checks, swap, latch):
        gaps = set()
        if len(begins) != 1 or len(copies) != 1 or len(checks) != 1:
            return [], {"missing_or_conflicting_buffered_copy_begin_end_check"}
        begin, copy, check = begins[0], copies[0], checks[0]
        if not self._copy_identity_matches(begin, copy, check):
            return [], {"buffered_copy_identity_mismatch"}
        pipes = {record["pipe"] for record in (begin, copy, check, swap, latch) if "pipe" in record}
        if len(pipes) > 1:
            return [], {"display_pipe_to_kms_head_mismatch_or_unobserved"}
        if (begin["head_space"] != "kms" or begin.get("route") != "buffered"
                or copy.get("dst") == "active_aperture"):
            return [], {"buffered_copy_head_space_mismatch"}
        if (not begin.get("op") or not copy.get("op") or not check.get("op")
                or "copy_begin" not in copy or "copy_end" not in copy
                or "copy_begin" not in check or "copy_end" not in check):
            return [], {"buffered_copy_timing_or_operation_fields_missing"}
        start = begin["t"]
        end = copy.get("copy_end", copy["t"])
        recorded_begin = copy.get("copy_begin", start)
        check_begin = check.get("copy_begin", start)
        check_end = check.get("copy_end", end)
        if (recorded_begin != start or check_begin != start or check_end != end
                or end != copy["t"] or not (start <= end <= check["t"])):
            return [], {"buffered_copy_time_order_invalid"}
        if check["valid"] != 1:
            return [], {"buffered_copy_writer_check_failed"}
        if (copy["sid"], copy["writer"]) != (swap["sid"], swap["writer"]) \
                or (latch["sid"], latch["writer"]) != (swap["sid"], swap["writer"]):
            return [], {"buffered_copy_flip_identity_mismatch"}
        if not (start <= end <= swap["t"] <= latch["t"]):
            return [], {"buffered_copy_not_consumed_by_flip"}
        paths, missing = self.trace_writer(begin, start)
        gaps.update(missing)
        return paths, gaps

    def _sealed_copy_handoff_error(self, copy):
        sid, writer = copy.get("sid", 0), copy.get("writer_ready", 0)
        select = copy.get("select", 0)
        if not sid or not writer or not select:
            return "sealed_source_selection_identity_unobserved"
        marks = list(unique_events(
            self.marks.get((sid, writer), ()),
            lambda event: tuple(sorted(event.items()))))
        if len(marks) != 1:
            return "missing_or_conflicting_writer_mark"
        _, error = self._group_handoff_for_mark(sid, writer, marks[0], select)
        return error

    def _aperture_copy_row(self, copy):
        gaps = set()
        begin = copy.get("begin", copy["t"])
        if not (begin <= copy["t"]):
            return {"copy": copy, "status": "aperture_copy_incomplete",
                    "paths": [], "gaps": ["aperture_copy_time_order_invalid"]}
        if copy.get("phase", "complete") != "complete" or copy.get("dst") != "active_aperture":
            return {"copy": copy, "status": "aperture_copy_incomplete",
                    "paths": [], "gaps": ["aperture_copy_not_complete"]}
        queued, ready = copy.get("queued", 0), copy.get("ready", 0)
        source_ready = copy.get("source_ready", 0)
        copy_end = copy.get("copy_end", copy["t"])
        check = copy.get("check", copy["t"])
        if not (begin <= copy_end <= check <= copy["t"]):
            gaps.add("aperture_copy_time_order_invalid")
        if copy.get("src") == "iosurface":
            if copy.get("trace_version") == 2:
                selection_tick = copy.get("select", 0)
                if (not queued or not ready or copy.get("gpu_ready") != 1 or not selection_tick
                        or not source_ready
                        or not (queued <= ready <= selection_tick <= source_ready <= begin <= copy_end <= check <= copy["t"])):
                    gaps.add("shared_surface_ready_fence_unobserved_or_out_of_order")
            elif ready in (0, 1):
                # Legacy kernel records encoded `ready` as the nvSurfWaitReady boolean,
                # not a timestamp. The source-ready tick follows it in program order.
                if (not queued or ready != 1 or not source_ready
                        or not (queued <= source_ready <= begin <= copy_end <= check <= copy["t"])):
                    gaps.add("shared_surface_ready_fence_unobserved_or_out_of_order")
            elif (not queued or not ready or not source_ready
                  or not (queued <= ready <= source_ready <= begin <= copy_end <= check <= copy["t"])):
                # Retain compatibility with early synthetic captures that used a ready tick.
                gaps.add("shared_surface_ready_fence_unobserved_or_out_of_order")
        if copy.get("trace_version") == 2:
            selection = copy.get("selection")
            writer0 = copy.get("writer0", 0)
            writer_ready = copy.get("writer_ready", 0)
            writer = copy.get("writer", 0)
            if selection == "stable":
                if not writer0 or writer_ready != writer0 or writer != writer_ready:
                    gaps.add("shared_surface_writer_changed_before_copy")
            elif selection == "sealed":
                if writer0 != 0 or not writer_ready or writer != writer_ready:
                    gaps.add("shared_surface_writer_changed_before_copy")
                else:
                    handoff_error = self._sealed_copy_handoff_error(copy)
                    if handoff_error:
                        gaps.add(handoff_error)
            else:
                gaps.add("shared_surface_writer_selection_unsealed")
        elif (copy.get("writer0", 0) != copy.get("writer_ready", -1)
              or copy.get("writer_ready", -1) != copy["writer"] or not copy["writer"]):
            gaps.add("shared_surface_writer_changed_before_copy")
        if copy.get("sid", 0) == 0:
            gaps.add("copy_source_identity_unknown")
        paths = []
        if not gaps:
            paths, missing = self.trace_writer(copy, begin)
            gaps.update(missing)
        if copy.get("trace_version") == 2:
            mapped = copy.get("mapped_kmshead")
            actual = copy.get("kmshead")
            head_source = copy.get("kmshead_source")
            if head_source not in ("fb_instance", "property_mapping"):
                gaps.add("copy_head_provenance_missing")
            if mapped is None or actual is None:
                gaps.add("pipe_to_kms_head_mapping_unknown")
            if mapped is not None and actual is not None and actual != mapped:
                gaps.add("display_pipe_to_kms_head_mismatch")
            if head_source == "fb_instance" and copy.get("fbindex", -1) < 0:
                gaps.add("copy_framebuffer_identity_unknown")
        if "pipe" not in copy or "kmshead" not in copy or copy["kmshead"] < 0:
            gaps.add("pipe_to_kms_head_mapping_unknown")
        source_status = ("linked" if paths and not gaps else
                         "partial" if paths else "incomplete")
        return {"copy": copy, "kms_head": copy.get("kmshead", -1),
                "kms_head_source": copy.get("kmshead_source", "unknown"),
                "pipe": copy.get("pipe", -1),
                # Preserve the established API status. This event is a
                # completed aperture copy, never a KMS swap/latch observation.
                "status": "copy_without_flip", "source_status": source_status,
                "paths": paths, "gaps": sorted(gaps)}

    def report(self):
        linked = set()
        for (head, flip), pair in sorted(self.flips.items()):
            swaps, latches = pair["swap"], pair["latch"]
            row = {"head": head, "flip": flip, **pair, "paths": []}
            key = (head, flip)
            begins = self.copy_begins.get(key, [])
            copies = self.buffered_copies.get(key, [])
            checks = self.copy_checks.get(key, [])
            if begins or copies or checks:
                row.update(copy_route="buffered", copy_begin=begins, buffered_copy=copies, copy_check=checks)
            gaps = set()
            if len(swaps) != 1 or len(latches) != 1:
                gaps.add("missing_or_conflicting_flip_evidence")
            else:
                swap, latch = swaps[0], latches[0]
                if (not flip or (swap["sid"], swap["writer"]) != (latch["sid"], latch["writer"])
                        or swap["t"] > latch["t"] or swap.get("head_space") != "kms"
                        or latch.get("head_space") != "kms"):
                    gaps.add("invalid_flip_order_or_changed_writer")
                else:
                    row["pipe"] = swap.get("pipe")
                    if begins or copies or checks:
                        row["paths"], gaps = self._buffered_copy_path(begins, copies, checks, swap, latch)
                    else:
                        checks = self.checks.get(flip, [])
                        row["writer_check"] = checks
                        if (len(checks) != 1 or checks[0]["valid"] != 1 or not latch["writer"]
                                or (checks[0]["sid"], checks[0]["writer"]) != (latch["sid"], latch["writer"])
                                or checks[0]["t"] < latch["t"]):
                            gaps.add("missing_early_or_invalid_writer_check")
                        elif (checks[0].get("pipe") is None or swap.get("pipe") is None
                              or latch.get("pipe") is None
                              or checks[0]["pipe"] != swap["pipe"] or checks[0]["pipe"] != latch["pipe"]):
                            gaps.add("display_pipe_to_kms_head_mismatch_or_unobserved")
                        else:
                            # Accepted swap is the direct path's consumption
                            # point. Latch/check are later observations and
                            # must not include a writer created afterward.
                            row["paths"], gaps = self.trace_writer(swap, swap["t"])
            sources = {tuple(sorted(p["source"].items())) for p in row["paths"]}
            linked.update(sources)
            row["gaps"] = sorted(gaps)
            if len(sources) > 1:
                row["status"] = "multiple_sources"
            elif not sources:
                row["status"] = "incomplete"
            else:
                row["status"] = "partial" if gaps else "linked"
            yield row

        for copy in self.copies:
            if copy.get("dst") == "active_aperture" or copy.get("head_space") == "pipe":
                row = self._aperture_copy_row(copy)
                linked.update(tuple(sorted(p["source"].items())) for p in row["paths"])
                yield row
                continue
            if copy.get("route") == "buffered" and copy.get("head_space") == "kms":
                # Each flip row above owns a paired buffered copy. Unpaired
                # legacy records remain visible but are not PTS links because
                # their true begin and post-copy identity check are absent.
                key = (copy["head"], copy.get("flip", 0))
                if key not in self.flips or not self.flips[key]["latch"]:
                    yield {"copy": copy, "status": "buffered_copy_without_observed_flip", "paths": [],
                           "gaps": ["physical_flip_not_observed"]}
                elif not self.copy_begins.get(key) or not self.copy_checks.get(key):
                    yield {"copy": copy, "status": "legacy_buffered_copy_unverified", "paths": [],
                           "gaps": ["copy_begin_and_double_check_unobserved"]}
        reads = self.direct_reads()
        for version, versions in self.sources.items():
            for src in versions:
                if tuple(sorted(src.items())) not in linked:
                    yield {"unlinked_source": src, "direct_reads": reads.get(version, [])}

    def direct_reads(self):
        reads = defaultdict(list)
        for (part, draw, dst_key, dstplane), inputs in self.inputs.items():
            for read, _ in sorted(inputs, key=lambda item: item[1]):
                sid, seed, plane, bound = (read["src"], read["srcseed"],
                                           read["srcplane"], read["t"])
                if not sid:
                    continue
                source, source_gaps = self._resolve_source(sid, seed, plane, bound)
                if not source or source_gaps:
                    continue
                done = self.completed.get(part, ())
                target = {
                    "pid": part[0], "session": part[1], "cb": part[2], "part": part[3],
                    "draw": draw, "srcplane": plane, "srcrole": read.get("role", ""),
                    "dstplane": dstplane, "dstrole": read.get("dstrole", ""), "bound": bound,
                    "gpu_done": done[0] if len(done) == 1 and bound <= done[0]["t"] else None,
                }
                if isinstance(dst_key, int):
                    target.update(dst=dst_key, dst_resource_type="iosurface")
                else:
                    target.update(dst=0, dst_resource_type=dst_key[0])
                    if dst_key[0] == "private_texture":
                        target.update(dst_tex=dst_key[3], dst_tex_gen=dst_key[4])
                reads[sid, seed].append(target)
        return reads


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("log", nargs="?", type=argparse.FileType("r"), default=sys.stdin)
    parser.add_argument("--source", choices=["vt", "probe"], help="restrict the origin of media PTS records")
    args = parser.parse_args()
    try:
        report = Capture(args.log, args.source)
        count = 0
        for row in report.report():
            print(json.dumps(row, separators=(",", ":")))
            count += 1
        if not count:
            print("No source, copy, swap or latch records in this capture.", file=sys.stderr)
    except ValueError as error:
        parser.exit(2, f"{error}\n")


if __name__ == "__main__":
    main()
