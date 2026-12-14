"""Run the Tars transport probe on loopback. No registry or database required."""
import socket
import subprocess
import sys
import tempfile
import time
from pathlib import Path

CONFIG = """<tars>
<application>
<client>
netthread=1
</client>
<server>
app=TestApp
server=Probe
basepath=./
datapath=./
logpath=./
mergenetimp=0
netthread=1
<ProxyAdapter>
endpoint=tcp -h 127.0.0.1 -p {port} -t 10000
allow=
queuecap=1000
maxconns=16
threads=1
servant=TestApp.Probe.ProxyObj
protocol=not_taf
</ProxyAdapter>
</server>
</application>
</tars>
"""


def expect(sock, expected):
    actual = bytearray()
    while len(actual) < len(expected):
        data = sock.recv(len(expected) - len(actual))
        if not data:
            break
        actual.extend(data)
    if actual != expected:
        raise RuntimeError(f"unexpected data ({len(actual)} of {len(expected)} bytes)")


def check(server, address, directory):
    for _ in range(100):
        if server.poll() is not None:
            raise RuntimeError("probe exited during startup")
        try:
            client = socket.create_connection(address, timeout=3)
            break
        except ConnectionRefusedError:
            time.sleep(0.05)
    else:
        raise TimeoutError("probe did not start")

    with client:
        client.sendall(b"GET /ws HTTP/1.1\r\nHost: localhost\r\nUpgrade: websocket\r\n")
        time.sleep(0.05)
        client.sendall(b"Connection: Upgrade\r\nSec-WebSocket-Version: 13\r\n"
                       b"Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n\r\n")
        expect(client, b"HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\n"
               b"Connection: Upgrade\r\nSec-WebSocket-Accept: s3pPLMBiTxaQ9kYGzzhZRbK+xOo=\r\n\r\n")
        with socket.create_connection(address, timeout=3) as http:
            http.sendall(b"GET / HTTP/1.1\r\nHost: localhost\r\n\r\n")
            expect(http, b"HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nOK")
        for chunk in (b"\x82\x83\x01\x02", b"\x03\x04\x00\xff\x80", bytes(range(256)) * 512):
            client.sendall(chunk)
            expect(client, chunk)
    for _ in range(60):
        if (directory / "closed").exists():
            print("PASS: HTTP coexistence, 101, raw byte echo, retained Current, doClose")
            return
        time.sleep(0.05)
    raise TimeoutError("doClose did not release the session")


with tempfile.TemporaryDirectory() as temp:
    root = Path(temp)
    with socket.socket() as listener:
        listener.bind(("127.0.0.1", 0))
        addr = listener.getsockname()
    (root / "probe.conf").write_text(CONFIG.format(port=addr[1]))
    with subprocess.Popen([str(Path(sys.argv[1]).resolve()), "--config=probe.conf"], cwd=root) as proc:
        try:
            check(proc, addr, root)
        finally:
            proc.terminate()
            try:
                proc.wait(timeout=3)
            except subprocess.TimeoutExpired:
                proc.kill()
