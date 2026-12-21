"""Deterministic Ethernet frame faults on QEMU's guest network path."""

from queue import Full, Queue
import socket
import struct
import tempfile
import time
from concurrent.futures import ThreadPoolExecutor
from contextlib import contextmanager, closing, ExitStack
from pathlib import Path

from net_test_peer import receive_exact


def perturb_frames(source, send, toward_guest):
    tcp_frames = udp_frames = 0
    dropped_tcp = dropped_udp = reordered_tcp = reordered_udp = False
    held_tcp = held_udp = None
    lost_sequence = None
    parallel_send = False
    retry_times = []
    while header := receive_exact(source, 4):
        size = struct.unpack("!I", header)[0]
        frame = receive_exact(source, size)
        if len(frame) != size:
            raise RuntimeError("truncated QEMU network frame")
        if frame[12:14] == b"\x08\x00":
            transport = 14 + (frame[14] & 15) * 4
            if frame[23] == 6 and int.from_bytes(frame[16:18], "big") > (
                transport - 14 + (frame[transport + 12] >> 4) * 4
            ):
                if not toward_guest:
                    payload_size = int.from_bytes(frame[16:18], "big") - (
                        transport - 14 + (frame[transport + 12] >> 4) * 4
                    )
                    sequence = frame[transport + 4:transport + 8]
                    if payload_size > 2 and lost_sequence is None:
                        lost_sequence = sequence
                    if sequence == lost_sequence and len(retry_times) < 3:
                        retry_times.append(time.monotonic())
                        if len(retry_times) < 3:
                            continue
                        dropped_tcp = True
                    elif lost_sequence is not None and len(retry_times) == 1:
                        parallel_send = True
                    send(header + frame)
                    continue
                tcp_frames += 1
                if tcp_frames == 2:
                    dropped_tcp = True
                    continue
                if tcp_frames == 4:
                    held_tcp = header + frame
                    continue
                if held_tcp:
                    send(header + frame + held_tcp)
                    held_tcp = None
                    reordered_tcp = True
                    continue
            if toward_guest and frame[23] == 17 and frame[transport + 8:transport + 10] == b"ST":
                udp_frames += 1
                if udp_frames == 2:
                    dropped_udp = True
                    continue
                if udp_frames == 3:
                    held_udp = header + frame
                    continue
                if held_udp:
                    send(header + frame + held_udp)
                    held_udp = None
                    reordered_udp = True
                    continue
        send(header + frame)

    if not toward_guest:
        if not dropped_tcp or not parallel_send:
            raise RuntimeError("expected multiple TCP segments in flight and two retries")
        first, second, third = retry_times
        print(f"Observed multiple segments in flight and TCP retries after "
              f"{second - first:.3f}s and {third - second:.3f}s", flush=True)
        return
    if not all((dropped_tcp, dropped_udp, reordered_tcp, reordered_udp)):
        raise RuntimeError("QEMU run did not exercise all configured frame faults")
    print("Dropped 1 incoming TCP data segment and 1 UDP datagram; reordered 1 pair each", flush=True)


@contextmanager
def buffered_output(source, target):
    # QEMU can fill the outgoing chardev before its event loop reads the
    # returned frames. Keep draining it even when the reverse write blocks.
    # A single writer preserves the exact order chosen by the fault injector.
    pending = Queue(maxsize=2048)
    target.settimeout(5)

    def send(data):
        try:
            pending.put_nowait(data)
        except Full:
            raise RuntimeError("QEMU frame relay backlog exceeded") from None

    def writer():
        while (data := pending.get()) is not None:
            try:
                target.sendall(data)
            except OSError:
                source.shutdown(socket.SHUT_RD)
                raise

    with ThreadPoolExecutor(1) as pool:
        result = pool.submit(writer)
        try:
            yield send
        finally:
            pending.put(None, timeout=5)
            result.result()


def relay(outgoing, incoming, toward_guest):
    with closing(outgoing.accept()[0]) as source, closing(incoming.accept()[0]) as target:
        with buffered_output(source, target) as send:
            perturb_frames(source, send, toward_guest)


@contextmanager
def frame_faults(timeout):
    with tempfile.TemporaryDirectory(prefix="entire-net-", dir="/tmp") as directory:
        with ExitStack() as stack, ThreadPoolExecutor(2) as pool:
            options = []
            results = []
            for direction in ("tx", "rx"):
                sockets = []
                for endpoint in ("out", "in"):
                    name = f"{direction}-{endpoint}"
                    path = str(Path(directory) / name)
                    sock = stack.enter_context(socket.socket(socket.AF_UNIX))
                    sock.bind(path)
                    sock.listen(1)
                    sock.settimeout(timeout)
                    sockets.append(sock)
                    options += ["-chardev", f"socket,id={name},path={path}"]
                # Directions are relative to the QEMU backend.
                options += [
                    "-object",
                    f"filter-redirector,id=fault-{direction},netdev=u0,queue={direction},"
                    f"outdev={direction}-out,indev={direction}-in",
                ]
                results.append(pool.submit(relay, *sockets, direction == "tx"))
            yield options
            for result in results:
                result.result()
