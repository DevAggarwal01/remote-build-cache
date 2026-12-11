#!/usr/bin/env python3
"""Extract local execution costs keyed by Bazel's action-cache digest."""

import argparse
from collections import Counter, defaultdict
from decimal import Decimal
import json
import math
import pathlib
import re
import sqlite3


LOCAL_RUNNERS = {"linux-sandbox", "processwrapper-sandbox", "local", "worker"}
DURATION = re.compile(r"[0-9]+(?:\.[0-9]{1,9})?s\Z")
HASH = re.compile(r"[0-9a-f]{64}\Z")


def records(source, max_record_chars=64 * 1024 * 1024):
    """Bazel 7 emits adjacent JSON objects, rather than a single JSON array."""
    decoder = json.JSONDecoder()
    buffer = ""
    eof = False
    while True:
        buffer = buffer.lstrip()
        if not buffer and eof:
            return
        try:
            record, end = decoder.raw_decode(buffer)
        except json.JSONDecodeError as error:
            if eof:
                raise ValueError("invalid or truncated Bazel execution log") from error
            if len(buffer) >= max_record_chars:
                raise ValueError("execution-log record exceeds configured character limit")
            chunk = source.read(min(65536, max_record_chars - len(buffer)))
            eof = not chunk
            buffer += chunk
            continue
        if not isinstance(record, dict):
            raise ValueError("expected an execution-log JSON object")
        yield record
        buffer = buffer[end:]


def duration_seconds(value):
    if not isinstance(value, str) or not DURATION.fullmatch(value):
        return None
    seconds = float(Decimal(value[:-1]))
    return seconds if math.isfinite(seconds) and 0 <= seconds <= 315576000000 else None


def indexed_actions(path):
    # URI read-only mode prevents creating a database when the supplied path is wrong.
    with sqlite3.connect(pathlib.Path(path).resolve().as_uri() + "?mode=ro", uri=True) as db:
        return {row[0] for row in db.execute("SELECT digest FROM action_results")}


def collect(source, run_id, available_actions=None):
    candidates = defaultdict(list)
    rejected = Counter()
    local_actions = 0
    timed_actions = 0
    timed_seconds = 0.0
    for record in records(source):
        if record.get("cacheHit") or "cache hit" in record.get("runner", ""):
            rejected["cache_hit"] += 1
            continue
        if record.get("runner") not in LOCAL_RUNNERS:
            rejected["not_a_known_local_runner"] += 1
            continue
        if record.get("status") or record.get("exitCode", 0) != 0:
            rejected["unsuccessful_execution"] += 1
            continue
        if record.get("remoteCacheable") is False:
            rejected["not_remote_cacheable"] += 1
            continue
        local_actions += 1
        seconds = duration_seconds(record.get("metrics", {}).get("executionWallTime"))
        if seconds is None:
            rejected["missing_or_invalid_duration"] += 1
            continue
        timed_actions += 1
        timed_seconds += seconds
        digest = record.get("digest", {})
        hash_value = digest.get("hash", "")
        try:
            size = int(digest.get("sizeBytes", 0))
        except (ValueError, TypeError):
            size = -1
        function = digest.get("hashFunctionName", "").replace("-", "").upper()
        if not HASH.fullmatch(hash_value) or size < 0 or function != "SHA256":
            rejected["missing_or_invalid_action_digest"] += 1
            continue
        key = f"{hash_value}-{size}"
        if available_actions is not None and key not in available_actions:
            rejected["action_not_in_index"] += 1
            continue
        candidates[key].append({
            "observation_id": f"{run_id}:{key}",
            "run_id": run_id,
            "action_digest": {"hash": hash_value, "size_bytes": size},
            "execution_seconds": seconds,
            "mnemonic": record.get("mnemonic", ""),
            "target_label": record.get("targetLabel", ""),
            "output_paths": sorted(record.get("listedOutputs", [])),
        })
    observations = []
    for key in sorted(candidates):
        matches = candidates[key]
        if len(matches) != 1:
            rejected["ambiguous_repeated_action"] += len(matches)
        else:
            observations.append(matches[0])
    seconds = sum(item["execution_seconds"] for item in observations)
    return {
        "schema_version": 1,
        "run_id": run_id,
        "index_checked": available_actions is not None,
        "local_actions": local_actions,
        "actions_with_valid_duration": timed_actions,
        "joined_actions": len(observations),
        "action_count_coverage": len(observations) / local_actions if local_actions else None,
        "observed_local_execution_seconds": timed_seconds,
        "joined_execution_seconds": seconds,
        "timed_seconds_coverage": seconds / timed_seconds if timed_seconds else None,
        "rejected": dict(sorted(rejected.items())),
        "observations": observations,
    }


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--input", type=pathlib.Path, required=True)
    parser.add_argument("--run-id", required=True)
    parser.add_argument("--action-index", type=pathlib.Path,
                        help="Optional read-only cache index to verify digest matches")
    parser.add_argument("--output", type=pathlib.Path)
    args = parser.parse_args()
    available = indexed_actions(args.action_index) if args.action_index else None
    with args.input.open() as source:
        result = collect(source, args.run_id, available)
    text = json.dumps(result, indent=2) + "\n"
    if args.output:
        args.output.write_text(text)
    else:
        print(text, end="")


if __name__ == "__main__":
    main()
