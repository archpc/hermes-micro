#!/usr/bin/env python3
"""Controlled local HTTPS/SSE test server for Hermes/u Phase 1A verification.

Generates ephemeral test CA + server certs (valid 'localhost' and wrong-host
'wrong.example.test'), writes build/certs/test_ca_pem.h, and serves scripted
chunked OpenRouter-format SSE responses on 127.0.0.1:18443 and :18444.
"""

import argparse
import http.server
import json
import os
import signal
import ssl
import subprocess
import sys
import threading
import time

BASE_DIR = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
DEFAULT_CERT_DIR = os.path.join(BASE_DIR, "build", "certs")
CERT_DIR = DEFAULT_CERT_DIR


def run_openssl(args):
    subprocess.run(["openssl"] + args, check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)


def generate_certs(cert_dir=None):
    target_dir = cert_dir or CERT_DIR
    os.makedirs(target_dir, exist_ok=True)
    ca_key = os.path.join(target_dir, "ca.key")
    ca_crt = os.path.join(target_dir, "ca.crt")
    srv_key = os.path.join(target_dir, "srv.key")
    srv_csr = os.path.join(target_dir, "srv.csr")
    srv_crt = os.path.join(target_dir, "srv.crt")
    srv_ext = os.path.join(target_dir, "srv.ext")
    bad_key = os.path.join(target_dir, "bad.key")
    bad_csr = os.path.join(target_dir, "bad.csr")
    bad_crt = os.path.join(target_dir, "bad.crt")
    bad_ext = os.path.join(target_dir, "bad.ext")

    # ECDSA P-256 CA (matches modern OpenRouter/Cloudflare ECDSA profile)
    run_openssl(["ecparam", "-name", "prime256v1", "-genkey", "-noout", "-out", ca_key])
    run_openssl(["req", "-x509", "-new", "-key", ca_key, "-sha256", "-days", "2",
                 "-subj", "/CN=HermesMicroTestCA", "-out", ca_crt])

    # Valid server cert for localhost / 127.0.0.1
    with open(srv_ext, "w") as f:
        f.write("subjectAltName=DNS:localhost,IP:127.0.0.1\n")
    run_openssl(["ecparam", "-name", "prime256v1", "-genkey", "-noout", "-out", srv_key])
    run_openssl(["req", "-new", "-key", srv_key, "-subj", "/CN=localhost", "-out", srv_csr])
    run_openssl(["x509", "-req", "-in", srv_csr, "-CA", ca_crt, "-CAkey", ca_key,
                 "-CAcreateserial", "-out", srv_crt, "-days", "2", "-sha256", "-extfile", srv_ext])

    # Wrong-hostname server cert (signed by same CA, but wrong CN/SAN)
    with open(bad_ext, "w") as f:
        f.write("subjectAltName=DNS:wrong.example.test\n")
    run_openssl(["ecparam", "-name", "prime256v1", "-genkey", "-noout", "-out", bad_key])
    run_openssl(["req", "-new", "-key", bad_key, "-subj", "/CN=wrong.example.test", "-out", bad_csr])
    run_openssl(["x509", "-req", "-in", bad_csr, "-CA", ca_crt, "-CAkey", ca_key,
                 "-CAcreateserial", "-out", bad_crt, "-days", "2", "-sha256", "-extfile", bad_ext])

    # Emit C header with pinned test CA PEM
    with open(ca_crt, "r") as f:
        pem = f.read()
    hdr_path = os.path.join(target_dir, "test_ca_pem.h")
    with open(hdr_path, "w") as f:
        f.write("#ifndef HM_TEST_CA_PEM_H\n#define HM_TEST_CA_PEM_H\n")
        f.write("static const unsigned char HM_TEST_CA_PEM[] =\n")
        for line in pem.splitlines(True):
            esc = line.replace("\\", "\\\\").replace("\"", "\\\"").replace("\n", "\\n")
            f.write(f'    "{esc}"\n')
        f.write(";\n#endif\n")
    return srv_crt, srv_key, bad_crt, bad_key


SSE_TURN_1 = (
    ": OPENROUTER PROCESSING\n\n"
    'data: {"choices":[{"delta":{"tool_calls":[{"index":0,"id":"call_p1a","function":{"name":"echo","arguments":"{\\"v\\":"}}]}}]}\n\n'
    'data: {"choices":[{"delta":{"tool_calls":[{"index":0,"function":{"arguments":"7}"}}]},"finish_reason":"tool_calls"}]}\n\n'
    'data: {"choices":[{"delta":{},"finish_reason":"tool_calls"}],"usage":{"prompt_tokens":80,"completion_tokens":15,"total_tokens":95,"prompt_tokens_details":{"cached_tokens":20},"completion_tokens_details":{"reasoning_tokens":4}}}\n\n'
    "data: [DONE]\n\n"
)

