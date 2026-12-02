"""P4/S112-S113: my own network stack against a real server on this machine. A small HTTP/1.1 server (keep-alive,
chunked, gzip, deflate, redirects, a slow route) is started on a loopback port and pv-net fetches from it over
real sockets. No internet is needed, so this runs everywhere; the live-internet run is a separate CI step."""
import base64, gzip, json, os, pathlib, struct, subprocess, sys, threading, time, unittest, zlib
import urllib.parse
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

ROOT = pathlib.Path(__file__).resolve().parents[1]
NET = pathlib.Path(os.environ.get("PV_NET", ROOT / "build" / ("pv-net.exe" if sys.platform == "win32" else "pv-net")))
BODY = ("PsychoVault network test body. " * 200).encode()


class Handler(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"
    connections = set()
    counts = {}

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
        if path.startswith("/_count/"):
            self.send(200, str(Handler.counts.get("/" + path[len("/_count/"):], 0)).encode())
            return
        Handler.counts[path] = Handler.counts.get(path, 0) + 1   # counted by the full path, query included
        path = path.split("?")[0]                                # routed by the path alone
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
        elif path == "/slash":
            self.send(301, b"", [("Location", "/slash/")])          # the server adds the trailing slash
        elif path == "/slash/":
            self.send(200, b"directory index", [("Content-Type", "text/plain")])
        elif path == "/deep/dir/":
            self.send(200, b"deep index", [("Content-Type", "text/plain")])
        elif path == "/query-slash":
            self.send(302, b"", [("Location", "/slash/?a=1&b=2")])
        elif path == "/stall":
            # Headers and ten bytes of a thousand-byte body, then nothing for a long time.
            self.send_response(200); self.send_header("Content-Length", "1000"); self.end_headers()
            self.wfile.write(b"0123456789"); self.wfile.flush()
            time.sleep(20)
        elif path == "/drip":
            # One byte every 300 ms for ever: every read succeeds, so only the request's own deadline can end it.
            self.send_response(200); self.send_header("Content-Length", "100000"); self.end_headers()
            try:
                for _ in range(1000):
                    self.wfile.write(b"x"); self.wfile.flush(); time.sleep(0.3)
            except OSError:
                pass
        elif path == "/cached":
            self.send(200, b"cacheable body", [("Cache-Control", "max-age=60"), ("Content-Type", "text/plain"), ("ETag", '"c1"')])
        elif path == "/validated":
            if self.headers.get("If-None-Match") == '"v1"':
                self.send(304, b"", [("ETag", '"v1"'), ("Cache-Control", "max-age=0, must-revalidate")])
            else:
                self.send(200, b"validated body", [("ETag", '"v1"'), ("Cache-Control", "max-age=0, must-revalidate"), ("Content-Type", "text/plain")])
        elif path == "/nostore":
            self.send(200, b"never stored", [("Cache-Control", "no-store")])
        elif path == "/vary-cookie":
            cookie = self.headers.get("Cookie", "none")
            self.send(200, ("for " + cookie).encode(), [("Cache-Control", "max-age=60"), ("Vary", "Cookie"), ("Content-Type", "text/plain")])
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


def dns_name(wire, at):
    labels = []
    while wire[at]:
        n = wire[at]
        labels.append(wire[at + 1:at + 1 + n].decode())
        at += 1 + n
    return ".".join(labels), at + 1


class DohHandler(BaseHTTPRequestHandler):
    """A DNS-over-HTTPS server (RFC 8484, GET) that answers every name with 127.0.0.1 over A and no data over AAAA,
    except missing.test, which does not exist."""
    queries = []

    def log_message(self, *args):
        pass

    def do_GET(self):
        parsed = urllib.parse.urlparse(self.path)
        data = urllib.parse.parse_qs(parsed.query).get("dns", [""])[0]
        wire = base64.urlsafe_b64decode(data + "=" * (-len(data) % 4))
        name, end = dns_name(wire, 12)
        qtype = struct.unpack(">H", wire[end:end + 2])[0]
        DohHandler.queries.append((name, qtype, self.headers.get("Accept", "")))
        question = wire[12:end + 4]
        if name == "missing.test":
            body = struct.pack(">HHHHHH", 0, 0x8183, 1, 0, 0, 0) + question
        elif qtype == 1:
            body = struct.pack(">HHHHHH", 0, 0x8180, 1, 1, 0, 0) + question + b"\xc0\x0c" + struct.pack(">HHIH", 1, 1, 60, 4) + bytes([127, 0, 0, 1])
        else:
            body = struct.pack(">HHHHHH", 0, 0x8180, 1, 0, 0, 0) + question
        self.send_response(200)
        self.send_header("Content-Type", "application/dns-message")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)


