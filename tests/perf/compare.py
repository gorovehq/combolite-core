#!/usr/bin/env python3
"""Compare perf-gate bench work counts against a committed baseline (#107 slice 1).

The gate oracle is COUNTED WORK, which is exact and deterministic for the fixed
seeded bench workload. This comparator fails closed: any metric that exceeds
``baseline.count * (1 + tol)`` is a regression (exit 1); any malformed, missing,
oversized, or non-numeric input is a hard failure (exit 2), never a silent pass.
The bench's advisory wall-clock numbers are printed but NEVER gate.

Run it isolated so a planted module cannot hijack ``import json``::

    python3 -I tests/perf/compare.py <baseline.json> <bench_output.json>

Exit codes: 0 = GREEN (within band), 1 = RED (regression), 2 = FAIL (bad input).
"""

from __future__ import annotations

import json
import sys
from typing import Final

# The bench emits a single short JSON line and the baseline is tiny; cap the read
# so a malformed/huge input cannot exhaust memory (treat bench stdout as untrusted).
_MAX_BYTES: Final[int] = 64 * 1024

_EXIT_OK: Final[int] = 0
_EXIT_REGRESSION: Final[int] = 1
_EXIT_FAIL: Final[int] = 2


class GateError(Exception):
    """A fail-closed error: malformed input, missing metric, or bad baseline."""


def _read_json(path: str) -> dict[str, object]:
    """Read and parse a small JSON object from ``path``, bounded and fail-closed."""
    try:
        with open(path, "rb") as handle:
            raw = handle.read(_MAX_BYTES + 1)
    except OSError as exc:
        raise GateError(f"cannot read {path}: {exc}") from exc
    if len(raw) > _MAX_BYTES:
        raise GateError(f"{path} exceeds {_MAX_BYTES} bytes")
    try:
        parsed = json.loads(raw.decode("utf-8"))
    except (ValueError, UnicodeDecodeError) as exc:
        raise GateError(f"{path} is not valid JSON: {exc}") from exc
    if not isinstance(parsed, dict):
        raise GateError(f"{path}: top-level value is not a JSON object")
    return parsed


def _as_count(value: object, where: str) -> int:
    """Coerce ``value`` to a non-negative integer work count, else fail closed."""
    # Reject bool explicitly: bool is an int subclass and must not pass as a count.
    if isinstance(value, bool) or not isinstance(value, int):
        raise GateError(f"{where}: expected a non-negative integer, got {value!r}")
    if value < 0:
        raise GateError(f"{where}: negative count {value}")
    return value


def _as_tol(value: object, where: str) -> float:
    """Coerce ``value`` to a non-negative tolerance fraction, else fail closed."""
    if isinstance(value, bool) or not isinstance(value, (int, float)):
        raise GateError(f"{where}: expected a non-negative number, got {value!r}")
    tol = float(value)
    if tol < 0.0:
        raise GateError(f"{where}: negative tolerance {tol}")
    return tol


def _baseline_metrics(
    baseline: dict[str, object],
) -> tuple[dict[str, tuple[int, float]], float]:
    """Extract ``{name: (count, tol)}`` and the default tolerance from the baseline."""
    default_tol = _as_tol(
        baseline.get("tolerance_default", 0.0), "baseline.tolerance_default"
    )
    metrics_obj = baseline.get("metrics")
    if not isinstance(metrics_obj, dict) or not metrics_obj:
        raise GateError("baseline.metrics is missing or empty")
    out: dict[str, tuple[int, float]] = {}
    for name, spec in metrics_obj.items():
        if not isinstance(spec, dict):
            raise GateError(f"baseline.metrics.{name} is not an object")
        count = _as_count(spec.get("count"), f"baseline.metrics.{name}.count")
        tol = _as_tol(spec.get("tol", default_tol), f"baseline.metrics.{name}.tol")
        out[str(name)] = (count, tol)
    return out, default_tol


def _bench_metrics(bench: dict[str, object]) -> dict[str, int]:
    """Extract ``{name: count}`` from the bench output, fail-closed on bad shape."""
    metrics_obj = bench.get("metrics")
    if not isinstance(metrics_obj, dict) or not metrics_obj:
        raise GateError("bench output has no metrics object")
    return {
        str(name): _as_count(val, f"bench.metrics.{name}")
        for name, val in metrics_obj.items()
    }


def _print_advisory(bench: dict[str, object]) -> None:
    """Print the advisory wall-clock numbers. These NEVER affect the verdict."""
    advisory = bench.get("advisory_ns_per_op")
    if isinstance(advisory, dict):
        parts = [f"{k}={v}" for k, v in sorted(advisory.items())]
        print(f"[perf-gate] advisory wall-clock (NOT gated): {', '.join(parts)}")


def compare(baseline_path: str, bench_path: str) -> int:
    """Compare bench counts to baseline. Return an exit code (0/1/2)."""
    baseline = _read_json(baseline_path)
    bench = _read_json(bench_path)
    expected, _default_tol = _baseline_metrics(baseline)
    actual = _bench_metrics(bench)
    _print_advisory(bench)

    regressions: list[str] = []
    for name, (count, tol) in sorted(expected.items()):
        if name not in actual:
            raise GateError(f"bench output is missing baselined metric {name!r}")
        got = actual[name]
        # Integer-only band: allowed = floor(count * (1 + tol)). tol defaults to 0
        # (exact) for the fixed slice-1 workload, so any increase is a regression.
        allowed = int(count * (1.0 + tol))
        status = "OK" if got <= allowed else "REGRESSION"
        print(
            f"[perf-gate] {name}: baseline={count} tol={tol} allowed<={allowed} got={got} -> {status}"
        )
        if got > allowed:
            regressions.append(name)

    if regressions:
        print(
            f"[perf-gate] FAIL: work regressed on: {', '.join(regressions)}",
            file=sys.stderr,
        )
        return _EXIT_REGRESSION
    print("[perf-gate] PASS: all work counts within baseline band")
    return _EXIT_OK


def emit_baseline(bench_path: str) -> int:
    """Print a fresh baseline (tol 0, exact) from a bench output, for --update-baseline.

    Regenerating the baseline is a human-reviewed action: the perf_gate.sh wrapper
    only writes the result back after printing a review banner.
    """
    bench = _read_json(bench_path)
    metrics = _bench_metrics(bench)
    doc = {
        "tolerance_default": 0.0,
        "metrics": {
            name: {"count": count, "tol": 0.0}
            for name, count in sorted(metrics.items())
        },
    }
    print(json.dumps(doc, indent=2, sort_keys=True))
    return _EXIT_OK


def main(argv: list[str]) -> int:
    """CLI entry: ``compare.py <baseline> <bench>`` or ``compare.py --emit-baseline <bench>``."""
    try:
        if len(argv) == 3 and argv[1] == "--emit-baseline":
            return emit_baseline(argv[2])
        if len(argv) == 3:
            return compare(argv[1], argv[2])
    except GateError as exc:
        print(f"[perf-gate] FAIL (fail-closed): {exc}", file=sys.stderr)
        return _EXIT_FAIL
    print(
        f"usage: {argv[0]} <baseline.json> <bench_output.json>\n"
        f"       {argv[0]} --emit-baseline <bench_output.json>",
        file=sys.stderr,
    )
    return _EXIT_FAIL


if __name__ == "__main__":
    sys.exit(main(sys.argv))
