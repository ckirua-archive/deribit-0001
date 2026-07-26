#!/usr/bin/env python3
"""Analyze captured basis observations without contacting an exchange.

The input is JSONL with ``basis_observation_v1`` observations.  Observations
are staged in a temporary SQLite database so input is consumed a line at a
time while future observations can be looked up independently of input size
or ordering.  This program only reads the capture and writes aggregate JSONL;
it never places, changes, or authorizes orders.
"""

from __future__ import annotations

import argparse
import datetime as _datetime
import json
import math
import sqlite3
import sys
import tempfile
from dataclasses import dataclass
from typing import IO, Any, Iterator, Optional

_SCHEMA = "basis_observation_v1"
_BPS_PER_FRACTION = 10_000.0


@dataclass
class _Stats:
    count: int = 0
    mean: float = 0.0
    m2: float = 0.0
    minimum: float = math.inf
    maximum: float = -math.inf
    positives: int = 0

    def add(self, value: float) -> None:
        self.count += 1
        delta = value - self.mean
        self.mean += delta / self.count
        self.m2 += delta * (value - self.mean)
        self.minimum = min(self.minimum, value)
        self.maximum = max(self.maximum, value)
        if value > 0.0:
            self.positives += 1

    def output(self) -> dict[str, Optional[float] | int]:
        if self.count == 0:
            return {
                "valid_count": 0,
                "mean": None,
                "std": None,
                "min": None,
                "max": None,
                "positive_rate": None,
            }
        variance = max(0.0, self.m2 / self.count)
        return {
            "valid_count": self.count,
            "mean": self.mean,
            "std": math.sqrt(variance),
            "min": self.minimum,
            "max": self.maximum,
            "positive_rate": self.positives / self.count,
        }
    
@dataclass
class _OutcomeStats:
    outcome_count: int = 0
    accepted_count: int = 0
    rejected_count: int = 0
    open_count: int = 0
    partial_count: int = 0
    filled_count: int = 0
    terminal_count: int = 0
    hedge_accepted_count: int = 0
    dated_accepted_count: int = 0
    hedge_filled_count: int = 0
    dated_filled_count: int = 0

    def add(self, role: str, accepted: bool, state: str) -> None:
        self.outcome_count += 1
        if accepted:
            self.accepted_count += 1
            if role == "hedge":
                self.hedge_accepted_count += 1
            else:
                self.dated_accepted_count += 1
        else:
            self.rejected_count += 1

        if state in {"open", "untriggered"}:
            self.open_count += 1
        if state in {"partial", "partially_filled", "partially-filled", "partiallyfilled"}:
            self.partial_count += 1
        if state == "filled":
            self.filled_count += 1
            if role == "hedge":
                self.hedge_filled_count += 1
            else:
                self.dated_filled_count += 1
        if state in {
            "filled",
            "cancelled",
            "canceled",
            "rejected",
            "expired",
            "invalidated",
        }:
            self.terminal_count += 1

    def output(self) -> dict[str, Optional[float] | int]:
        hedge_rate = (
            self.hedge_filled_count / self.hedge_accepted_count
            if self.hedge_accepted_count
            else None
        )
        dated_rate = (
            self.dated_filled_count / self.dated_accepted_count
            if self.dated_accepted_count
            else None
        )
        return {
            "outcome_count": self.outcome_count,
            "accepted_count": self.accepted_count,
            "rejected_count": self.rejected_count,
            "open_count": self.open_count,
            "partial_count": self.partial_count,
            "filled_count": self.filled_count,
            "terminal_count": self.terminal_count,
            "hedge_accepted_count": self.hedge_accepted_count,
            "dated_accepted_count": self.dated_accepted_count,
            "hedge_filled_count": self.hedge_filled_count,
            "dated_filled_count": self.dated_filled_count,
            "hedge_completion_rate": hedge_rate,
            "dated_completion_rate": dated_rate,
        }


def _finite_number(value: Any) -> Optional[float]:
    """Return a finite JSON number as float, otherwise None."""
    if isinstance(value, bool) or not isinstance(value, (int, float)):
        return None
    try:
        number = float(value)
    except (OverflowError, ValueError):
        return None
    return number if math.isfinite(number) else None


