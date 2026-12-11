#!/usr/bin/env python3
"""Loopback-only byte-stream delay/rate emulator; never modifies host networking.

Each direction has a shared rate schedule across connections. Reading and delayed
delivery are separate tasks, so RTT delay does not impose stop-and-wait throughput
on every chunk. This is application-level emulation, not kernel packet shaping.
"""
import argparse
import asyncio
import signal
import time


class Pacer:
    def __init__(self, bytes_per_second):
        self.rate = bytes_per_second
        self.available = 0.0

    def reserve(self, arrival, delay, size, now=None):
        now = time.monotonic() if now is None else now
        delivery = max(arrival + delay, self.available, now)
        self.available = delivery + size / self.rate
        return delivery


async def relay(reader, writer, pacer, delay):
    queue = asyncio.Queue(maxsize=8)

    async def receive():
        while True:
            data = await reader.read(65536)
            await queue.put((time.monotonic(), data))
            if not data:
                return

    async def deliver():
        while True:
            arrival, data = await queue.get()
            if not data:
                if writer.can_write_eof():
                    writer.write_eof()
                return
            at = pacer.reserve(arrival, delay, len(data))
            await asyncio.sleep(max(0, at - time.monotonic()))
            writer.write(data)
            await writer.drain()

    async with asyncio.TaskGroup() as group:
        group.create_task(receive())
        group.create_task(deliver())


async def serve(args):
    upstream_pacer = Pacer(args.bytes_per_second)
    downstream_pacer = Pacer(args.bytes_per_second)
    delay = args.rtt_ms / 2000.0
    active = set()

    async def connection(reader, writer):
        if len(active) >= 16:
            writer.close()
            return
        task = asyncio.current_task(); active.add(task)
        remote = None
        try:
            source, remote = await asyncio.open_connection("127.0.0.1", args.upstream_port)
            async with asyncio.TaskGroup() as group:
                group.create_task(relay(reader, remote, upstream_pacer, delay))
                group.create_task(relay(source, writer, downstream_pacer, delay))
        except (Exception, asyncio.CancelledError):
            pass
        finally:
            writer.close()
            if remote:
                remote.close()
            active.discard(task)

    server = await asyncio.start_server(connection, "127.0.0.1", 0)
    stop = asyncio.Event()
    loop = asyncio.get_running_loop()
    for signum in (signal.SIGINT, signal.SIGTERM):
        loop.add_signal_handler(signum, stop.set)
    print(f"port={server.sockets[0].getsockname()[1]}", flush=True)
    async with server:
        await stop.wait()
    for task in list(active):
        task.cancel()
    if active:
        await asyncio.gather(*active, return_exceptions=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--upstream-port", type=int, required=True)
    parser.add_argument("--rtt-ms", type=float, required=True)
    parser.add_argument("--bytes-per-second", type=float, required=True)
    args = parser.parse_args()
    if not 1 <= args.upstream_port <= 65535 or not 0 <= args.rtt_ms <= 10000 or not args.bytes_per_second > 0:
        parser.error("invalid link profile")
    asyncio.run(serve(args))


if __name__ == "__main__":
    main()
