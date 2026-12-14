"""Run a built GatewayServer against a loopback backend without a registry or MySQL."""
import socket
import subprocess
import sys
import tempfile
import time
from contextlib import closing, ExitStack
from pathlib import Path

CONFIG = """<tars>
<application>
<client>
netthread=1
</client>
<server>
app=Base
server=GatewayServer
basepath=./
datapath=./
logpath=./
mergenetimp=0
netthread=2
<ProxyAdapter>
endpoint=tcp -h 127.0.0.1 -p {port} -t 10000
allow=
queuecap=1000
maxconns=256
threads=3
servant=Base.GatewayServer.ProxyObj
protocol=not_taf
</ProxyAdapter>
<FlowAdapter>
endpoint=tcp -h 127.0.0.1 -p {flow} -t 10000
allow=
queuecap=1000
maxconns=16
threads=1
servant=Base.GatewayServer.FlowControlObj
protocol=tars
</FlowAdapter>
</server>
</application>
</tars>
"""
ROUTES = """<main>
flow_control_onoff=off
<db>
dbhost=localhost
connectTimeout=1
dbport={unused}
</db>
<websocket>
enable={enabled}
handshake_timeout=800
idle_timeout=2
max_connections=8
</websocket>
<http_router>
<demo>
server_name=localhost
location=/ws/
proxy_pass=http://127.0.0.1:{backend}/chat/
</demo>
</http_router>
</main>
"""
REQUEST = (b"GET /ws/echo?q=a%2Fb HTTP/1.1\r\nHost: localhost\r\n"
           b"Connection: keep-alive, Upgrade\r\nUpgrade: WebSocket\r\n"
           b"Sec-WebSocket-Version: 13\r\nSec-WebSocket-Protocol: chat\r\n"
           b"Authorization: Bearer test\r\nCookie: session=test\r\n"
           b"Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n\r\n")
RESPONSE = (b"HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
            b"Sec-WebSocket-Protocol: chat\r\nSec-WebSocket-Accept: s3pPLMBiTxaQ9kYGzzhZRbK+xOo=\r\n\r\n")


def expect(sock, expected):
    data = bytearray()
    while len(data) < len(expected):
        part = sock.recv(len(expected) - len(data))
        if not part:
            break
        data.extend(part)
    if data != expected:
        raise AssertionError((data[:200], expected[:200], len(data), len(expected)))


def new_socket():
    sock = socket.socket()
    sock.settimeout(3)
    sock.bind(("127.0.0.1", 0))
    return sock


