#!/usr/bin/env python3
"""Local HTTP server used by the extended webRequest/DNR proxy tests."""
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import gzip
import re
import time

BIG = ("0123456789ABCDEF" * (2 * 1024 * 1024 // 16)).encode()


class Handler(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def log_message(self, *args):
        pass

    def send_body(self, code, reason, body, ctype="text/html", headers=None):
        self.send_response(code, reason)
        self.send_header("Content-Type", ctype)
        self.send_header("Content-Length", str(len(body)))
        self.send_header("Access-Control-Allow-Origin", "*")
        for k, v in (headers or {}).items():
            self.send_header(k, v)
        self.end_headers()
        if body:
            self.wfile.write(body)

    def do_GET(self):
        path = self.path.split("?", 1)[0]
        if path == "/proxy-redirect1":
            self.send_body(302, "Found", b"", headers={"Location": "/proxy-redirect2", "X-Hop": "1"})
        elif path == "/proxy-redirect2":
            self.send_body(302, "Found", b"", headers={"Location": "/proxy-final", "X-Hop": "2"})
        elif path == "/proxy-final":
            body = b"<!doctype html><html><head><title>PROXY_FINAL</title></head><body>proxy final</body></html>"
            self.send_body(200, "OK", body, headers={"X-Final": "yes"})
        elif path == "/proxy-cookie":
            cookie = self.headers.get("Cookie", "")
            self.send_body(200, "OK", ("cookie=" + cookie).encode(), "text/plain")
        elif path == "/proxy-big":
            self.send_body(200, "OK", BIG, "text/plain")
        elif path == "/proxy-auth":
            auth = self.headers.get("Authorization", "")
            if auth == "Basic YWxpY2U6czNjcmV0":
                body = b"<!doctype html><html><head><title>PROXY_AUTH_OK</title></head><body>auth ok</body></html>"
                self.send_body(200, "OK", body)
            else:
                self.send_body(401, "Unauthorized", b"auth required", "text/plain",
                               headers={"WWW-Authenticate": 'Basic realm="wv2proxy"'})
        elif path == "/proxy-auth-ext":
            auth = self.headers.get("Authorization", "")
            if auth == "Basic dTE6cDE=":
                body = b"<!doctype html><html><head><title>PROXY_AUTH_OK</title></head><body>auth ok</body></html>"
                self.send_body(200, "OK", body)
            else:
                self.send_body(401, "Unauthorized", b"auth ext required", "text/plain",
                               headers={"WWW-Authenticate": 'Basic realm="wv2proxyauth"'})
        elif path == "/proxy-auth-ext-cb":
            auth = self.headers.get("Authorization", "")
            if auth == "Basic Ym9iOmNicGFzcw==":
                body = b"<!doctype html><html><head><title>PROXY_AUTH_OK</title></head><body>auth ok</body></html>"
                self.send_body(200, "OK", body)
            else:
                self.send_body(401, "Unauthorized", b"auth cb required", "text/plain",
                               headers={"WWW-Authenticate": 'Basic realm="wv2proxyauthcb"'})
        elif path == "/proxy-auth-deny":
            self.send_body(401, "Unauthorized", b"auth denied", "text/plain",
                           headers={"WWW-Authenticate": 'Basic realm="wv2proxydeny"'})
        elif path == "/proxy-auth-ext-cancel":
            self.send_body(401, "Unauthorized", b"auth cancel", "text/plain",
                           headers={"WWW-Authenticate": 'Basic realm="wv2proxyauthcancel"'})
        elif path == "/proxy-range":
            # Ignores Range: CEF must ask the handler to Skip to the requested offset.
            self.send_body(200, "OK", BIG, "text/plain", headers={"Cache-Control": "no-store"})
        elif path == "/proxy-range-ignore-multi":
            # Ignores a multi-range request so the proxy synthesizes multipart parts.
            self.send_body(200, "OK", BIG, "text/plain", headers={"Cache-Control": "no-store"})
        elif path == "/proxy-range-overlap":
            self.send_body(200, "OK", BIG, "text/plain", headers={"Cache-Control": "no-store"})
        elif path == "/proxy-range-gzip":
            body = gzip.compress(BIG, compresslevel=6)
            self.send_body(200, "OK", body, "text/plain",
                           headers={"Content-Encoding": "gzip", "Cache-Control": "no-store"})
        elif path == "/proxy-range-spool":
            chunk = ("0123456789ABCDEF" * (65536 // 16)).encode()
            self.send_response(200, "OK")
            self.send_header("Content-Type", "text/plain")
            self.send_header("Transfer-Encoding", "chunked")
            self.send_header("Cache-Control", "no-store")
            self.send_header("Access-Control-Allow-Origin", "*")
            self.end_headers()
            for _ in range(80):  # 5 MiB, above the 4 MiB in-memory spool threshold
                self.wfile.write(("%X\r\n" % len(chunk)).encode() + chunk + b"\r\n")
            self.wfile.write(b"0\r\n\r\n")
            self.wfile.flush()
        elif path == "/proxy-range-unknown":
            full = ("0123456789ABCDEF" * 125).encode()
            self.send_response(200, "OK")
            self.send_header("Content-Type", "text/plain")
            self.send_header("Transfer-Encoding", "chunked")
            self.send_header("Cache-Control", "no-store")
            self.send_header("Access-Control-Allow-Origin", "*")
            self.end_headers()
            mid = len(full) // 2
            for part in (full[:mid], full[mid:]):
                self.wfile.write(("%X\r\n" % len(part)).encode() + part + b"\r\n")
            self.wfile.write(b"0\r\n\r\n")
            self.wfile.flush()
        elif path == "/proxy-range-multi":
            full = ("0123456789ABCDEF" * 125).encode()  # 2000 bytes
            boundary = "WV2BOUNDARY"
            parts = []
            for start, end in ((100, 199), (1000, 1099)):
                head = (f"--{boundary}\r\nContent-Type: text/plain\r\n"
                        f"Content-Range: bytes {start}-{end}/{len(full)}\r\n\r\n").encode()
                parts.append(head + full[start:end + 1] + b"\r\n")
            body = b"".join(parts) + (f"--{boundary}--\r\n").encode()
            self.send_body(206, "Partial Content", body,
                           f"multipart/byteranges; boundary={boundary}",
                           headers={"Cache-Control": "no-store"})
        elif path == "/proxy-range-206":
            full = ("0123456789ABCDEF" * 4096).encode()
            total = len(full)
            rng = self.headers.get("Range", "")
            m = re.match(r"bytes=(\d+)-(\d*)", rng)
            start = int(m.group(1)) if m else 0
            end = int(m.group(2)) if (m and m.group(2)) else total - 1
            start = max(0, min(start, total - 1))
            end = max(start, min(end, total - 1))
            body = full[start:end + 1]
            self.send_body(206, "Partial Content", body, "text/plain",
                           headers={"Content-Range": f"bytes {start}-{end}/{total}",
                                    "Accept-Ranges": "bytes", "Cache-Control": "no-store"})
        elif path == "/download-slow":
            block = b"SLOWDOWNLOAD" * 512
            total = len(block) * 10
            self.send_response(200, "OK")
            self.send_header("Content-Type", "application/octet-stream")
            self.send_header("Content-Disposition", 'attachment; filename="slow.bin"')
            self.send_header("Content-Length", str(total))
            self.end_headers()
            try:
                for _ in range(10):
                    self.wfile.write(block)
                    self.wfile.flush()
                    time.sleep(0.08)
            except (BrokenPipeError, ConnectionResetError):
                pass
        elif path == "/proxy-stream":
            self.send_response(200, "OK")
            self.send_header("Content-Type", "text/plain")
            self.send_header("Transfer-Encoding", "chunked")
            self.send_header("Cache-Control", "no-store")
            self.send_header("Access-Control-Allow-Origin", "*")
            self.end_headers()
            def chunk(data):
                self.wfile.write(("%X\r\n" % len(data)).encode() + data + b"\r\n")
                self.wfile.flush()
            chunk(b"STREAM_FIRST")
            time.sleep(2.0)
            chunk(b"STREAM_SECOND")
            time.sleep(0.1)
            chunk(b"STREAM_LAST")
            self.wfile.write(b"0\r\n\r\n")
            self.wfile.flush()
        elif path == "/proxy-page":
            self.send_body(200, "OK",
                           b"<!doctype html><html><head><title>PROXY_PAGE</title></head><body>proxy page</body></html>")
        else:
            self.send_body(404, "Not Found", b"not found", "text/plain")


class Server(ThreadingHTTPServer):
    allow_reuse_address = True


if __name__ == "__main__":
    Server(("127.0.0.1", 18765), Handler).serve_forever()
