"""Loopback peers for the Entire guest's TCP and UDP integration test."""

import socket
import time
from concurrent.futures import ThreadPoolExecutor
from contextlib import ExitStack, contextmanager


def receive_exact(conn, size):
    data = b""
    while len(data) < size:
        part = conn.recv(size - len(data))
        if not part:
            break
        data += part
    return data


def check_elapsed(protocol, start):
    elapsed = time.monotonic() - start
    print(f"{protocol} wait observed by host: {elapsed * 1000:.0f} ms", flush=True)
    if not 0.17 <= elapsed < 2:
        raise RuntimeError(f"guest's 200 ms wait took {elapsed:.3f} seconds")


def udp_exchange(sock):
    data, peer = sock.recvfrom(1024)
    if data != b"probe":
        raise RuntimeError("unexpected UDP probe")
    sock.sendto(b"!", peer)
    data, sender = sock.recvfrom(1024)
    start = time.monotonic()
    if sender != peer or data != b"start":
        raise RuntimeError("unexpected UDP start")
    data, sender = sock.recvfrom(1024)
    if sender != peer or data != b"reply":
        raise RuntimeError("unexpected UDP request")
    check_elapsed("UDP", start)
    sock.sendto(b"pong", peer)


def tcp_exchange(listener):
    conn, _ = listener.accept()
    with conn:
        conn.settimeout(4)
        if receive_exact(conn, 5) != b"probe":
            raise RuntimeError("unexpected TCP probe")
        conn.sendall(b"!")
        if receive_exact(conn, 5) != b"start":
            raise RuntimeError("unexpected TCP start")
        start = time.monotonic()
        if receive_exact(conn, 5) != b"reply":
            raise RuntimeError("unexpected TCP request")
        check_elapsed("TCP", start)
        conn.sendall(b"pong")


@contextmanager
def network_peers(timeout, stress=False):
    with socket.socket(type=socket.SOCK_DGRAM) as udp, socket.socket() as tcp:
        tcp.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        for sock in (udp, tcp):
            sock.bind(("127.0.0.1", 15555))
            sock.settimeout(timeout)
        tcp.listen(32 if stress else 1)
        with ThreadPoolExecutor(2) as pool:
            futures = [pool.submit(udp_stress if stress else udp_exchange, udp),
                       pool.submit(tcp_stress if stress else tcp_exchange, tcp)]
            try:
                yield
            except BaseException:
                # The guest has exited. Wake any host endpoints still waiting.
                for sock in (udp, tcp):
                    try:
                        sock.shutdown(socket.SHUT_RDWR)
                    except OSError:
                        pass
                raise
            for future in futures:
                future.result()


def udp_stress(sock):
    data, peer = sock.recvfrom(1024)
    if data != b"go":
        raise RuntimeError("unexpected UDP stress request")
    for group in range(16):
        for index in range(group * 16, (group + 1) * 16):
            sock.sendto(b"ST" + bytes([index]) + bytes([index ^ 255]) * 477, peer)
        ack, sender = sock.recvfrom(1024)
        if sender != peer or ack != bytes([group]):
            raise RuntimeError(f"missing UDP burst receipt for group {group}")

    peers = {}
    for _ in range(32):
        tag, sender = sock.recvfrom(1024)
        if len(tag) != 1 or tag[0] >= 32 or tag[0] in peers or sender in peers.values():
            raise RuntimeError(f"invalid UDP flow registration {tag!r} from {sender}")
        peers[tag[0]] = sender
    command, control = sock.recvfrom(1024)
    if command != b"queue":
        raise RuntimeError(f"unexpected UDP queue request {command!r}")

    for seq in range(18):
        for tag, sender in peers.items():
            packet = b"" if seq == 0 else bytes([tag, seq])
            if seq > 1:
                packet += bytes([tag ^ seq ^ 255]) * (1198 + seq)
            sock.sendto(packet, sender)
            # Give the QEMU frame relay time to forward each batch.
            if tag % 4 == 3:
                time.sleep(0.006)
    sock.sendto(b"Q", control)
    if sock.recvfrom(1024) != (b"full", control):
        raise RuntimeError("guest failed to drain its UDP queues")
    for seq in range(150):
        sock.sendto(bytes([seq]) * 1472, peers[0])
        if seq % 4 == 3:
            time.sleep(0.006)
    sock.sendto(b"F", control)
    if sock.recvfrom(1024) != (b"again", control):
        raise RuntimeError("guest failed to handle UDP queue saturation")
    sock.sendto(b"R", peers[0])
    sock.sendto(b"unread", peers[0])
    sock.sendto(b"R", control)


def tcp_stress(listener):
    conn, _ = listener.accept()
    with conn:
        conn.settimeout(12)
        if receive_exact(conn, 2) != b"go":
            raise RuntimeError("unexpected TCP stress request")
        pattern = bytes((i ^ (i >> 8)) & 255 for i in range(128 * 1024))
        conn.sendall(pattern)
        if receive_exact(conn, len(pattern)) != pattern:
            raise RuntimeError("TCP echo differed from the original stream")
        conn.shutdown(socket.SHUT_WR)

    # Hold all peers open before releasing the guest to write on any of them.
    with ExitStack() as stack:
        peers = {}
        for _ in range(32):
            conn = stack.enter_context(listener.accept()[0])
            conn.settimeout(12)
            tag = receive_exact(conn, 1)
            if not tag or tag[0] >= 32 or tag in peers:
                raise RuntimeError(f"unexpected concurrent TCP tag {tag!r}")
            peers[tag] = conn
        for tag, conn in peers.items():
            conn.sendall(tag)
        size = 32 * 1024 + 37
        for tag, conn in peers.items():
            if receive_exact(conn, size) != tag + pattern[1:size]:
                raise RuntimeError(f"corrupt TCP stream for peer {tag[0]}")
        for tag, conn in peers.items():
            conn.sendall(bytes([tag[0] + 32]))

        drain = stack.enter_context(listener.accept()[0])
        drain.settimeout(12)
        if receive_exact(drain, 2) != b"go" or receive_exact(drain, len(pattern)) != pattern:
            raise RuntimeError("TCP close discarded queued bytes")
        if drain.recv(1):
            raise RuntimeError("expected EOF after the queued data")
        peers[b"\x00"].sendall(b"D")
