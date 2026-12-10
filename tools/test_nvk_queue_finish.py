import argparse
import re
from pathlib import Path


def function_body(source, name):
    match = re.search(r"^" + name + r"\([^)]*\)\n\{(.*?)^\}", source, re.M | re.S)
    assert match is not None, name
    return match.group(1)


def check(mesa):
    source = (mesa / "src/util/u_queue.c").read_text()
    worker = function_body(source, "util_queue_finish_execute")
    assert "util_barrier_wait(barrier)" in worker
    assert "util_barrier_destroy" not in worker, "a worker destroys the shared barrier"
    owner = function_body(source, "util_queue_finish")
    assert owner.count("util_barrier_destroy(") == 1
    assert re.search(
        r"for\s*\(unsigned i = 0; i < num_fences; \+\+i\)\s*\{"
        r"\s*util_queue_fence_wait\(&fences\[i\]\);\s*util_queue_fence_destroy\(&fences\[i\]\);"
        r"\s*\}\s*util_barrier_destroy\(&barrier\);", owner
    ), "the barrier must outlive every finish fence"


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("mesa", type=Path, help="Mesa source tree with the driver patch chain applied")
    check(parser.parse_args().mesa)
