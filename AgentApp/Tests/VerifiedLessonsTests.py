"""Offline tests for receipt-backed learning. All identifiers here are synthetic."""
from concurrent.futures import ThreadPoolExecutor
import json
from pathlib import Path
import sys
from tempfile import TemporaryDirectory
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "Modules" / "ContextBudgetModule"))
import verified_lessons as lessons

SCOPE, TOOL, FINGERPRINT, PATTERN, PROOF, OTHER = [c * 64 for c in "abcdef"]
RECIPE = [[0, 1, 2, 65535], [4, 5, 6, 7]]
NOW = 1800000000
TURN, NEXT = "1"*64, "2"*64
ARGS = (SCOPE, TOOL, FINGERPRINT, PATTERN, PROOF, RECIPE, TURN)
RESULT = dict(fingerprint=FINGERPRINT, pattern=PATTERN, recipe=RECIPE, verified=False)


class VerifiedLessonsTests(unittest.TestCase):
    def setUp(self):
        root = TemporaryDirectory()
        self.addCleanup(root.cleanup)
        self.path = Path(root.name) / "lessons.json"
        clock = patch.object(lessons.time, "time", return_value=NOW)
        self.now = clock.start()
        self.addCleanup(clock.stop)

    def test_isolation_and_forgetting_survive_restart(self):
        store = lessons.Store(self.path)
        self.assertTrue(store.put(*ARGS))
        self.assertFalse(store.lookup(OTHER, TOOL))
        self.assertFalse(store.lookup(SCOPE, OTHER))
        self.assertFalse(store.forget(SCOPE, TOOL, OTHER))
        self.assertTrue(store.put(OTHER, TOOL, *ARGS[2:]))
        self.assertTrue(store.put(SCOPE, OTHER, *ARGS[2:]))
        store = lessons.Store(self.path)
        self.assertEqual(store.lookup(SCOPE, TOOL), [RESULT])
        self.assertTrue(store.forget(SCOPE, TOOL, PATTERN))
        store = lessons.Store(self.path)
        self.assertFalse(store.lookup(SCOPE, TOOL))
        self.assertEqual(store.lookup(SCOPE, OTHER), [RESULT])
        self.assertEqual(store.lookup(OTHER, TOOL), [RESULT])

    def test_duplicate_proof_cannot_change_lesson_or_extend_retention(self):
        store = lessons.Store(self.path)
        self.assertTrue(store.put(*ARGS))
        self.now.return_value += 30 * 86400 - 1
        store = lessons.Store(self.path)
        with patch.object(lessons.os, "replace") as replace:
            self.assertFalse(store.put(*ARGS))
            self.assertFalse(store.put(SCOPE, TOOL, OTHER, PATTERN, PROOF, [[1, 2, 3, 4]], NEXT))
            replace.assert_not_called()
        self.assertEqual(store.lookup(SCOPE, TOOL), [RESULT])
        self.now.return_value += 1
        self.assertFalse(store.lookup(SCOPE, TOOL))
        self.assertFalse(lessons.Store(self.path).lookup(SCOPE, TOOL))

    def test_eligibility_tracks_execution_time_not_time_of_replay(self):
        store = lessons.Store(self.path)
        for stamp in (NOW + 1, NOW-lessons.MAX_AGE, False, "1"):
            self.assertFalse(store.put(*ARGS, verified_at=stamp))
        self.assertTrue(store.put(*ARGS, verified_at=NOW-lessons.MAX_AGE+1))
        self.now.return_value += 1
        self.assertFalse(store.lookup(SCOPE,TOOL))
        self.assertFalse(store.put(*ARGS, verified_at=NOW-lessons.MAX_AGE+1))

    def test_ambiguous_serialized_keys_cannot_restore_an_experience(self):
        self.assertTrue(lessons.Store(self.path).put(*ARGS))
        self.path.write_bytes(self.path.read_bytes().replace(b'"version":2',b'"version":1,"version":2'))
        self.assertFalse(lessons.Store(self.path).lookup(SCOPE,TOOL))

    def test_confirmation_needs_an_independent_turn_and_proof_after_restart(self):
        self.assertEqual(lessons.Store(self.path).put(*ARGS),"candidate")
        store = lessons.Store(self.path)
        self.assertFalse(store.put(*ARGS[:4],OTHER,RECIPE,TURN))
        self.assertFalse(store.put(*ARGS[:4],PROOF,RECIPE,NEXT))
        self.assertEqual(store.lookup(SCOPE,TOOL),[RESULT])
        self.now.return_value += 10
        self.assertEqual(store.put(*ARGS[:4],OTHER,RECIPE,NEXT),"verified")
        store = lessons.Store(self.path)
        self.assertEqual(store.lookup(SCOPE,TOOL),[dict(RESULT,verified=True)])
        self.assertFalse(store.put(*ARGS))
        self.assertFalse(store.put(*ARGS[:4],OTHER,RECIPE,NEXT))
        self.now.return_value += lessons.MAX_AGE-10
        self.assertFalse(store.lookup(SCOPE,TOOL))

    def test_damaged_or_self_confirmed_evidence_is_not_restored(self):
        store = lessons.Store(self.path)
        self.assertEqual(store.put(*ARGS),"candidate")
        self.assertEqual(store.put(*ARGS[:4],OTHER,RECIPE,NEXT),"verified")
        data = json.loads(self.path.read_bytes())
        row, = data["entries"]
        for broken in (False, [], [TURN,PROOF], ["secret",PROOF,NOW],
                       [NEXT,PROOF,NOW],[TURN,OTHER,NOW],[TURN,PROOF,NOW+1],[TURN,PROOF,NOW-lessons.MAX_AGE]):
            self.path.write_text(json.dumps(dict(data,entries=[dict(row,first=broken)])),encoding="utf-8")
            self.assertFalse(lessons.Store(self.path).lookup(SCOPE,TOOL))
        self.path.write_text(json.dumps(dict(data,version=1)),encoding="utf-8")
        self.assertFalse(lessons.Store(self.path).lookup(SCOPE,TOOL))

    def test_latest_proof_replaces_pattern_and_preserves_order_with_timestamp_ties(self):
        store = lessons.Store(self.path)
        self.assertTrue(store.put(*ARGS))
        self.assertTrue(store.put(SCOPE, TOOL, FINGERPRINT, OTHER, OTHER, RECIPE,TURN))
        self.assertEqual(store.lookup(SCOPE, TOOL), [dict(RESULT, pattern=OTHER), RESULT])
        recipe = [[3, 2, 1, 0]]
        self.assertTrue(store.put(SCOPE, TOOL, OTHER, PATTERN, "0" * 64, recipe,NEXT))
        self.assertEqual(lessons.Store(self.path).lookup(SCOPE, TOOL),
                         [dict(RESULT, fingerprint=OTHER, recipe=recipe), dict(RESULT, pattern=OTHER)])

    def test_validate_digests_and_integer_recipes_before_writing(self):
        store = lessons.Store(self.path)
        for bad in ("private", SCOPE.upper(), SCOPE + "\n", "0"*63, "g"*64, [], None):
            for index in (0,1,2,3,4,6):
                args = list(ARGS)
                args[index] = bad
                self.assertFalse(store.put(*args))
            self.assertFalse(store.lookup(bad, TOOL))
            self.assertFalse(store.forget(SCOPE, TOOL, bad))
        for recipe in [None, {}, [], [None], [(0, 1, 2, 3)], [[1, 2, 3]], [[1, 2, 3, 4, 5]], RECIPE * 5,
                       *([[0, 0, 0, bad]] for bad in (True, -1, 65536, "0", 1.0, None, [], {}))]:
            self.assertFalse(store.put(*ARGS[:5], recipe,TURN))
        self.assertFalse(self.path.exists())

    def test_input_and_output_cannot_mutate_store(self):
        store = lessons.Store(self.path)
        recipe = [row.copy() for row in RECIPE]
        self.assertTrue(store.put(*ARGS[:5], recipe,TURN))
        recipe[0][0] = "private"
        store.lookup(SCOPE, TOOL)[0]["recipe"][1].clear()
        self.assertEqual(store.lookup(SCOPE, TOOL), [RESULT])
        self.assertTrue(store.put(OTHER, TOOL, *ARGS[2:]))
        self.assertNotIn(b"private", self.path.read_bytes())

    def test_bounded_file_and_malformed_rows(self):
        self.assertTrue(lessons.Store(self.path).put(*ARGS))
        data = json.loads(self.path.read_bytes())
        entry, = data["entries"]
        for raw in (b"{", b"\xff", b"[" * 5000, b" " * lessons.MAX_BYTES + self.path.read_bytes(),
                    json.dumps(dict(data, version=True)).encode(), json.dumps(dict(data, extra=1)).encode(),
                    json.dumps(dict(data, entries=[entry] * 129)).encode()):
            self.path.write_bytes(raw)
            self.assertFalse(lessons.Store(self.path).lookup(SCOPE, TOOL))
        changes = [dict(recipe=[[0, 0, 0, False]]), dict(scope="private"), dict(extra="private"),
                   dict(proof=None), dict(verified_at=NOW+1), dict(verified_at=True)]
        bad = [dict(entry, pattern=f"{i:064x}", **change) for i, change in enumerate(changes)]
        self.path.write_bytes(json.dumps(dict(data, entries=[entry, *bad, None, []])).encode())
        store = lessons.Store(self.path)
        self.assertEqual(store.lookup(SCOPE, TOOL), [RESULT])
        self.assertTrue(store.put(OTHER, TOOL, *ARGS[2:]))
        self.assertEqual(len(json.loads(self.path.read_bytes())["entries"]), 2)
        self.assertNotIn(b"private", self.path.read_bytes())

    def test_full_capacity_with_largest_recipe(self):
        recipe = [[65535] * 4] * 8
        store = lessons.Store(self.path)
        for i in range(129):
            digest = f"{i:064x}"
            self.assertTrue(store.put(SCOPE, TOOL, FINGERPRINT, digest, digest, recipe,TURN))
        self.assertLessEqual(self.path.stat().st_size, lessons.MAX_BYTES)
        self.assertEqual([r["pattern"] for r in lessons.Store(self.path).lookup(SCOPE, TOOL)],
                         [f"{i:064x}" for i in range(128, 0, -1)])
        for i in range(128,0,-1):
            self.assertTrue(store.put(SCOPE, TOOL, FINGERPRINT, f"{i:064x}", f"{i+128:064x}",recipe,NEXT))
        self.assertLessEqual(self.path.stat().st_size, lessons.MAX_BYTES)
        self.assertEqual(store.lookup(SCOPE,TOOL),lessons.Store(self.path).lookup(SCOPE,TOOL))

    def test_failed_commit_never_publishes_unwritten_changes(self):
        store = lessons.Store(self.path)
        self.assertTrue(store.put(*ARGS))
        before = self.path.read_bytes()
        with patch.object(lessons.os, "replace", side_effect=OSError):
            self.assertFalse(store.put(OTHER, TOOL, *ARGS[2:]))
            self.assertFalse(store.forget(SCOPE, TOOL, PATTERN))
        self.assertFalse(store.lookup(OTHER, TOOL))
        self.assertEqual(store.lookup(SCOPE, TOOL), [RESULT])
        self.assertEqual(list(self.path.parent.iterdir()), [self.path])
        self.assertEqual(self.path.read_bytes(), before)
        self.assertFalse(lessons.Store(self.path / "missing").put(*ARGS))

    def test_concurrent_writers_keep_distinct_patterns_and_deduplicate_proofs(self):
        store = lessons.Store(self.path)
        def put(i):
            digest = f"{i:064x}"
            return bool(store.put(SCOPE, TOOL, FINGERPRINT, digest, digest, RECIPE,TURN))
        with ThreadPoolExecutor(max_workers=6) as pool:
            self.assertEqual(sum(pool.map(put, list(range(16)) * 3)), 16)
        self.assertEqual(len(lessons.Store(self.path).lookup(SCOPE, TOOL)), 16)


if __name__ == "__main__":
    unittest.main()