def _parse_constant(_: str) -> Any:
    # JSON's NaN/Infinity extensions are rejected rather than entering the
    # capture as values that can contaminate aggregate statistics.
    raise ValueError("non-finite JSON constant")


def _decode(line: str) -> Any:
    try:
        return json.loads(line, parse_constant=_parse_constant)
    except (TypeError, ValueError, json.JSONDecodeError):
        return None


def _observation_value(value: Any) -> Optional[tuple[float, str, float]]:
    if not isinstance(value, dict) or value.get("schema", _SCHEMA) != _SCHEMA:
        # Older captures may omit schema; an explicitly different schema is
        # not safe to interpret as a basis observation.
        return None
    if value.get("accepted") is not True:
        return None
    timestamp = _finite_number(value.get("timestamp_ms", value.get("ts_ms")))
    instrument = value.get("dated_instrument")
    if timestamp is None or not isinstance(instrument, str) or not instrument:
        return None
    basis = _finite_number(value.get("basis_fraction"))
    if basis is None or basis <= 0.0:
        return None
    return timestamp, instrument, basis


def _observation(line: str) -> Optional[tuple[float, str, float]]:
    return _observation_value(_decode(line))


_OUTCOME_SCHEMA = "basis_order_outcome_v1"
_OUTCOME_STATES = {
    "open",
    "untriggered",
    "partial",
    "partially_filled",
    "partially-filled",
    "partiallyfilled",
    "filled",
    "cancelled",
    "canceled",
    "rejected",
    "expired",
    "invalidated",
}


def _outcome_value(
    value: Any,
) -> Optional[tuple[float, str, str, bool, str, float]]:
    if not isinstance(value, dict) or value.get("schema") != _OUTCOME_SCHEMA:
        return None
    timestamp = _finite_number(value.get("timestamp_ms"))
    asset = value.get("asset")
    instrument = value.get("dated_instrument", value.get("instrument"))
    role = value.get("role")
    accepted = value.get("accepted")
    state = value.get("state")
    side = value.get("side")
    price_usd = _finite_number(value.get("price_usd"))
    amount_usd = _finite_number(value.get("amount_usd"))
    filled_amount_usd = _finite_number(value.get("filled_amount_usd"))
    purpose = value.get("purpose")
    if (
        timestamp is None
        or not isinstance(asset, str)
        or not asset
        or not isinstance(instrument, str)
        or not instrument
        or role not in {"hedge", "dated"}
        or not isinstance(accepted, bool)
        or not isinstance(state, str)
        or not isinstance(side, str)
        or not side
        or price_usd is None
        or amount_usd is None
        or filled_amount_usd is None
        or not isinstance(purpose, str)
        or not purpose
    ):
        return None
    normalized_state = state.casefold()
    if normalized_state not in _OUTCOME_STATES:
        return None
    return timestamp, instrument, role, accepted, normalized_state, filled_amount_usd


def _outcome(line: str) -> Optional[tuple[float, str, str, bool, str, float]]:
    return _outcome_value(_decode(line))


def _stage(stream: IO[str], connection: sqlite3.Connection) -> int:
    inserted = 0
    observation_rows: list[tuple[float, str, Optional[float]]] = []
    outcome_rows: list[tuple[float, str, str, int, str, float]] = []

    def flush() -> None:
        nonlocal inserted
        if observation_rows:
            connection.executemany(
                "INSERT INTO observations (ts_ms, dated_instrument, basis_fraction) "
                "VALUES (?, ?, ?)",
                observation_rows,
            )
            inserted += len(observation_rows)
            observation_rows.clear()
        if outcome_rows:
            connection.executemany(
                "INSERT INTO outcomes "
                "(ts_ms, instrument, role, accepted, state, filled_amount_usd) "
                "VALUES (?, ?, ?, ?, ?, ?)",
                outcome_rows,
            )
            outcome_rows.clear()

    for line in stream:
        value = _decode(line)
        parsed_observation = _observation_value(value)
        if parsed_observation is not None:
            observation_rows.append(parsed_observation)
        parsed_outcome = _outcome_value(value)
        if parsed_outcome is not None:
            timestamp, instrument, role, accepted, state, filled_amount_usd = parsed_outcome
            outcome_rows.append(
                (timestamp, instrument, role, int(accepted), state, filled_amount_usd)
            )
        if len(observation_rows) + len(outcome_rows) >= 512:
            flush()
    flush()
    connection.commit()
    return inserted