def check(address, listener, enabled):
    def client(request=REQUEST):
        sock = socket.create_connection(address, timeout=3)
        sock.sendall(request)
        return sock

    def accept():
        sock, _ = listener.accept()
        sock.settimeout(3)
        expect(sock, REQUEST.replace(b"/ws/", b"/chat/"))
        return sock

    with client(b"GET /ws/plain HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n") as c:
        with closing(listener.accept()[0]) as backend:
            backend.settimeout(3)
            expect(backend, b"GET /chat/plain HTTP/1.1")
            backend.recv(4096)
            backend.sendall(b"HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nOK")
            expect(c, b"HTTP/1.1 200")
    for path in (b"/tup", b"/json"):
        with client(b"POST " + path + b" HTTP/1.1\r\nHost: localhost\r\nContent-Length: 0\r\n\r\n") as c:
            expect(c, b"HTTP/1.1 400")
    print("PASS: ordinary HTTP and empty TUP/JSON requests")
    if not enabled:
        return

    with client(REQUEST[:55]) as c:
        time.sleep(.06)
        c.sendall(REQUEST[55:])
        with accept() as backend:
            backend.sendall(RESPONSE[:40])
            time.sleep(.06)
            backend.sendall(RESPONSE[40:] + b"\x81\x02Hi")
            expect(c, RESPONSE + b"\x81\x02Hi")
            frame = bytes.fromhex("818201020304496b")
            c.sendall(frame * 8192)
            expect(backend, frame * 8192)
            backend.sendall(b"\x89\x02Hi\x82\x03\x00\xff\x01\x88\x02\x03\xe8")
            expect(c, b"\x89\x02Hi\x82\x03\x00\xff\x01\x88\x02\x03\xe8")
        assert c.recv(1) == b""
    print("PASS: handshake, rewrite, credentials, first frame, byte order, backend close")

    with client() as c, accept() as backend:
        backend.sendall(RESPONSE)
        expect(c, RESPONSE)
        c.close()
        try:
            assert backend.recv(1) == b""
        except ConnectionResetError:
            pass  # Tars may close upstream sockets with zero linger.
    print("PASS: client close")

    for response in (b"HTTP/1.1 403 Forbidden\r\nContent-Length: 3\r\n\r\nNo!",
                     b"HTTP/1.1 401 Unauthorized\r\nTransfer-Encoding: chunked\r\n\r\n3\r\nNo!\r\n0\r\n\r\n"):
        with client() as c, accept() as backend:
            backend.sendall(response[:-2])
            time.sleep(.02)
            backend.sendall(response[-2:])
            expect(c, response)
            assert c.recv(1) == b""
    print("PASS: upstream rejection")

    with client() as c, accept() as backend:
        backend.sendall(RESPONSE.replace(b"s3pP", b"xxxx"))
        expect(c, b"HTTP/1.1 502")
    with client() as c, accept():
        expect(c, b"HTTP/1.1 504")
    with client() as c, accept() as backend:
        backend.close()
        expect(c, b"HTTP/1.1 502")
    for req, status in [(REQUEST.replace(b"/ws/", b"/missing/"), b"404"),
                        (REQUEST.replace(b"Version: 13", b"Version: 12"), b"400")]:
        with client(req) as c:
            expect(c, b"HTTP/1.1 " + status)
    print("PASS: invalid accept, timeout, unavailable upstream, missing route, invalid request")

    with client() as c, accept() as backend:
        rejection = b"HTTP/1.1 403 Forbidden\r\nConnection: close\r\n\r\nDenied"
        backend.sendall(rejection)
        backend.close()
        expect(c, rejection)
    print("PASS: close-delimited rejection")

    time.sleep(.2)
    with ExitStack() as stack:
        pairs = []
        for i in range(8):
            c = stack.enter_context(client())
            backend = stack.enter_context(accept())
            backend.sendall(RESPONSE)
            expect(c, RESPONSE)
            pairs.append((c, backend))
        with client() as excess:
            expect(excess, b"HTTP/1.1 503")
        for i, (c, backend) in enumerate(pairs):
            c.sendall(bytes([i]) * 65536)
            backend.sendall(bytes([i + 8]) * 65536)
        for i, (c, backend) in enumerate(pairs):
            expect(c, bytes([i + 8]) * 65536)
            expect(backend, bytes([i]) * 65536)
        assert pairs[0][0].recv(1) == b""
    print("PASS: concurrent session isolation, capacity, idle timeout")
    time.sleep(.2)
    with client(REQUEST + b"early") as c, accept() as backend:
        backend.settimeout(.1)
        try:
            backend.recv(1)
            raise AssertionError("forwarded data before 101")
        except socket.timeout:
            pass
        backend.sendall(RESPONSE)
        expect(c, RESPONSE)
        expect(backend, b"early")
    print("PASS: capacity recovery, pending bytes gated by 101")

    with client() as c, accept() as backend:
        backend.sendall(b"HTTP/1.1 103 Early Hints\r\n\r\n" + RESPONSE)
        expect(c, RESPONSE)
        backend.sendall(b"\x88\x02\x03\xe8")
        backend.close()
        expect(c, b"\x88\x02\x03\xe8")
        c.settimeout(1)
        assert c.recv(1) == b""
    print("PASS: interim HTTP response and final frame followed by immediate EOF")


def run(binary, enabled):
    with tempfile.TemporaryDirectory() as temp, new_socket() as listener, new_socket() as unused:
        root = Path(temp)
        listener.listen()
        with new_socket() as front, new_socket() as flow:
            address = front.getsockname()
            (root / "gateway.conf").write_text(CONFIG.format(port=address[1], flow=flow.getsockname()[1]))
        (root / "GatewayServer.conf").write_text(ROUTES.format(
            backend=listener.getsockname()[1], unused=unused.getsockname()[1], enabled=enabled))
        with subprocess.Popen([str(binary.resolve()), "--config=gateway.conf"], cwd=root,
                              stdout=subprocess.PIPE, stderr=subprocess.STDOUT) as proc:
            try:
                for _ in range(300):
                    if proc.poll() is not None:
                        raise RuntimeError("GatewayServer exited")
                    try:
                        socket.create_connection(address, timeout=1).close()
                        break
                    except ConnectionRefusedError:
                        time.sleep(.05)
                check(address, listener, enabled)
            except Exception:
                proc.kill()
                print(proc.communicate()[0].decode(errors="replace")[-900:])
                for log in root.rglob("*.log"):
                    print(log.name, log.read_text(errors="replace")[-750:])
                raise
            finally:
                proc.terminate()
                try:
                    proc.wait(timeout=3)
                except subprocess.TimeoutExpired:
                    proc.kill()


if __name__ == "__main__":
    for enabled in (0, 1):
        print(f"WebSocket enable={enabled}")
        run(Path(sys.argv[1]), enabled)
