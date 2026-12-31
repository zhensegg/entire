"""Interoperate with the guest TLS stack over private QEMU user networks."""

import argparse
import concurrent.futures
import contextlib
import os
from pathlib import Path
import shlex
import shutil
import socket
import ssl
import subprocess
import tempfile
import time

from disk_test_image import disk_options


def openssl(work, *args):
    command = os.getenv("OPENSSL", "openssl")
    brew = Path("/opt/homebrew/opt/openssl@3/bin/openssl")
    if "OPENSSL" not in os.environ and brew.exists():
        command = str(brew)
    subprocess.run([command, *args], cwd=work, check=True, stdout=subprocess.DEVNULL,
                   stderr=subprocess.PIPE)


def credentials(work):
    for ca in ("ca", "other"):
        openssl(work, "req", "-new", "-x509", "-nodes", "-newkey", "ec",
                "-pkeyopt", "ec_paramgen_curve:prime256v1", "-days", "5",
                "-subj", f"/CN=Entire {ca}", "-addext", "basicConstraints=critical,CA:TRUE",
                "-addext", "keyUsage=critical,keyCertSign,cRLSign",
                "-keyout", ca+".key", "-out", ca+".crt")
    for name, usage, issuer in (("server", "serverAuth", "ca"), ("client", "clientAuth", "ca"),
                                ("cn", "serverAuth", "ca"), ("rsa", "serverAuth", "ca"), ("foreign", "clientAuth", "other")):
        key = ["rsa:2048"] if name == "rsa" else ["ec", "-pkeyopt", "ec_paramgen_curve:prime256v1"]
        openssl(work, "req", "-new", "-nodes", "-newkey", *key, "-subj", "/CN=localhost",
                "-keyout", name+".key", "-out", "request")
        (work / "extensions").write_text("basicConstraints=critical,CA:FALSE\n"
            "keyUsage=critical,digitalSignature\n" + ("" if name == "cn" else "subjectAltName=DNS:localhost\n") +
            f"extendedKeyUsage={usage}\n")
        openssl(work, "x509", "-req", "-in", "request", "-days", "2", "-CA", issuer+".crt",
                "-CAkey", issuer+".key", "-CAcreateserial", "-extfile", "extensions",
                "-out", name+".crt")


def install(disk, src, dst, mode="0100644", uid=0):
    for cmd in (f"rm /etc/{dst}", f"write {src} /etc/{dst}", f"sif /etc/{dst} uid {uid}",
                f"sif /etc/{dst} gid 0", f"sif /etc/{dst} mode {mode}"):
        subprocess.run(["debugfs", "-w", "-R", cmd, disk], check=True, cwd=disk.parent,
                       stderr=subprocess.PIPE, stdout=subprocess.PIPE)


def fixture(args, work, options, key="server.key", mode="0100400", cert="server.crt"):
    disk = work / "test.img"
    shutil.copyfile(args.image, disk)
    (work / "manifest").write_text("https httpsd id=65532 type=notify restart=never "
        "timeout=30000 memory=48 fds=64" + (" -- " + options if options else "") + "\n")
    (work / "policy").write_text("default in drop\ndefault out allow\n"
                                "allow in any state=established\nallow in tcp dport=8443\n")
    install(disk, "manifest", "services.conf")
    install(disk, "policy", "firewall.conf", "0100600")
    install(disk, "ca.crt", "tls-ca.crt")
    install(disk, cert, "tls.crt")
    install(disk, key, "tls.key", mode, 65532)
    return disk


