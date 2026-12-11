"""Validate a completed full blit into a single-generation private texture."""


def private_cross_cb_writer(capture, read, completion):
    token = (read["pid"], read["session"], read["src_tex"])
    consumer = (read["pid"], read["session"], read["cb"], read["part"])
    producer = (read["pid"], read["session"], read["src_tex_cb"], read.get("src_tex_part"))
    if (producer[2] == consumer[2] or read.get("src_tex_gen") != 1
            or read.get("src_tex_draw") != 0 or read.get("src_tex_writer_draw", 0) <= 0
            or read.get("vkq") != 1 or producer in capture.private_unknown_parts):
        return None, "private_resource_cross_cb_identity_unproven"

    writes = capture.private_writes.get(token, ())
    first = [write for write, _ in writes if write.get("tex_gen") == 1]
    if len(first) != 1:
        return None, "private_resource_cross_cb_writer_ambiguous"
    write = first[0]
    if ((write["pid"], write["session"], write["cb"], write["part"]) != producer
            or write["draw"] != read["src_tex_writer_draw"]
            or write.get("full") != 1 or write.get("drawkind") != "blit_copy"
            or write.get("vkq") != 1 or capture._private_write_error(write)):
        return None, "private_resource_cross_cb_full_write_unproven"

    done = capture.completed.get(producer, ())
    if (len(done) != 1 or not capture._private_gpu_done_ok(done[0])
            or not capture._private_gpu_done_ok(completion)
            or not capture._queue_order(done[0], completion)
            or not 0 < write["t"] <= done[0]["t"] < read["t"] <= completion["t"]):
        return None, "private_resource_cross_cb_completion_unproven"

    checks = capture.private_read_checks.get((*consumer, token[2]), ())
    if (len(checks) != 1 or checks[0].get("valid") != 1
            or checks[0].get("tex_gen") != 1 or checks[0].get("vkq") != 1
            or checks[0].get("submit_seq") != completion["submit_seq"]
            or checks[0]["t"] != completion["t"]):
        return None, "private_resource_cross_cb_consumer_check_unproven"

    if (any(other is not write and other["t"] <= completion["t"] for other, _ in writes)
            or any(event["t"] <= completion["t"]
                   for event, _ in capture.private_invalidations.get(token, ()))):
        return None, "private_resource_cross_cb_generation_changed"
    # A logged operation targeting this allocation also contradicts the sole
    # write, even if that operation's write record was lost in the capture.
    for edge, _ in capture.private_destination_edges.get(token, ()):
        if edge["t"] > completion["t"]:
            continue
        if ((edge["pid"], edge["session"], edge["cb"], edge["part"]) != producer
                or edge["draw"] != write["draw"] or edge.get("dst_tex_gen") != 1):
            return None, "private_resource_cross_cb_generation_changed"
    return write, ""