def _bucket_start_utc(timestamp_ms: float, bucket_s: float) -> tuple[int, Optional[str]]:
    # Floor, rather than truncate, also gives correct UTC buckets for dates
    # before the Unix epoch.
    bucket_start_s = math.floor(timestamp_ms / 1000.0 / bucket_s) * bucket_s
    bucket_start_ms_float = bucket_start_s * 1000.0
    bucket_start_ms = (
        int(round(bucket_start_ms_float))
        if math.isfinite(bucket_start_ms_float)
        else int(bucket_start_s) * 1000
    )
    try:
        instant = _datetime.datetime.fromtimestamp(
            bucket_start_s, tz=_datetime.timezone.utc
        )
    except (OverflowError, OSError, ValueError):
        # A finite but out-of-range epoch is still safe to aggregate.  There
        # is no representable ISO UTC string for it, so retain the exact
        # numeric UTC bucket and use JSON null for the presentation form.
        return bucket_start_ms, None
    return (
        bucket_start_ms,
        instant.isoformat(timespec="milliseconds").replace("+00:00", "Z"),
    )


def analyze(
    stream: IO[str],
    *,
    horizon_s: float,
    bucket_s: float,
    fee_bps: float,
    slippage_bps: float,
) -> Iterator[dict[str, Any]]:
    """Yield aggregate rows for the observations in *stream*."""
    with tempfile.TemporaryDirectory(prefix="net-edge-") as directory:
        connection = sqlite3.connect(f"{directory}/observations.sqlite3")
        try:
            connection.execute(
                "CREATE TABLE observations ("
                "seq INTEGER PRIMARY KEY, ts_ms REAL NOT NULL, "
                "dated_instrument TEXT NOT NULL, basis_fraction REAL)"
            )
            connection.execute(
                "CREATE INDEX observations_instrument_time "
                "ON observations (dated_instrument, ts_ms, seq)"
            )
            connection.execute(
                "CREATE TABLE outcomes ("
                "seq INTEGER PRIMARY KEY, ts_ms REAL NOT NULL, "
                "instrument TEXT NOT NULL, role TEXT NOT NULL, "
                "accepted INTEGER NOT NULL, state TEXT NOT NULL, "
                "filled_amount_usd REAL NOT NULL)"
            )
            connection.execute(
                "CREATE INDEX outcomes_instrument_time "
                "ON outcomes (instrument, ts_ms, seq)"
            )
            _stage(stream, connection)

            # Keep only aggregate state in memory.  SQLite's indexed lookup
            # selects the latest timestamp and, for equal timestamps, the
            # latest captured row.  The current row is excluded for horizon=0
            # because a row cannot be its own future observation.
            groups: dict[tuple[int, str], tuple[int, _Stats, _OutcomeStats]] = {}
            query = (
                "SELECT ts_ms, dated_instrument, seq FROM observations "
                "ORDER BY seq"
            )
            future_query = (
                "SELECT basis_fraction FROM observations "
                "WHERE dated_instrument = ? AND ts_ms >= ? AND seq <> ? "
                "ORDER BY ts_ms DESC, seq DESC LIMIT 1"
            )
            horizon_ms = horizon_s * 1000.0
            for timestamp_ms, instrument, sequence in connection.execute(query):
                key_bucket, _ = _bucket_start_utc(timestamp_ms, bucket_s)
                key = (key_bucket, instrument)
                current = groups.get(key)
                if current is None:
                    current = (0, _Stats(), _OutcomeStats())
                    groups[key] = current
                total, stats, outcome_stats = current
                total += 1
                future_threshold = timestamp_ms + horizon_ms
                future_row = None
                if math.isfinite(future_threshold):
                    future_row = connection.execute(
                        future_query,
                        (instrument, future_threshold, sequence),
                    ).fetchone()
                if future_row is not None:
                    future_basis = _finite_number(future_row[0])
                    if future_basis is not None:
                        net_edge_bps = (
                            future_basis * _BPS_PER_FRACTION
                            - fee_bps
                            - slippage_bps
                        )
                        if math.isfinite(net_edge_bps):
                            stats.add(net_edge_bps)
                groups[key] = (total, stats, outcome_stats)

            outcome_query = (
                "SELECT ts_ms, instrument, role, accepted, state "
                "FROM outcomes ORDER BY seq"
            )
            for timestamp_ms, instrument, role, accepted, state in connection.execute(
                outcome_query
            ):
                key_bucket, _ = _bucket_start_utc(timestamp_ms, bucket_s)
                key = (key_bucket, instrument)
                current = groups.get(key)
                if current is None:
                    current = (0, _Stats(), _OutcomeStats())
                total, stats, outcome_stats = current
                outcome_stats.add(role, bool(accepted), state)
                groups[key] = (total, stats, outcome_stats)

            # Sorting makes output reproducible while retaining one JSON object
            # per line and no human-readable/status output.
            for (bucket_ms, instrument), (
                total,
                stats,
                outcome_stats,
            ) in sorted(groups.items(), key=lambda item: (item[0][0], item[0][1])):
                _, bucket_utc = _bucket_start_utc(bucket_ms, bucket_s)
                row: dict[str, Any] = {
                    "bucket_start_ms": bucket_ms,
                    "bucket_start_utc": bucket_utc,
                    "dated_instrument": instrument,
                    "horizon_s": horizon_s,
                    "count": total,
                }
                row.update(stats.output())
                row.update(outcome_stats.output())
                yield row
        finally:
            connection.close()