@contextlib.contextmanager
def guest(args, disk, cpus, marker=b"httpsd: ready port=8443", cpu="max"):
    serial = disk.parent / "serial"
    serial.unlink(missing_ok=True)
    with socket.socket() as sock:
        sock.bind(("127.0.0.1", 0))
        port = sock.getsockname()[1]
    command = [os.getenv("ENTIRE_QEMU", "qemu-system-x86_64"), "-display", "none", "-m", "128",
               "-no-reboot", "-monitor", "none", "-cpu", cpu, "-smp", str(cpus),
               "-kernel", args.kernel, "-serial", f"file:{serial}",
               "-append", f"disk={args.disk} services", "-device", "e1000,netdev=u0", "-netdev",
               f"user,id=u0,restrict=on,hostfwd=tcp:127.0.0.1:{port}-:8443",
               *disk_options(str(disk).replace(",", ",,"), args.disk)]
    with subprocess.Popen(command) as vm:
        try:
            until = time.monotonic() + 30
            while time.monotonic() < until and vm.poll() is None:
                lines = serial.read_bytes().splitlines() if serial.exists() else []
                if marker in lines and f"entire: cpus={cpus}".encode() in lines:
                    break
                if b"httpsd: TLS initialization failed" in lines:
                    raise RuntimeError("unexpected TLS startup failure")
                if b"httpsd: ready port=8443" in lines and marker != b"httpsd: ready port=8443":
                    raise RuntimeError("service started with unusable credentials or CPU")
                time.sleep(.04)
            else:
                raise RuntimeError(f"missing marker {marker!r}")
            yield ("127.0.0.1", port)
            if args.serve:
                try:
                    code = vm.wait()
                    raise RuntimeError(f"HTTPS guest exited with status {code}")
                except KeyboardInterrupt:
                    pass
        except Exception:
            if serial.exists():
                print(serial.read_text(errors="replace")[-1700:])
            raise
        finally:
            vm.terminate()


def exchange(work, address, version="TLSv1.3", identity=None, host="localhost", cipher=None):
    ctx = ssl.create_default_context(cafile=str(work / "ca.crt"))
    ctx.minimum_version = ctx.maximum_version = getattr(ssl.TLSVersion, version.replace(".", "_"))
    ctx.set_alpn_protocols(["http/1.1"])
    if cipher:
        ctx.set_ciphers(cipher)
    if identity:
        ctx.load_cert_chain(work / (identity + ".crt"), work / (identity + ".key"))
    with socket.create_connection(address, timeout=12) as raw:
        with ctx.wrap_socket(raw, server_hostname=host, suppress_ragged_eofs=False) as tls:
            if tls.version() != version or tls.selected_alpn_protocol() != "http/1.1":
                raise RuntimeError("unexpected version or ALPN")
            tls.sendall(b"GET /hea")
            tls.sendall(b"lth HTTP/1.1\r\nHost: localhost\r\n\r\n")
            reply = bytearray()
            while chunk := tls.recv(4096):
                reply.extend(chunk)
            if not reply.startswith(b"HTTP/1.1 200 OK\r\n") or not reply.endswith(b"\r\n\r\nok\n"):
                raise RuntimeError(f"invalid response {reply[:100]!r}")


@contextlib.contextmanager
def client_guest(args, work, case, port):
    disk = work / "client.img"
    shutil.copyfile(args.image, disk)
    serial = work / "client.log"
    serial.unlink(missing_ok=True)
    hostname = "wrong.invalid" if case == "name" else "localhost"
    ca = "other" if case == "issuer" else "ca"
    install(disk, ca+".crt", "tls-ca.crt")
    identity = ""
    if case == "mutual":
        install(disk, "client.crt", "client.crt")
        install(disk, "client.key", "client.key", "0100400", 65531)
        identity = " /etc/client.crt /etc/client.key"
    (work / "fetch").write_text("fetch tlsget id=65531 type=oneshot restart=never "
        f"timeout=30000 -- 10.0.2.2 {port} {hostname} /etc/tls-ca.crt{identity}\n")
    install(disk, "fetch", "services.conf")
    clock = []
    if case in ("expired", "future"):
        from datetime import datetime, timedelta, timezone
        date = datetime.now(timezone.utc) + timedelta(days=4 if case == "expired" else -2)
        clock = ["-rtc", "base=" + date.strftime("%Y-%m-%dT%H:%M:%S")]
    cmd = [os.getenv("ENTIRE_QEMU", "qemu-system-x86_64"), "-display", "none", "-m", "128",
           "-no-reboot", "-monitor", "none", "-cpu", "max", "-smp", str(args.cpus[0]),
           "-kernel", args.kernel, "-serial", f"file:{serial}", "-nic", "user,model=e1000",
           "-append", f"disk={args.disk} services", *clock,
           *disk_options(str(disk).replace(",", ",,"), args.disk)]
    with subprocess.Popen(cmd) as vm:
        try:
            yield serial
        except Exception:
            if serial.exists():
                print(serial.read_text(errors="replace")[-1400:])
            raise
        finally:
            vm.terminate()


