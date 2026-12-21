"""Simulate QEMU sending a burst before it can read the forwarded frames."""

from concurrent.futures import ThreadPoolExecutor
from contextlib import ExitStack
from socket import socketpair, SOL_SOCKET, SO_SNDBUF

from net_faults import buffered_output
from net_test_peer import receive_exact


def relay(source, target):
    with buffered_output(source, target) as send:
        for _ in range(256):
            data = receive_exact(source, 1024)
            if len(data) != 1024:
                raise RuntimeError("relay lost input")
            send(data)


def main():
    burst = b"".join(bytes([i]) * 1024 for i in range(256))
    with ExitStack() as stack:
        tx, source = socketpair()
        target, rx = socketpair()
        for sock in (tx, source, target, rx):
            stack.enter_context(sock)
            sock.settimeout(5)
        for sock in (tx, target):
            sock.setsockopt(SOL_SOCKET, SO_SNDBUF, 2048)
        with ThreadPoolExecutor(1) as pool:
            result = pool.submit(relay, source, target)
            tx.sendall(burst)
            if receive_exact(rx, len(burst)) != burst:
                raise RuntimeError("relay reordered or corrupted data")
            result.result()
    print("SMP_RELAY_BACKPRESSURE_OK")


if __name__ == "__main__":
    main()
