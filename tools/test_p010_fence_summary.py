import unittest

from p010_fence_trace import summarize


def event(t, plane, result, calls, wait, pid=7, route="host"):
    return (
        f"WindowServer: NMFRAME event=p010_fence t={t} pid={pid} sid=9 seed=4 "
        f"plane={plane} route={route} result={result} calls={calls} wait_ns={wait}\n"
    )


class FenceSummaryTest(unittest.TestCase):
    def test_retries_failure_deferred_and_duplicate(self):
        first = event(100, "y", "success", 2, 180)
        samples = [
            first, first, event(200, "y", "success", 1, 20),
            event(300, "y", "timeout_giveup", 3, 2000),
            event(110, "uv", "deferred", 0, 0, route="staging_async"),
            event(400, "uv", "success", 1, 80, route="staging_async"),
            event(100, "y", "success", 1, 5, pid=8),
        ]
        report = summarize(samples, pid=7)
        host, staging = report["groups"]
        self.assertEqual(report["successful_waits"], 3)
        self.assertEqual((host["fence_calls"], host["success_total_ns"]), (6, 200))
        self.assertEqual((host["success_p50_ns"], host["success_p95_ns"]), (20, 180))
        self.assertEqual(staging["results"], {"deferred": 1, "success": 1})
        self.assertEqual(staging["success_max_ns"], 80)

    def test_no_observed_wait(self):
        self.assertEqual(summarize(["NMFRAME event=copy t=1"]), {"successful_waits": 0, "groups": []})
        row = summarize([event(1, "y", "submit_error", 0, 0)])["groups"][0]
        self.assertIsNone(row["success_p95_ns"])

    def test_shared_fence_is_counted_once(self):
        row = summarize([event(54, "pair", "success", 1, 271)])["groups"][0]
        self.assertEqual((row["plane"], row["fence_calls"], row["success_total_ns"]), ("pair", 1, 271))

    def test_pool_and_snapshot_async_routes_keep_separate_deferred_and_wait_totals(self):
        report = summarize([
            event(10, "pair", "deferred", 0, 0, route="pool_async"),
            event(20, "pair", "success", 1, 90, route="pool_async"),
            event(11, "pair", "deferred", 0, 0, route="snapshot_async"),
            event(21, "pair", "success", 1, 170, route="snapshot_async"),
        ])
        pool, snapshot = report["groups"]
        self.assertEqual((pool["route"], pool["results"], pool["success_total_ns"]),
                         ("pool_async", {"deferred": 1, "success": 1}, 90))
        self.assertEqual((snapshot["route"], snapshot["results"], snapshot["success_total_ns"]),
                         ("snapshot_async", {"deferred": 1, "success": 1}, 170))

    def test_corrupt_event(self):
        for line in ("NMFRAME event=p010_fence", event(1, "y", "success", 0, 0)):
            with self.assertRaisesRegex(ValueError, "line 1"):
                summarize([line])


if __name__ == "__main__":
    unittest.main()