SSE_TURN_2 = (
    ": OPENROUTER PROCESSING\n\n"
    'data: {"choices":[{"delta":{"content":"Phase1A "}}]}\n\n'
    'data: {"choices":[{"delta":{"content":"OK"},"finish_reason":"stop"}]}\n\n'
    'data: {"choices":[{"delta":{},"finish_reason":"stop"}],"usage":{"prompt_tokens":110,"completion_tokens":8,"total_tokens":118}}\n\n'
    "data: [DONE]\n\n"
)


class SSEHandler(http.server.BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def log_message(self, fmt, *args):
        pass

    def do_POST(self):
        clen = int(self.headers.get("Content-Length", "0"))
        body = self.rfile.read(clen).decode("utf-8", errors="replace") if clen > 0 else ""

        # If request already contains a tool result, send final text turn; else send tool_call turn
        payload = SSE_TURN_2 if '"role":"tool"' in body else SSE_TURN_1

        self.send_response(200)
        self.send_header("Content-Type", "text/event-stream")
        self.send_header("Transfer-Encoding", "chunked")
        self.send_header("Connection", "close")
        self.end_headers()

        # Fragment into tiny 23-byte HTTP chunks to stress chunked + SSE decoding
        raw = payload.encode("utf-8")
        for i in range(0, len(raw), 23):
            part = raw[i:i + 23]
            self.wfile.write(f"{len(part):x}\r\n".encode("ascii") + part + b"\r\n")
            self.wfile.flush()
        self.wfile.write(b"0\r\n\r\n")
        self.wfile.flush()


def start_server(port, cert, key):
    httpd = http.server.ThreadingHTTPServer(("127.0.0.1", port), SSEHandler)
    ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    ctx.minimum_version = ssl.TLSVersion.TLSv1_2
    ctx.maximum_version = ssl.TLSVersion.TLSv1_2
    ctx.load_cert_chain(certfile=cert, keyfile=key)
    httpd.socket = ctx.wrap_socket(httpd.socket, server_side=True)
    t = threading.Thread(target=httpd.serve_forever, daemon=True)
    t.start()
    return httpd


def main():
    ap = argparse.ArgumentParser(description="Local HTTPS/SSE fixture server for Phase 1A verification")
    ap.add_argument("--reuse-certs", action="store_true", help="Reuse existing certs in --cert-dir")
    ap.add_argument("--gen-only", action="store_true", help="Generate certs and exit")
    ap.add_argument("--cert-dir", default=DEFAULT_CERT_DIR, help="Directory for test CA and server certs")
    ap.add_argument("--valid-port", type=int, default=18443, help="Port for valid localhost cert (default: 18443)")
    ap.add_argument("--bad-port", type=int, default=18444, help="Port for wrong-hostname cert (default: 18444)")
    ap.add_argument("--ready-file", default=None, help="Optional JSON file written once servers are listening")
    args = ap.parse_args()

    cert_dir = os.path.abspath(args.cert_dir)
    if args.reuse_certs:
        srv_crt = os.path.join(cert_dir, "srv.crt")
        srv_key = os.path.join(cert_dir, "srv.key")
        bad_crt = os.path.join(cert_dir, "bad.crt")
        bad_key = os.path.join(cert_dir, "bad.key")
        for p in (srv_crt, srv_key, bad_crt, bad_key):
            if not os.path.isfile(p):
                print(f"MISSING_CERT {p}", file=sys.stderr)
                sys.exit(2)
    else:
        srv_crt, srv_key, bad_crt, bad_key = generate_certs(cert_dir)
    if args.gen_only:
        print("CERTS_READY", flush=True)
        return

    s1 = start_server(args.valid_port, srv_crt, srv_key)
    s2 = start_server(args.bad_port, bad_crt, bad_key)
    if args.ready_file:
        with open(args.ready_file, "w") as f:
            json.dump({
                "pid": os.getpid(),
                "cert_dir": cert_dir,
                "valid_port": args.valid_port,
                "bad_port": args.bad_port,
            }, f, indent=2)
    stop_event = threading.Event()

    def handle_stop(signum, frame):
        stop_event.set()

    signal.signal(signal.SIGTERM, handle_stop)
    signal.signal(signal.SIGINT, handle_stop)
    print(f"SERVERS_READY {args.valid_port} {args.bad_port}", flush=True)
    try:
        while not stop_event.is_set():
            time.sleep(0.1)
    finally:
        s1.shutdown()
        s2.shutdown()
        s1.server_close()
        s2.server_close()


if __name__ == "__main__":
    main()