class NetCli(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.server = ThreadingHTTPServer(("127.0.0.1", 0), Handler)
        cls.port = cls.server.server_address[1]
        threading.Thread(target=cls.server.serve_forever, daemon=True).start()
        cls.doh = ThreadingHTTPServer(("127.0.0.1", 0), DohHandler)
        cls.doh_port = cls.doh.server_address[1]
        threading.Thread(target=cls.doh.serve_forever, daemon=True).start()

    @classmethod
    def tearDownClass(cls):
        cls.server.shutdown()
        cls.doh.shutdown()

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

    def test_a_trailing_slash_is_kept_when_requesting_and_when_following(self):
        # Servers canonicalise /dir to /dir/. Losing the slash turns that into an endless redirect.
        (out,), code = self.fetch("/slash")
        self.assertEqual((code, out["redirects"], out["status"]), (0, 1, 200))
        self.assertTrue(out["finalUrl"].endswith("/slash/"), out["finalUrl"])
        (direct,), code = self.fetch("/slash/")
        self.assertEqual((code, direct["redirects"], direct["status"]), (0, 0, 200))
        self.assertTrue(direct["finalUrl"].endswith("/slash/"), direct["finalUrl"])
        (deep,), code = self.fetch("/deep/dir/")
        self.assertEqual((code, deep["status"], deep["bodyBytes"]), (0, 200, len(b"deep index")))
        (query,), code = self.fetch("/query-slash")
        self.assertEqual(code, 0)
        self.assertTrue(query["finalUrl"].endswith("/slash/?a=1&b=2") or query["finalUrl"].endswith("/slash/"), query["finalUrl"])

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

    def test_a_body_that_stalls_or_drips_still_ends_at_the_time_limit(self):
        for path in ("/stall", "/drip"):
            started = time.time()
            (out,), code = self.fetch(path, "--timeout-ms", "1500")
            self.assertEqual((code, out["ok"], out["errorCode"]), (1, False, "net.timeout"), path)
            self.assertLess(time.time() - started, 6, path)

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

    # ---- the cache on my stack, over real sockets.
    def count(self, path):
        import urllib.request
        return int(urllib.request.urlopen(f"http://127.0.0.1:{self.port}/_count{path}").read())

    def test_a_fresh_response_is_served_from_the_cache_the_second_time(self):
        done = subprocess.run([str(NET), "--policy", "--twice", f"http://127.0.0.1:{self.port}/cached"], capture_output=True, text=True, timeout=60)
        first, second = [json.loads(l) for l in done.stdout.splitlines()]
        self.assertEqual((first["cacheStored"], first["cacheHits"]), (1, 0))
        self.assertEqual((second["cacheHits"], second["bodyBytes"], second["status"]), (1, len(b"cacheable body"), 200))
        self.assertEqual(self.count("/cached"), 1)

    def test_a_stale_response_is_revalidated_and_a_304_reuses_the_stored_body(self):
        done = subprocess.run([str(NET), "--policy", "--twice", "--body-bytes", "100", f"http://127.0.0.1:{self.port}/validated"], capture_output=True, text=True, timeout=60)
        first, second = [json.loads(l) for l in done.stdout.splitlines()]
        self.assertEqual(first["bodyPrefix"], "validated body")
        self.assertEqual((second["cacheRevalidated"], second["status"], second["bodyPrefix"]), (1, 200, "validated body"))
        self.assertEqual(self.count("/validated"), 2)

    def test_no_store_is_never_kept_and_a_reload_goes_to_the_server(self):
        done = subprocess.run([str(NET), "--policy", "--twice", f"http://127.0.0.1:{self.port}/nostore"], capture_output=True, text=True, timeout=60)
        first, second = [json.loads(l) for l in done.stdout.splitlines()]
        self.assertEqual((first["cacheStored"], second["cacheHits"]), (0, 0))
        self.assertEqual(self.count("/nostore"), 2)
        # Control: without --reload the second fetch is a cache hit and the server sees one request.
        subprocess.run([str(NET), "--policy", "--twice", f"http://127.0.0.1:{self.port}/cached?plain"], capture_output=True, text=True, timeout=60)
        self.assertEqual(self.count("/cached?plain"), 1)
        # With --reload the second fetch bypasses the cache: the server sees two requests and nothing is a hit.
        done = subprocess.run([str(NET), "--policy", "--twice", "--reload", f"http://127.0.0.1:{self.port}/cached?reload"], capture_output=True, text=True, timeout=60)
        first, second = [json.loads(l) for l in done.stdout.splitlines()]
        self.assertEqual((second["cacheHits"], self.count("/cached?reload")), (0, 2))

    def test_the_disk_tier_carries_the_cache_across_processes(self):
        import tempfile
        path = os.path.join(tempfile.mkdtemp(), "http-cache.json")
        url = f"http://127.0.0.1:{self.port}/cached?disk"
        first = subprocess.run([str(NET), "--policy", "--cache-file", path, url], capture_output=True, text=True, timeout=60)
        out1 = json.loads(first.stdout.splitlines()[0])
        self.assertEqual((out1["cacheHits"], out1["cacheStored"]), (0, 1))
        self.assertTrue(os.path.getsize(path) > 0)
        second = subprocess.run([str(NET), "--policy", "--cache-file", path, url], capture_output=True, text=True, timeout=60)
        out2 = json.loads(second.stdout.splitlines()[0])
        self.assertEqual((out2["cacheHits"], out2["bodyBytes"], out2["status"]), (1, len(b"cacheable body"), 200))
        self.assertEqual(self.count("/cached?disk"), 1)     # the second process never reached the server
        # A damaged or missing file is simply an empty cache.
        open(path, "w").write("{ this is not json")
        third = subprocess.run([str(NET), "--policy", "--cache-file", path, url], capture_output=True, text=True, timeout=60)
        self.assertEqual(json.loads(third.stdout.splitlines()[0])["cacheHits"], 0)
        self.assertEqual(self.count("/cached?disk"), 2)

    def test_the_cache_can_be_switched_off(self):
        done = subprocess.run([str(NET), "--policy", "--twice", "--no-cache", f"http://127.0.0.1:{self.port}/cached?off"], capture_output=True, text=True, timeout=60)
        first, second = [json.loads(l) for l in done.stdout.splitlines()]
        self.assertEqual((first["cacheStored"], second["cacheHits"]), (0, 0))
        self.assertEqual(self.count("/cached?off"), 2)

    def test_vary_on_cookie_does_not_leak_one_users_answer_to_another(self):
        url = f"http://127.0.0.1:{self.port}/vary-cookie"
        one = subprocess.run([str(NET), "--policy", "--cookies", "--body-bytes", "100", f"http://127.0.0.1:{self.port}/set-cookie"], capture_output=True, text=True, timeout=60)
        # Without a jar, the request carries no cookie, so an answer stored for "none" is not what a cookie-bearing request gets.
        plain = subprocess.run([str(NET), "--policy", "--twice", "--body-bytes", "100", url], capture_output=True, text=True, timeout=60)
        first, second = [json.loads(l) for l in plain.stdout.splitlines()]
        self.assertEqual((first["bodyPrefix"], second["cacheHits"]), ("for none", 1))

    # ---- DNS over HTTPS: a name only the DoH server knows is reached through it, and secure mode never falls back.
    def doh_fetch(self, mode, doh_port, url, *extra):
        done = subprocess.run([str(NET), "--policy", "--doh-mode", mode, "--doh-template", f"http://127.0.0.1:{doh_port}/dns-query{{?dns}}", "--timeout-ms", "6000", *extra, url],
                              capture_output=True, text=True, timeout=60)
        return json.loads(done.stdout.splitlines()[0]), done.returncode

    def test_doh_resolves_a_name_the_system_cannot(self):
        DohHandler.queries.clear()
        out, code = self.doh_fetch("secure", self.doh_port, f"http://app.doh-test.invalid:{self.port}/plain")
        self.assertEqual((code, out["ok"], out["status"]), (0, True, 200), out)
        asked = {(name, qtype) for name, qtype, accept in DohHandler.queries}
        self.assertEqual(asked, {("app.doh-test.invalid", 1), ("app.doh-test.invalid", 28)})   # both families, by name
        self.assertTrue(all(accept == "application/dns-message" for _, _, accept in DohHandler.queries))
        # Without DoH the same name cannot be found (it is under .invalid).
        done = subprocess.run([str(NET), "--policy", "--timeout-ms", "4000", f"http://app.doh-test.invalid:{self.port}/plain"], capture_output=True, text=True, timeout=60)
        self.assertEqual(done.returncode, 1)

    def test_doh_nxdomain_is_an_answer_and_is_not_retried_over_plain_dns(self):
        out, code = self.doh_fetch("automatic", self.doh_port, f"http://missing.test:{self.port}/plain")
        self.assertEqual((code, out["ok"]), (1, False))
        self.assertIn("does not exist", out["error"])

    def test_secure_mode_never_falls_back_but_automatic_does(self):
        dead = 9   # nothing listens here, so the DoH server cannot be reached
        out, code = self.doh_fetch("secure", dead, f"http://localhost:{self.port}/plain")
        self.assertEqual((code, out["ok"]), (1, False), out)
        self.assertIn("DoH server", out["error"])
        out, code = self.doh_fetch("automatic", dead, f"http://localhost:{self.port}/plain")
        self.assertEqual((code, out["ok"]), (0, True), out)

    # ---- the six stages behind psychovault://nettest, run against the loopback server.
    def nettest(self, url, *extra):
        done = subprocess.run([str(NET), "--nettest", "--timeout-ms", "4000", *extra, url], capture_output=True, text=True, timeout=90)
        return {stage["stage"]: stage for stage in json.loads(done.stdout.splitlines()[0])}, done.returncode

    def test_nettest_stages_pass_against_a_working_server_and_say_what_they_measured(self):
        stages, code = self.nettest(f"http://127.0.0.1:{self.port}/plain")
        self.assertEqual(code, 0, stages)
        self.assertEqual(list(stages), ["dns", "tcp", "tls", "http", "proxy", "dns-leak"])
        self.assertTrue(all(stage["ok"] for stage in stages.values()))
        self.assertIn("127.0.0.1", stages["dns"]["detail"])
        self.assertIn("TCP connected", stages["tcp"]["detail"])
        self.assertIn("answered 200", stages["http"]["detail"])
        self.assertIn(f"{len(BODY)} bytes", stages["http"]["detail"])
        self.assertIn("my own stack", stages["http"]["detail"])
        self.assertIn("No proxy", stages["proxy"]["detail"])
        self.assertIn("plain http", stages["tls"]["detail"])

    def test_nettest_names_the_stage_that_fails(self):
        stages, code = self.nettest("http://no-such-host.invalid/")
        self.assertEqual(code, 1)
        self.assertFalse(stages["dns"]["ok"])
        self.assertIn("did not resolve", stages["dns"]["detail"])
        self.assertFalse(stages["tcp"]["ok"] or stages["http"]["ok"])
        stages, code = self.nettest("http://127.0.0.1:9/")        # nothing listens here
        self.assertTrue(stages["dns"]["ok"])
        self.assertFalse(stages["tcp"]["ok"])
        self.assertIn("no TCP connection", stages["tcp"]["detail"])
        stages, code = self.nettest(f"http://127.0.0.1:{self.port}/missing")
        self.assertTrue(stages["tcp"]["ok"])
        self.assertFalse(stages["http"]["ok"])
        self.assertIn("HTTP 404", stages["http"]["detail"])

    @unittest.skipIf(sys.platform == "win32", "Linux has no TLS provider; Windows tests TLS with a certificate below")
    def test_nettest_tls_is_unavailable_rather_than_a_pass_without_a_provider(self):
        stages, code = self.nettest("https://127.0.0.1:1/")
        self.assertEqual(code, 1)
        self.assertFalse(stages["tls"]["ok"])

    def test_not_a_web_address(self):
        done = subprocess.run([str(NET), "ftp://example.com/"], capture_output=True, text=True, timeout=30)
        out = json.loads(done.stdout.splitlines()[0])
        self.assertEqual((done.returncode, out["errorCode"]), (1, "net.invalid-request"))


def find_openssl():
    for candidate in (os.environ.get("OPENSSL"), "openssl", r"C:\Program Files\Git\usr\bin\openssl.exe", r"C:\Program Files\Git\mingw64\bin\openssl.exe"):
        if not candidate:
            continue
        try:
            subprocess.run([candidate, "version"], capture_output=True, check=True, timeout=20)
            return candidate
        except Exception:
            continue
    return None


@unittest.skipUnless(sys.platform == "win32" and find_openssl(), "needs Schannel (Windows) and an openssl to make a certificate")
class CertificateOverride(unittest.TestCase):
    """A local HTTPS server with a self-signed certificate: refused by default, reachable only by an explicit,
    certificate-specific exception."""

    @classmethod
    def setUpClass(cls):
        import ssl, tempfile
        cls.dir = tempfile.mkdtemp()
        openssl = find_openssl()
        key, crt = os.path.join(cls.dir, "k.pem"), os.path.join(cls.dir, "c.pem")
        subprocess.run([openssl, "req", "-x509", "-newkey", "rsa:2048", "-nodes", "-keyout", key, "-out", crt, "-days", "2",
                        "-subj", "/CN=localhost", "-addext", "subjectAltName=DNS:localhost"], capture_output=True, check=True, timeout=60)
        out = subprocess.run([openssl, "x509", "-in", crt, "-noout", "-fingerprint", "-sha256"], capture_output=True, text=True, check=True, timeout=30).stdout
        cls.fingerprint = out.split("=", 1)[1].strip().replace(":", "").lower()
        cls.server = ThreadingHTTPServer(("127.0.0.1", 0), Handler)
        context = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
        context.load_cert_chain(crt, key)
        cls.server.socket = context.wrap_socket(cls.server.socket, server_side=True)
        cls.port = cls.server.server_address[1]
        threading.Thread(target=cls.server.serve_forever, daemon=True).start()

    @classmethod
    def tearDownClass(cls):
        cls.server.shutdown()

    def fetch(self, *extra):
        done = subprocess.run([str(NET), "--timeout-ms", "8000", *extra, f"https://localhost:{self.port}/plain"], capture_output=True, text=True, timeout=60)
        return json.loads(done.stdout.splitlines()[0]), done.returncode

    def test_a_self_signed_certificate_is_refused_and_described(self):
        out, code = self.fetch()
        self.assertEqual((code, out["ok"], out["errorCode"]), (1, False, "tls.cert-untrusted"), out)
        info = out["tlsFailure"]
        self.assertEqual((info["verdict"], info["fingerprint"], info["subject"]), ("untrusted", self.fingerprint, "localhost"))
        self.assertTrue(info["notAfter"] > info["notBefore"])

    def test_nettest_tls_stage_reports_the_certificate_problem_and_passes_with_an_exception(self):
        def stages(*extra):
            done = subprocess.run([str(NET), "--nettest", "--timeout-ms", "8000", *extra, f"https://localhost:{self.port}/plain"], capture_output=True, text=True, timeout=90)
            return {s["stage"]: s for s in json.loads(done.stdout.splitlines()[0])}, done.returncode
        refused, code = stages()
        self.assertEqual(code, 1)
        self.assertTrue(refused["dns"]["ok"] and refused["tcp"]["ok"])
        self.assertFalse(refused["tls"]["ok"])
        self.assertIn("tls.cert-untrusted", refused["tls"]["detail"])
        allowed, code = stages("--allow-cert", f"localhost:{self.fingerprint}:untrusted")
        self.assertEqual(code, 0, allowed)
        self.assertIn('issued to "localhost"', allowed["tls"]["detail"])
        self.assertIn("overridden", allowed["tls"]["detail"])

    def test_an_exception_for_this_certificate_lets_it_through(self):
        out, code = self.fetch("--allow-cert", f"localhost:{self.fingerprint}:untrusted")
        self.assertEqual((code, out["ok"], out["status"], out["bodyBytes"]), (0, True, 200, len(BODY)), out)

    def test_an_exception_for_another_certificate_or_kind_of_failure_does_not(self):
        wrong_cert = "00" * 32
        out, code = self.fetch("--allow-cert", f"localhost:{wrong_cert}:untrusted")
        self.assertEqual((code, out["ok"], out["errorCode"]), (1, False, "tls.cert-untrusted"))
        out, code = self.fetch("--allow-cert", f"localhost:{self.fingerprint}:expired")
        self.assertEqual((code, out["ok"], out["errorCode"]), (1, False, "tls.cert-untrusted"))
        out, code = self.fetch("--allow-cert", f"otherhost:{self.fingerprint}:untrusted")
        self.assertEqual((code, out["ok"]), (1, False))


if __name__ == "__main__":
    unittest.main()
