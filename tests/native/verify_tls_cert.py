#!/usr/bin/env python3
"""Run the native WebView2 TLS certificate metadata test against a local
self-signed HTTPS server and verify the certificate fields exposed to apps."""
import argparse
import http.server
import os
import ssl
import subprocess
import sys
import tempfile
import threading
from pathlib import Path

HERE = Path(__file__).resolve().parent
ART = Path(os.environ.get("WV2_ARTIFACTS") or HERE / "artifacts")


class Handler(http.server.BaseHTTPRequestHandler):
    def do_GET(self):
        body = b"<!doctype html><html><head><title>TLS_OK</title></head><body>tls ok</body></html>"
        self.send_response(200)
        self.send_header("Content-Type", "text/html")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def log_message(self, fmt, *args):
        pass


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--wine", required=True)
    ap.add_argument("--prefix", required=True)
    ap.add_argument("--exe", default=str(HERE / "build" / "test_tls.exe"))
    ap.add_argument("--log", default=str(ART / "tls.log"))
    args = ap.parse_args()

    ART.mkdir(parents=True, exist_ok=True)
    Path(args.log).parent.mkdir(parents=True, exist_ok=True)
    tmp = Path(tempfile.mkdtemp(prefix="wv2tls-"))
    cert = tmp / "server.crt"
    key = tmp / "server.key"
    httpd = None
    httpd2 = None
    try:
        subprocess.run([
            "openssl", "req", "-x509", "-newkey", "rsa:2048", "-nodes",
            "-keyout", str(key), "-out", str(cert), "-days", "2",
            "-subj", "/CN=localhost/O=Wine WV2 Test",
            "-addext", "subjectAltName=IP:127.0.0.1,DNS:localhost",
        ], check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)

        httpd = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Handler)
        ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
        ctx.load_cert_chain(str(cert), str(key))
        httpd.socket = ctx.wrap_socket(httpd.socket, server_side=True)
        port = httpd.server_address[1]
        thread = threading.Thread(target=httpd.serve_forever, daemon=True)
        thread.start()
        # a second server that asks for a client certificate (and accepts none)
        httpd2 = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Handler)
        ctx2 = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
        ctx2.load_cert_chain(str(cert), str(key))
        ctx2.load_verify_locations(str(cert))
        ctx2.verify_mode = ssl.CERT_OPTIONAL
        httpd2.socket = ctx2.wrap_socket(httpd2.socket, server_side=True)
        port2 = httpd2.server_address[1]
        threading.Thread(target=httpd2.serve_forever, daemon=True).start()

        env = {**os.environ,
               "WINEPREFIX": args.prefix,
               "WINEDEBUG": "-all",
               "DISPLAY": os.environ.get("DISPLAY", ":0"),
               "WINEDLLOVERRIDES": "WebView2Loader=b",
               "WV2_TLS_URL": f"https://127.0.0.1:{port}/",
               "WV2_TLS_CLIENT_URL": f"https://127.0.0.1:{port2}/"}
        env.pop("WAYLAND_DISPLAY", None)
        try:
            proc = subprocess.run([args.wine, args.exe], env=env, capture_output=True,
                                  text=True, timeout=45, errors="replace")
            output = proc.stdout + proc.stderr
        except subprocess.TimeoutExpired as exc:
            output = (exc.stdout or "") + (exc.stderr or "") + "\nTIMEOUT\n"
            proc = None
        Path(args.log).write_text(output)
        summary = [line for line in output.splitlines()
                   if line.startswith(("PASS ", "FAIL ", "TLS "))]
        ok = (proc is not None and proc.returncode == 0 and
              any("TLS SUMMARY passes=" in line and "failures=0" in line for line in summary))
        result = "TLS_RESULT " + ("PASS" if ok else "FAIL")
        text = "\n".join(summary + [result]) + "\n"
        sys.stdout.write(text)
        (ART / "tls.out").write_text(text)
        if not ok:
            sys.stderr.write(output[-4000:])
        return 0 if ok else 1
    finally:
        for server in (httpd, httpd2):
            if server is not None:
                server.shutdown()
                server.server_close()
        for p in (cert, key):
            try:
                p.unlink()
            except FileNotFoundError:
                pass
        try:
            tmp.rmdir()
        except OSError:
            pass


if __name__ == "__main__":
    raise SystemExit(main())