def _finite_cli(value: str) -> float:
    try:
        number = float(value)
    except ValueError as error:
        raise argparse.ArgumentTypeError("must be a number") from error
    if not math.isfinite(number):
        raise argparse.ArgumentTypeError("must be finite")
    return number


def _nonnegative_cli(value: str) -> float:
    number = _finite_cli(value)
    if number < 0.0:
        raise argparse.ArgumentTypeError("must be non-negative")
    return number


def _positive_cli(value: str) -> float:
    number = _finite_cli(value)
    if number <= 0.0:
        raise argparse.ArgumentTypeError("must be greater than zero")
    return number


def _parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(
        description="Aggregate future basis net-edge labels from basis JSONL."
    )
    parser.add_argument("--input", "-i", default="-", metavar="PATH")
    parser.add_argument("--output", "-o", default="-", metavar="PATH")
    parser.add_argument("--horizon-s", type=_nonnegative_cli, default=60.0)
    parser.add_argument("--bucket-s", type=_positive_cli, default=60.0)
    parser.add_argument("--fee-bps", type=_finite_cli, default=0.0)
    parser.add_argument("--slippage-bps", type=_finite_cli, default=0.0)
    return parser


def main(argv: Optional[list[str]] = None) -> int:
    args = _parser().parse_args(argv)
    input_stream: IO[str]
    output_stream: IO[str]
    close_input = False
    close_output = False
    try:
        if args.input == "-":
            input_stream = sys.stdin
        else:
            input_stream = open(args.input, "r", encoding="utf-8")
            close_input = True
        if args.output == "-":
            output_stream = sys.stdout
        else:
            output_stream = open(args.output, "w", encoding="utf-8")
            close_output = True

        for row in analyze(
            input_stream,
            horizon_s=args.horizon_s,
            bucket_s=args.bucket_s,
            fee_bps=args.fee_bps,
            slippage_bps=args.slippage_bps,
        ):
            output_stream.write(json.dumps(row, sort_keys=True, allow_nan=False))
            output_stream.write("\n")
        output_stream.flush()
    finally:
        if close_input:
            input_stream.close()
        if close_output:
            output_stream.close()
    return 0


if __name__ == "__main__":
    main()
