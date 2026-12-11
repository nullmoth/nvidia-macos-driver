"""Exact source observations and converter publication ambiguity gates."""
import unittest

from metal_frame_sources import resolve_sources


SOURCE = dict(t=20, pid=7, session=900, frame=4, sid=42, seed=9,
              pts=400, scale=60000, epoch=0, origin="probe")
WRITE = dict(t=15, pid=7, session=800, cb=2, part=0, draw=1,
             sid=42, seed=9, plane=0, pub=1, writer=0)
DONE = dict(t=14, pid=7, session=800, cb=2, part=0, ok=1)
PART = (7, 800, 2, 0)


def resolve(sources=(SOURCE,), writes=(WRITE,), *, bound=25,
            source_history=None, write_history=None, done=(DONE,)):
    return resolve_sources(sources, writes, sid=42, seed=9, plane=0, bound=bound,
                           sources_for_sid=source_history if source_history is not None else sources,
                           writes_for_sid=write_history if write_history is not None else writes,
                           completions={PART: list(done)} if done is not None else {})


class ExactSourceTests(unittest.TestCase):
    def test_probe_converter_publish_is_the_same_generation_across_sessions(self):
        source, gaps = resolve()
        self.assertEqual(gaps, set())
        self.assertEqual(source, SOURCE)
        self.assertNotEqual(source["session"], WRITE["session"])

    def test_duplicate_log_copy_is_not_a_second_source(self):
        source, gaps = resolve(sources=(SOURCE, dict(SOURCE)))
        self.assertEqual(gaps, set())
        self.assertEqual(source, SOURCE)

    def test_real_probe_converter_observation_and_direct_read(self):
        source = dict(t=488597820407, pid=4213, session=484187339145,
                      frame=0, sid=475, seed=1, pts=0, scale=240000,
                      epoch=0, origin="probe")
        write = dict(t=488596785235, pid=4213, session=488590521555,
                     cb=1, part=0, draw=1, sid=475, seed=1,
                     plane=0, pub=1, writer=0)
        done = dict(t=488594152713, pid=4213, session=488590521555,
                    cb=1, part=0, ok=1, result=0, pub=1, pending=0)
        completion_part = (4213, 488590521555, 1, 0)
        resolved, gaps = resolve_sources(
            (source,), (write,), sid=475, seed=1, plane=0,
            bound=488601233211, sources_for_sid=(source,), writes_for_sid=(write,),
            completions={completion_part: [done]})
        self.assertEqual(gaps, set())
        self.assertEqual(resolved, source)

    def test_same_pts_different_frame_or_seek_session_is_ambiguous(self):
        different_frame = dict(SOURCE, frame=5)
        different_session = dict(SOURCE, session=901)
        for other in (different_frame, different_session):
            with self.subTest(other=other):
                source, gaps = resolve(sources=(SOURCE, other))
                self.assertIsNone(source)
                self.assertIn("ambiguous_surface_generation", gaps)

    def test_source_and_other_pid_publisher_cannot_be_merged(self):
        other_pid_write = dict(WRITE, pid=8, session=801)
        source, gaps = resolve(writes=(other_pid_write,),
                               done=(dict(DONE, pid=8, session=801),))
        self.assertIsNone(source)
        self.assertIn("ambiguous_surface_generation", gaps)

    def test_multiple_producer_parts_cannot_publish_one_generation(self):
        second = dict(WRITE, cb=3, part=0)
        source, gaps = resolve(writes=(WRITE, second))
        self.assertIsNone(source)
        self.assertIn("ambiguous_surface_generation", gaps)

    def test_failed_or_missing_converter_completion_fails_closed(self):
        for done in ((dict(DONE, ok=0),), (), (DONE, dict(DONE, t=16))):
            with self.subTest(done=done):
                source, gaps = resolve(done=done)
                self.assertIsNone(source)
                self.assertIn("ambiguous_surface_generation", gaps)

    def test_unpublished_or_temporally_late_converter_is_ambiguous(self):
        for write, done in ((dict(WRITE, pub=0), DONE),
                            (dict(WRITE, t=21), dict(DONE, t=21)),
                            (WRITE, dict(DONE, t=21))):
            with self.subTest(write=write, done=done):
                source, gaps = resolve(writes=(write,), done=(done,))
                self.assertIsNone(source)
                self.assertTrue(gaps & {"ambiguous_surface_generation",
                                        "source_surface_overwritten_before_read"})

    def test_newer_source_observation_on_reused_surface_blocks_old_frame(self):
        newer = dict(SOURCE, t=24, frame=5, seed=10, pts=500)
        source, gaps = resolve(source_history=(SOURCE, newer))
        self.assertIsNone(source)
        self.assertIn("source_surface_reused_before_read", gaps)

    def test_older_surface_observation_does_not_block_current_generation(self):
        older = dict(SOURCE, t=10, frame=3, seed=8, pts=300)
        older_write = dict(WRITE, t=11, cb=1, seed=8)
        source, gaps = resolve(source_history=(older, SOURCE),
                               write_history=(older_write, WRITE))
        self.assertEqual(gaps, set())
        self.assertEqual(source, SOURCE)

    def test_newer_surface_write_before_read_blocks_old_frame(self):
        newer_write = dict(WRITE, t=24, cb=3, seed=10, pub=1)
        source, gaps = resolve(write_history=(WRITE, newer_write))
        self.assertIsNone(source)
        self.assertIn("source_surface_overwritten_before_read", gaps)

        same_tick_write = dict(newer_write, t=SOURCE["t"])
        source, gaps = resolve(write_history=(WRITE, same_tick_write))
        self.assertIsNone(source)
        self.assertIn("source_surface_overwritten_before_read", gaps)

        interposed = dict(newer_write, t=18)
        source, gaps = resolve(write_history=(WRITE, interposed))
        self.assertIsNone(source)
        self.assertIn("source_surface_overwritten_before_read", gaps)

    def test_overwrite_after_bind_does_not_rewrite_past_observation(self):
        newer = dict(SOURCE, t=26, frame=5, seed=10, pts=500)
        later_write = dict(WRITE, t=26, cb=3, seed=10)
        source, gaps = resolve(bound=25, source_history=(SOURCE, newer),
                               write_history=(WRITE, later_write))
        self.assertEqual(gaps, set())
        self.assertEqual(source, SOURCE)

    def test_source_after_consumer_bind_is_not_attributed(self):
        source, gaps = resolve(bound=19)
        self.assertIsNone(source)
        self.assertIn("invalid_pts_or_source_order", gaps)

    def test_future_reuse_with_same_key_does_not_merge_past_observation(self):
        later = dict(SOURCE, t=26, session=901, frame=4)
        source, gaps = resolve(sources=(SOURCE, later), bound=25,
                               source_history=(SOURCE, later))
        self.assertEqual(gaps, set())
        self.assertEqual(source, SOURCE)

    def test_vt_source_can_be_consumed_by_another_process(self):
        vt = dict(SOURCE, origin="vt", pid=2956, session=101, t=30)
        # The resolver has no same-process consumer requirement: a later
        # WindowServer edge may read this exact source from another process.
        source, gaps = resolve(sources=(vt,), writes=(), bound=40,
                               source_history=(vt,), write_history=(), done=None)
        self.assertEqual(gaps, set())
        self.assertEqual(source, vt)

    def test_unique_cross_process_producer_is_left_for_lineage_recursion(self):
        producer = dict(WRITE, pid=12, session=44)
        source, gaps = resolve(sources=(), writes=(producer,), bound=25,
                               source_history=(), write_history=(producer,), done=None)
        self.assertIsNone(source)
        self.assertEqual(gaps, set())

    def test_optional_completion_result_publication_submission_and_sequence_are_checked(self):
        failures = [
            dict(DONE, result=1),
            dict(DONE, pub=0),
            dict(DONE, pending=1),
            dict(DONE, submitted=0),
            dict(DONE, vkq=0),
            dict(DONE, submit_seq=5),
        ]
        for done in failures:
            with self.subTest(done=done):
                source, gaps = resolve(done=(done,))
                self.assertIsNone(source)
                self.assertIn("ambiguous_surface_generation", gaps)

        sequenced_write = dict(WRITE, submit_seq=7, submitted=1, vkq=1)
        sequenced_done = dict(DONE, submit_seq=7, submitted=1, vkq=1,
                              result=0, pub=1, pending=0)
        source, gaps = resolve(writes=(sequenced_write,), done=(sequenced_done,))
        self.assertEqual(gaps, set())
        self.assertEqual(source, SOURCE)

        # A completion snapshot can precede the owner-part publication. The
        # later exact pub=1 write is accepted only when submit_seq matches.
        deferred_done = dict(DONE, submit_seq=7, submitted=1, vkq=1,
                             result=0, pub=0, pending=2)
        source, gaps = resolve(writes=(sequenced_write,), done=(deferred_done,))
        self.assertEqual(gaps, set())
        self.assertEqual(source, SOURCE)

        source, gaps = resolve(writes=(sequenced_write,), done=(dict(DONE, submit_seq=8),))
        self.assertIsNone(source)
        self.assertIn("ambiguous_surface_generation", gaps)

        conflicting_done = (sequenced_done, dict(sequenced_done, submit_seq=8))
        source, gaps = resolve(writes=(sequenced_write,), done=conflicting_done)
        self.assertIsNone(source)
        self.assertIn("ambiguous_surface_generation", gaps)

    def test_producer_without_source_or_write_is_unobserved(self):
        source, gaps = resolve(sources=(), writes=(), source_history=(),
                               write_history=(), done=None)
        self.assertIsNone(source)
        self.assertIn("input_generation_unobserved", gaps)


if __name__ == "__main__":
    unittest.main()