def await_output(serial, marker, seconds):
    until = time.monotonic() + seconds
    while time.monotonic() < until:
        if serial.exists() and marker in serial.read_bytes().splitlines():
            return
        time.sleep(.04)
    raise RuntimeError(f"missing client output {marker!r}")


def client_test(args, work, case):
    server = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    server.minimum_version = ssl.TLSVersion.TLSv1_3
    peer = "client" if case == "usage" else "rsa" if case == "large" else "server"
    if case == "cn":
        peer = "cn"
    server.load_cert_chain(work / (peer+".crt"), work / (peer+".key"))
    server.set_alpn_protocols(["http/1.1"])
    if case == "mutual":
        server.load_verify_locations(work / "ca.crt")
        server.verify_mode = ssl.CERT_REQUIRED
    names = []
    server.set_servername_callback(lambda _, name, __: names.append(name))
    with socket.socket() as sock:
        sock.bind(("127.0.0.1", 0))
        sock.listen(1)
        sock.settimeout(15)
        port = sock.getsockname()[1]
        with client_guest(args, work, case, port) as serial:
            raw, _ = sock.accept()
            raw.settimeout(15)
            negative = case in ("expired", "future", "name", "issuer", "cn", "usage")
            with raw:
                try:
                    with server.wrap_socket(raw, server_side=True) as tls:
                        if negative:
                            raise RuntimeError("guest accepted an invalid certificate")
                        if tls.selected_alpn_protocol() != "http/1.1":
                            raise RuntimeError("client ALPN missing")
                        request = bytearray()
                        while b"\r\n\r\n" not in request:
                            part = tls.recv(512)
                            if not part or len(request) > 1024:
                                raise RuntimeError("incomplete client request")
                            request.extend(part)
                        if b"Host: localhost\r\n" not in request:
                            raise RuntimeError("unexpected HTTP identity")
                        body = (b"A" * 32769 + b"\n" if case == "large" else b"") + b"verified\n"
                        tls.sendall(b"HTTP/1.1 200 OK\r\nConnection: close\r\nContent-Length: " +
                                    str(len(body)).encode() + b"\r\n\r\n" + body)
                        if case != "truncated":
                            tls.unwrap().close()
                except ssl.SSLError:
                    if not negative:
                        raise
            marker = (b"tlsget: certificate rejected" if negative else
                      b"tlsget: incomplete response" if case == "truncated" else b"verified")
            await_output(serial, marker, 8)
            hostname = "wrong.invalid" if case == "name" else "localhost"
            if names != [hostname]:
                raise RuntimeError("client SNI mismatch")
            if case == "large" and b"A" * 32769 not in serial.read_bytes():
                raise RuntimeError("multi-record body did not arrive intact")
            print(f"TLS_CLIENT_OK case={case}", flush=True)


def reject(work, address, **options):
    try:
        exchange(work, address, **options)
    except (ssl.SSLError, ConnectionResetError, BrokenPipeError):
        return
    raise RuntimeError(f"accepted disallowed peer {options}")


