#!/usr/bin/env python3
"""Run the receiver, drive one client, and report the trace.

This revives the interop check (C27) without a remote CLI: the receiver runs
from `runtime/examples/interop_receiver.rs` in this checkout, the client is
either the built-in RTSP driver (no third-party packages) or the independent
`tests/interop/pyatv_client.py`, and every run leaves a JSONL trace plus a
report that names the registry entries it speaks to.

    python tools/interop.py                       # built-in client
    python tools/interop.py --client pyatv        # needs pyatv + srptools
    python tools/interop.py --keep                # leave the receiver running

Environment:
    INTEROP_CARGO   how to invoke cargo, default `cargo`
                    (on this host: `rustup run stable-x86_64-pc-windows-gnu cargo`)
    AIRPLAY_TRACE   reused if set, otherwise a temp file is created
"""

import argparse
import os
import socket
import subprocess
import sys
import tempfile
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import wire_report  # noqa: E402


def read_response(sock, buffer):
    while b"\r\n\r\n" not in buffer:
        chunk = sock.recv(4096)
        if not chunk:
            raise RuntimeError("connection closed while reading the response head")
        buffer += chunk
    head, buffer = buffer.split(b"\r\n\r\n", 1)
    lines = head.decode("latin-1").split("\r\n")
    status = int(lines[0].split(" ")[1]) if len(lines[0].split(" ")) > 1 else 0
    headers = {}
    for line in lines[1:]:
        if ":" in line:
            key, value = line.split(":", 1)
            headers[key.strip().lower()] = value.strip()
    length = int(headers.get("content-length", "0") or 0)
    while len(buffer) < length:
        chunk = sock.recv(4096)
        if not chunk:
            break
        buffer += chunk
    body, buffer = buffer[:length], buffer[length:]
    return status, headers, body, buffer


def call(sock, state, method, uri, headers=None, body=b""):
    state["cseq"] += 1
    head = f"{method} {uri} RTSP/1.0\r\nCSeq: {state['cseq']}\r\n"
    for key, value in (headers or {}).items():
        head += f"{key}: {value}\r\n"
    if body:
        head += f"Content-Length: {len(body)}\r\n"
    sock.sendall(head.encode() + b"\r\n" + body)
    status, reply_headers, reply_body, state["buffer"] = read_response(sock, state["buffer"])
    print(f"  {method} {uri} -> {status} ({len(reply_body)} bytes)")
    return status


def basic_client(host, port):
    """OPTIONS, the two info cards, then TEARDOWN: no pairing, no pyatv."""
    state = {"cseq": 0, "buffer": b""}
    with socket.create_connection((host, port), timeout=5) as sock:
        statuses = [
            call(sock, state, "OPTIONS", "*"),
            call(sock, state, "GET", "/info", {"X-Apple-ProtocolVersion": "1"}),
            call(sock, state, "GET", "/server-info", {"X-Apple-ProtocolVersion": "1"}),
            call(sock, state, "TEARDOWN", f"rtsp://{host}:{port}/"),
        ]
    return all(200 <= status < 300 for status in statuses)


def pyatv_client(host, port, pin):
    script = Path(__file__).resolve().parent.parent / "tests" / "interop" / "pyatv_client.py"
    if not script.exists():
        print(f"  {script} not found")
        return False
    try:
        import pyatv  # noqa: F401
    except ImportError:
        print("  pyatv is not installed: pip install \"pyatv==0.14.5\" \"srptools==1.0.1\"")
        return False
    result = subprocess.run([sys.executable, str(script), host, str(port), pin], check=False)
    return result.returncode == 0


def build_receiver():
    """Builds the example and returns the binary path.

    The binary is started directly instead of through `cargo run`: killing
    cargo leaves its child holding the executable and the next build fails.
    """
    root = Path(__file__).resolve().parent.parent
    cargo = os.environ.get("INTEROP_CARGO", "cargo").split()
    command = cargo + [
        "build", "-q", "--offline", "-p", "runtime", "--example", "interop_receiver",
    ]
    print(f"+ {' '.join(command)}")
    result = subprocess.run(command, cwd=str(root), capture_output=True, text=True)
    if result.returncode != 0:
        sys.stderr.write(result.stdout[-4000:])
        sys.stderr.write(result.stderr[-4000:])
        raise SystemExit("the receiver example did not build")
    suffix = ".exe" if os.name == "nt" else ""
    binary = root / "target" / "debug" / "examples" / f"interop_receiver{suffix}"
    if not binary.exists():
        raise SystemExit(f"the receiver binary is missing: {binary}")
    return binary


def start_receiver(binary, port, pin, trace, timeout):
    command = [str(binary), "--port", str(port), "--pin", pin]
    env = dict(os.environ)
    env["AIRPLAY_TRACE"] = trace
    env.setdefault("RUST_LOG", "warn")
    print(f"+ {' '.join(command)}")
    process = subprocess.Popen(
        command,
        cwd=str(binary.parent.parent.parent),
        env=env,
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
        text=True,
    )
    deadline = time.time() + timeout
    for line in process.stdout:
        line = line.rstrip()
        if line:
            print(f"  receiver: {line}")
        if line.startswith("READY"):
            return process, port
        if process.poll() is not None:
            break
        if time.time() > deadline:
            break
    process.terminate()
    return None, port


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--client", choices=["basic", "pyatv", "none"], default="basic")
    parser.add_argument("--port", type=int, default=7123)
    parser.add_argument("--pin", default="1234")
    parser.add_argument("--timeout", type=int, default=300, help="seconds to wait for READY")
    parser.add_argument("--keep", action="store_true", help="leave the receiver running")
    args = parser.parse_args(argv)

    trace = os.environ.get("AIRPLAY_TRACE") or os.path.join(
        tempfile.gettempdir(), f"airplay-interop-{os.getpid()}.jsonl"
    )
    if os.path.exists(trace):
        os.remove(trace)
    os.environ["AIRPLAY_TRACE"] = trace

    binary = build_receiver()
    # 7123 is the app's default port; if it is taken (the installed app may be
    # running), move to the next free one instead of failing the run.
    process = None
    for offset in range(5):
        port = args.port + offset
        process, port = start_receiver(binary, port, args.pin, trace, args.timeout)
        if process is not None:
            args.port = port
            break
        print(f"  port {port} did not start the receiver, trying {port + 1}")
    if process is None:
        raise SystemExit("the receiver did not print READY on any candidate port")
    ok = True
    try:
        print(f"client: {args.client}")
        if args.client == "basic":
            ok = basic_client("127.0.0.1", args.port)
        elif args.client == "pyatv":
            ok = pyatv_client("127.0.0.1", args.port, args.pin)
    finally:
        if args.keep:
            print(f"receiver left running: pid {process.pid}, trace {trace}")
        else:
            process.terminate()
            try:
                process.wait(timeout=10)
            except subprocess.TimeoutExpired:
                process.kill()

    print()
    require = []
    if args.client == "basic":
        require = [["GET", "/info"]]
    code = wire_report.main([trace] + (["--require"] + require if require else []))
    return 0 if ok and code == 0 else 1


if __name__ == "__main__":
    sys.exit(main())
