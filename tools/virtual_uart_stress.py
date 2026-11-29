#!/usr/bin/env python3
"""Create a pseudo-terminal UART and send numbered records for stress testing."""

import argparse
import os
import pty
import select
import sys
import time
import tty
from typing import Optional, Tuple


def build_batch(sequence: int, record_size: int, target_size: int) -> Tuple[bytes, int]:
    batch = bytearray()
    while len(batch) < target_size:
        prefix = f"seq={sequence % 10_000_000_000:010d} ".encode("ascii")
        fill_size = record_size - len(prefix) - 1
        fill_byte = ord("A") + sequence % 26
        batch.extend(prefix)
        batch.extend(bytes([fill_byte]) * fill_size)
        batch.append(ord("\n"))
        sequence += 1
    return bytes(batch), sequence


def write_all(fd: int, data: bytes, deadline: Optional[float]) -> int:
    remaining = memoryview(data)
    total_written = 0

    while remaining:
        if deadline is not None and time.monotonic() >= deadline:
            break

        try:
            written = os.write(fd, remaining)
        except BlockingIOError:
            timeout = 0.1
            if deadline is not None:
                timeout = max(0.0, min(timeout, deadline - time.monotonic()))
            if timeout == 0.0:
                break
            select.select([], [fd], [], timeout)
            continue

        if written == 0:
            select.select([], [fd], [], 0.1)
            continue

        total_written += written
        remaining = remaining[written:]

    return total_written


def run_stress_test(master_fd: int, args: argparse.Namespace) -> None:
    started = time.monotonic()
    deadline = started + args.duration if args.duration > 0 else None
    next_write_time = started
    last_report_time = started
    bytes_sent = 0
    sequence = 0
    batch_size = 4096 if args.bytes_per_second == 0 else min(
        4096, max(args.record_size, args.bytes_per_second // 50)
    )

    try:
        while deadline is None or time.monotonic() < deadline:
            batch, sequence = build_batch(sequence, args.record_size, batch_size)

            if args.bytes_per_second > 0:
                now = time.monotonic()
                delay = max(0.0, next_write_time - now)
                if deadline is not None:
                    delay = min(delay, max(0.0, deadline - now))
                if delay > 0:
                    time.sleep(delay)
                if deadline is not None and time.monotonic() >= deadline:
                    break

            written = write_all(master_fd, batch, deadline)
            bytes_sent += written
            now = time.monotonic()

            if args.bytes_per_second > 0:
                next_write_time += written / args.bytes_per_second
                if next_write_time < now:
                    next_write_time = now

            if written < len(batch):
                break

            if now - last_report_time >= 1.0:
                elapsed = now - started
                print(
                    f"{bytes_sent} bytes sent ({bytes_sent / elapsed:.0f} B/s)",
                    file=sys.stderr,
                    flush=True,
                )
                last_report_time = now
    except KeyboardInterrupt:
        pass
    finally:
        elapsed = max(time.monotonic() - started, 1e-9)
        print(
            f"Stopped after {elapsed:.1f}s; sent {bytes_sent} bytes "
            f"({bytes_sent / elapsed:.0f} B/s).",
            file=sys.stderr,
            flush=True,
        )


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--bytes-per-second",
        type=int,
        default=11520,
        help="Target rate; 0 sends as fast as the receiver allows (default: 11520).",
    )
    parser.add_argument(
        "--duration",
        type=float,
        default=0,
        help="Run time in seconds; 0 runs until Ctrl-C (default: 0).",
    )
    parser.add_argument(
        "--record-size",
        type=int,
        default=64,
        help="Bytes per newline-terminated record, including the newline (default: 64).",
    )
    args = parser.parse_args()

    if args.bytes_per_second < 0:
        parser.error("--bytes-per-second must be zero or greater")
    if args.duration < 0:
        parser.error("--duration must be zero or greater")
    if args.record_size < 16:
        parser.error("--record-size must be at least 16")

    master_fd, slave_fd = pty.openpty()
    try:
        tty.setraw(slave_fd)
        os.set_blocking(master_fd, False)
        print(f"Virtual UART device: {os.ttyname(slave_fd)}", flush=True)
        run_stress_test(master_fd, args)
    finally:
        os.close(master_fd)
        os.close(slave_fd)


if __name__ == "__main__":
    main()
