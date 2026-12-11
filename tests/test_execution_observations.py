import io
import json
import pathlib
import sys
import unittest

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parents[1] / "tools"))
from execution_observations import collect, duration_seconds, records


def action(**changes):
    result = {
        "runner": "linux-sandbox", "cacheHit": False, "exitCode": 0,
        "remoteCacheable": True, "metrics": {"executionWallTime": "1.250s"},
        "digest": {"hash": "a" * 64, "sizeBytes": "123", "hashFunctionName": "SHA256"},
        "listedOutputs": ["obj/b.o", "obj/a.o"],
    }
    result.update(changes)
    return result


class ExecutionObservationsTest(unittest.TestCase):
    def test_adjacent_json_records_and_truncation(self):
        self.assertEqual(list(records(io.StringIO('{"one":1}{"two":2} \n'))),
                         [{"one": 1}, {"two": 2}])
        with self.assertRaises(ValueError):
            list(records(io.StringIO('{"one":')))
        with self.assertRaises(ValueError):
            list(records(io.StringIO('[]')))

    def test_duration_rejects_invalid_and_negative_values(self):
        self.assertEqual(duration_seconds("0.000000001s"), 0.000000001)
        for invalid in (None, "NaNs", "-1s", "1ms", "1.1234567890s"):
            self.assertIsNone(duration_seconds(invalid))

    def test_join_uses_action_digest_and_subprocess_time(self):
        report = collect(io.StringIO(json.dumps(action())), "run-1", {"a" * 64 + "-123"})
        self.assertEqual(report["joined_actions"], 1)
        self.assertEqual(report["action_count_coverage"], 1)
        self.assertEqual(report["joined_execution_seconds"], 1.25)
        self.assertEqual(report["observations"][0]["output_paths"], ["obj/a.o", "obj/b.o"])
        self.assertNotIn("environmentVariables", report["observations"][0])

    def test_cache_hits_remote_actions_and_failed_actions_are_not_local_costs(self):
        entries = [action(cacheHit=True), action(runner="remote"), action(exitCode=1)]
        report = collect(io.StringIO("".join(map(json.dumps, entries))), "run-2")
        self.assertEqual(report["local_actions"], 0)
        self.assertEqual(report["observations"], [])
        self.assertIsNone(report["action_count_coverage"])

    def test_ambiguous_and_absent_index_matches_do_not_become_cost_estimates(self):
        report = collect(io.StringIO(json.dumps(action()) * 2), "run-3")
        self.assertEqual(report["joined_actions"], 0)
        self.assertEqual(report["rejected"]["ambiguous_repeated_action"], 2)
        report = collect(io.StringIO(json.dumps(action())), "run-4", set())
        self.assertEqual(report["joined_actions"], 0)
        self.assertEqual(report["rejected"]["action_not_in_index"], 1)


if __name__ == "__main__":
    unittest.main()