def server_tests(args, work, cpus):
    with guest(args, fixture(args, work, ""), cpus) as address:
        exchange(work, address)
        reject(work, address, version="TLSv1.2")
        reject(work, address, host="wrong.invalid")
        with socket.create_connection(address, timeout=12) as raw:
            raw.sendall(b"GET /health HTTP/1.1\r\nHost: localhost\r\n\r\n")
            try:
                reply = raw.recv(1024)
            except ConnectionResetError:
                reply = b""
            if b"HTTP/" in reply:
                raise RuntimeError("plaintext HTTP accepted")
        with socket.create_connection(address, timeout=12) as idle:
            start = time.monotonic()
            idle.settimeout(15)
            def check_deadline():
                if idle.recv(1) or time.monotonic() - start < 3:
                    raise RuntimeError("idle handshake deadline was not respected")

            with concurrent.futures.ThreadPoolExecutor(max_workers=4) as pool:
                deadline = pool.submit(check_deadline)
                list(pool.map(lambda _: exchange(work, address), range(12)))
                deadline.result()
        exchange(work, address)
        print(f"TLS_SERVER_OK cpus={cpus}", flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("kernel")
    parser.add_argument("image")
    parser.add_argument("--disk", choices=("nvme", "ata"), required=True)
    parser.add_argument("--cpus", type=int, choices=range(1, 33), nargs="+", required=True)
    parser.add_argument("--serve", action="store_true", help="run a disposable local HTTPS service")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="entire-tls-") as directory:
        work = Path(directory).resolve()
        credentials(work)
        if args.serve:
            with guest(args, fixture(args, work, ""), args.cpus[0]) as address:
                exchange(work, address)
                print(f"curl --cacert {shlex.quote(str(work / 'ca.crt'))} "
                      f"--resolve localhost:{address[1]}:127.0.0.1 https://localhost:{address[1]}/health",
                      flush=True)
            return
        for case in ("valid", "name", "issuer", "cn", "usage", "expired", "future", "mutual", "truncated", "large"):
            client_test(args, work, case)
        for cpus in args.cpus:
            server_tests(args, work, cpus)
        cpu = args.cpus[0]
        with guest(args, fixture(args, work, "mtls tls12"), cpu) as address:
            reject(work, address)
            reject(work, address, identity="foreign")
            reject(work, address, identity="server")
            exchange(work, address, identity="client")
            for cipher in ("ECDHE-ECDSA-CHACHA20-POLY1305", "ECDHE-ECDSA-AES128-GCM-SHA256",
                           "ECDHE-ECDSA-AES256-GCM-SHA384"):
                exchange(work, address, version="TLSv1.2", identity="client", cipher=cipher)
            with client_guest(args, work, "mutual", address[1]) as serial:
                await_output(serial, b"ok", 25)
                if b"HTTP/1.1 200 OK" not in serial.read_bytes():
                    raise RuntimeError("guest-to-guest HTTP status mismatch")
                print("TLS_GUEST_PAIR_OK", flush=True)
            print("TLS_MUTUAL_OK", flush=True)
        with guest(args, fixture(args, work, "tls12", "rsa.key", cert="rsa.crt"), cpu) as address:
            exchange(work, address)
            exchange(work, address, version="TLSv1.2")
            print("TLS_RSA_OK", flush=True)
        with guest(args, fixture(args, work, "", "client.key", cert="client.crt"), cpu,
                   b"httpsd: TLS initialization failed"):
            print("TLS_REFUSAL_OK role=client", flush=True)
        for key, mode, model in (("client.key", "0100400", "max"),
                                 ("server.key", "0100644", "max"),
                                 ("server.key", "0100400", "max,-rdrand")):
            with guest(args, fixture(args, work, "", key, mode), cpu,
                       b"httpsd: TLS initialization failed", model):
                print(f"TLS_REFUSAL_OK key={key} mode={mode} cpu={model}", flush=True)


if __name__ == "__main__":
    main()
