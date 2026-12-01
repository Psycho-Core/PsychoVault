"""P4/S112-S113: my own network stack against a real server on this machine. A small HTTP/1.1 server (keep-alive,
chunked, gzip, deflate, redirects, a slow route) is started on a loopback port and pv-net fetches from it over
real sockets. No internet is needed, so this runs everywhere; the live-internet run is a separate CI step."""
import gzip, json, os, pathlib, subprocess, sys, threading, time, unittest, zlib
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

ROOT = pathlib.Path(__file__).resolve().parents[1]
NET = pathlib.Path(os.environ.get("PV_NET", ROOT / "build" / ("pv-net.exe" if sys.platform == "win32" else "pv-net")))
BODY = ("PsychoVault network test body. " * 200).encode()


class Handler(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"
    connections = set()

    def log_message(self, *args):
        pass

    def send(self, status, body=b"", headers=(), chunked=False):
        self.send_response(status)
        for name, value in headers:
            self.send_header(name, value)
        if chunked:
            self.send_header("Transfer-Encoding", "chunked")
            self.end_headers()
            for i in range(0, len(body), 700):
                part = body[i:i + 700]
                self.wfile.write(b"%x\r\n" % len(part) + part + b"\r\n")
            self.wfile.write(b"0\r\n\r\n")
        else:
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)

    def do_GET(self):
        Handler.connections.add(self.client_address)
        path = self.path
        if path == "/plain":
            self.send(200, BODY, [("Content-Type", "text/plain")])
        elif path == "/gzip":
            self.send(200, gzip.compress(BODY), [("Content-Type", "text/plain"), ("Content-Encoding", "gzip")])
        elif path == "/deflate":
            self.send(200, zlib.compress(BODY), [("Content-Type", "text/plain"), ("Content-Encoding", "deflate")])
        elif path == "/badgzip":
            data = bytearray(gzip.compress(BODY))
            data[len(data) // 2] ^= 0x20
            self.send(200, bytes(data), [("Content-Encoding", "gzip")])
        elif path == "/chunked":
            self.send(200, BODY, [("Content-Type", "text/plain")], chunked=True)
        elif path == "/redirect":
            self.send(302, b"", [("Location", "/r2")])
        elif path == "/r2":
            self.send(301, b"", [("Location", "/plain")])
        elif path == "/loop":
            self.send(302, b"", [("Location", "/loop")])
        elif path == "/bad-scheme":
            self.send(302, b"", [("Location", "javascript:alert(1)")])
        elif path == "/missing":
            self.send(404, b"nope", [("Content-Type", "text/plain")])
        elif path == "/slow":
            time.sleep(3)
            self.send(200, b"late")
        elif path == "/echo":
            lines = "\n".join(f"{k}: {v}" for k, v in self.headers.items())
            self.send(200, lines.encode(), [("Content-Type", "text/plain; charset=utf-8")])
        elif path == "/set-cookie":
            self.send(302, b"", [("Location", "/echo"), ("Set-Cookie", "session=abc123; Path=/"), ("Set-Cookie", "theme=dark; Path=/")])
        elif path == "/cross":
            self.send(302, b"", [("Location", f"http://localhost:{self.server.server_address[1]}/echo")])
        elif path == "/close":
            self.send(200, b"bye", [("Connection", "close")])
        else:
            self.send(404, b"unknown")


class NetCli(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.server = ThreadingHTTPServer(("127.0.0.1", 0), Handler)
        cls.port = cls.server.server_address[1]
        threading.Thread(target=cls.server.serve_forever, daemon=True).start()

    @classmethod
    def tearDownClass(cls):
        cls.server.shutdown()

    def fetch(self, path, *extra):
        url = f"http://127.0.0.1:{self.port}{path}"
        done = subprocess.run([str(NET), *extra, url], capture_output=True, text=True, timeout=60)
        lines = [json.loads(line) for line in done.stdout.splitlines() if line.strip()]
        return lines, done.returncode

    def test_plain_body_and_hash(self):
        (out,), code = self.fetch("/plain")
        self.assertEqual(code, 0)
        self.assertTrue(out["ok"])
        self.assertEqual(out["status"], 200)
        self.assertEqual(out["bodyBytes"], len(BODY))
        import hashlib
        self.assertEqual(out["sha256"], hashlib.sha256(BODY).hexdigest())

    def test_gzip_and_deflate_are_undone(self):
        for path, encoding in (("/gzip", "gzip"), ("/deflate", "deflate")):
            (out,), code = self.fetch(path)
            self.assertEqual((code, out["ok"], out["contentEncoding"], out["bodyBytes"]), (0, True, encoding, len(BODY)), path)
            self.assertLess(out["wireBytes"], len(BODY))

    def test_a_damaged_gzip_body_is_refused_by_name(self):
        (out,), code = self.fetch("/badgzip")
        self.assertEqual(code, 1)
        self.assertFalse(out["ok"])
        self.assertEqual(out["errorCode"], "net.decode")

    def test_chunked_body(self):
        (out,), code = self.fetch("/chunked")
        self.assertEqual((code, out["bodyBytes"]), (0, len(BODY)))

    def test_redirect_chain_is_followed_and_reported(self):
        (out,), code = self.fetch("/redirect")
        self.assertEqual((code, out["redirects"], out["status"]), (0, 2, 200))
        self.assertEqual(len(out["chain"]), 3)
        self.assertTrue(out["finalUrl"].endswith("/plain"))

    def test_loops_and_blocked_schemes_fail_with_their_codes(self):
        (loop,), code = self.fetch("/loop")
        self.assertEqual((code, loop["errorCode"]), (1, "net.redirect-loop"))
        (bad,), code = self.fetch("/bad-scheme")
        self.assertEqual((code, bad["errorCode"]), (1, "net.redirect-scheme"))

    def test_an_http_error_status_is_a_failure_with_the_status(self):
        (out,), code = self.fetch("/missing")
        self.assertEqual((code, out["ok"], out["status"], out["errorCode"]), (1, False, 404, "net.http-status"))

    def test_keep_alive_reuses_the_connection(self):
        (first, second), code = self.fetch("/plain", "--twice")
        self.assertEqual(code, 0)
        self.assertFalse(first["reusedConnection"])
        self.assertTrue(second["reusedConnection"])

    def test_connection_close_is_not_reused(self):
        (first, second), code = self.fetch("/close", "--twice")
        self.assertEqual(code, 0)
        self.assertFalse(second["reusedConnection"])

    def test_the_time_limit_applies_to_the_whole_request(self):
        started = time.time()
        (out,), code = self.fetch("/slow", "--timeout-ms", "700")
        self.assertEqual((code, out["ok"], out["errorCode"]), (1, False, "net.timeout"))
        self.assertLess(time.time() - started, 2.9)

    def test_nothing_is_listening(self):
        # Port 9 (discard) on loopback is closed on a normal machine; the refusal is named as a connect failure.
        started = time.time()
        done = subprocess.run([str(NET), "--timeout-ms", "15000", "http://127.0.0.1:9/"], capture_output=True, text=True, timeout=60)
        out = json.loads(done.stdout.splitlines()[0])
        self.assertEqual((done.returncode, out["ok"], out["errorCode"]), (1, False, "net.connect"))
        # A refusal is an answer, not a silence: it must not take anything like the 15 s limit (on Windows a failed
        # connect is reported in a different set of the socket wait, and waiting on the wrong one waits it all out).
        self.assertLess(time.time() - started, 6)

    def test_a_name_that_does_not_exist_is_a_name_failure(self):
        done = subprocess.run([str(NET), "--timeout-ms", "5000", "http://no-such-host.invalid/"], capture_output=True, text=True, timeout=30)
        out = json.loads(done.stdout.splitlines()[0])
        self.assertFalse(out["ok"])
        self.assertTrue(out["errorCode"].startswith("dns."), out)

    # ---- the browser's own fetch (policy mode): cookies, referrer, Do-Not-Track and blocking on my stack.
    def policy(self, path, *extra, host="127.0.0.1"):
        done = subprocess.run([str(NET), "--policy", "--body-bytes", "4000", *extra, f"http://{host}:{self.port}{path}"], capture_output=True, text=True, timeout=60)
        return json.loads(done.stdout.splitlines()[0]), done.returncode

    def test_policy_fetch_sends_the_headers_the_policy_asks_for(self):
        out, code = self.policy("/echo", "--dnt")
        self.assertEqual(code, 0)
        text = out["bodyPrefix"]
        self.assertIn("DNT: 1", text)
        self.assertIn("User-Agent: PsychoVault-net/0.1", text)
        self.assertIn("Accept-Encoding: gzip, deflate", text)
        self.assertIn(f"Referer: http://127.0.0.1:{self.port}/", text)

    def test_policy_fetch_can_strip_the_referrer_and_leave_dnt_off(self):
        out, _ = self.policy("/echo", "--strip-referrer")
        self.assertNotIn("Referer", out["bodyPrefix"])
        self.assertNotIn("DNT", out["bodyPrefix"])

    def test_policy_fetch_keeps_cookies_set_on_a_redirect_and_sends_them_on_the_next_hop(self):
        out, code = self.policy("/set-cookie", "--cookies")
        self.assertEqual(code, 0)
        self.assertTrue(out["finalUrl"].endswith("/echo"))
        self.assertIn("Cookie: session=abc123; theme=dark", out["bodyPrefix"].replace("theme=dark; session=abc123", "session=abc123; theme=dark"))
        # With no jar attached, nothing is stored or sent.
        none, _ = self.policy("/set-cookie")
        self.assertNotIn("Cookie:", none["bodyPrefix"])

    def test_policy_fetch_refuses_a_blocked_host_even_in_the_middle_of_a_redirect(self):
        out, code = self.policy("/cross", "--block-host", "localhost")
        self.assertEqual(code, 1)
        self.assertFalse(out["ok"])
        self.assertTrue(out["refused"])
        open_out, open_code = self.policy("/cross")
        self.assertEqual(open_code, 0)

    def test_policy_fetch_reports_http_errors_like_the_browser_expects(self):
        out, code = self.policy("/missing")
        self.assertEqual((code, out["ok"], out["status"], out["error"]), (1, False, 404, "HTTP 404"))

    def test_not_a_web_address(self):
        done = subprocess.run([str(NET), "ftp://example.com/"], capture_output=True, text=True, timeout=30)
        out = json.loads(done.stdout.splitlines()[0])
        self.assertEqual((done.returncode, out["errorCode"]), (1, "net.invalid-request"))


if __name__ == "__main__":
    unittest.main()
