"""P4/S105: my HTTP/2 client against Node's HTTP/2 server over cleartext h2c on loopback. The server is someone
else's implementation of RFC 9113, so this checks my frame, HPACK and flow-control code against a peer I did not
write: byte-exact large downloads and uploads, header blocks that need CONTINUATION, trailers, redirects,
gzip and brotli bodies, and one connection carrying several requests. Skipped when node is not installed."""
import hashlib, json, os, pathlib, shutil, subprocess, sys, unittest

ROOT = pathlib.Path(__file__).resolve().parents[1]
NET = pathlib.Path(os.environ.get("PV_NET", ROOT / "build" / ("pv-net.exe" if sys.platform == "win32" else "pv-net")))
NODE = shutil.which("node")


def pattern(n):
    return bytes(((k * 31 + (k >> 8)) & 255) for k in range(n))


@unittest.skipUnless(NODE and NET.exists(), "needs node and a built pv-net")
class H2Interop(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.server = subprocess.Popen([NODE, str(ROOT / "tests" / "Psycho_h2_server.js")], stdout=subprocess.PIPE, text=True)
        cls.base = "http://127.0.0.1:%d" % int(cls.server.stdout.readline())

    @classmethod
    def tearDownClass(cls):
        cls.server.kill()
        cls.server.wait()

    def run_net(self, *args):
        out = subprocess.run([str(NET), "--h2c", "--timeout-ms", "30000", *args], capture_output=True, text=True, timeout=120).stdout
        return [json.loads(line) for line in out.splitlines() if line.startswith("{")]

    def one(self, path, *extra):
        rows = self.run_net(*extra, self.base + path)
        self.assertEqual(len(rows), 1, rows)
        return rows[0]

    def test_small_response_is_http2(self):
        row = self.one("/small")
        self.assertTrue(row["ok"], row)
        self.assertEqual((row["protocol"], row["status"], row["bodyBytes"]), ("h2", 200, 8))

    def test_three_megabyte_download_is_byte_exact(self):
        row = self.one("/big")
        self.assertEqual(row["bodyBytes"], 3 * 1024 * 1024)
        self.assertEqual(row["sha256"], hashlib.sha256(pattern(3 * 1024 * 1024)).hexdigest())

    def test_uploads_obey_flow_control(self):
        for size in (100, 70000, 3000000):
            row = self.one("/echo", "--post-bytes", str(size))
            self.assertTrue(row["ok"], row)
            self.assertEqual(row["sha256"], hashlib.sha256(pattern(size)).hexdigest(), size)

    def test_compressed_bodies(self):
        for path in ("/gzip", "/br"):
            row = self.one(path)
            self.assertTrue(row["ok"] and row["bodyBytes"] == 15007, (path, row))

    def test_redirect_headers_and_trailers(self):
        row = self.one("/redirect")
        self.assertTrue(row["ok"] and row["redirects"] == 1 and row["bodyBytes"] == 8, row)
        row = self.one("/headers")  # 60 headers of 300+ bytes: the block is split into CONTINUATION frames
        self.assertTrue(row["ok"] and row["bodyBytes"] == 2, row)
        row = self.one("/trailers")
        self.assertTrue(row["ok"] and row["bodyBytes"] == 1, row)
        row = self.one("/404")
        self.assertEqual((row["status"], row["protocol"]), (404, "h2"))

    def test_one_connection_carries_many_requests(self):
        rows = self.run_net(*[self.base + "/small"] * 6)
        self.assertEqual(len(rows), 6)
        self.assertTrue(all(r["ok"] and r["protocol"] == "h2" for r in rows), rows)
        self.assertFalse(rows[0]["reusedConnection"])
        self.assertTrue(all(r["reusedConnection"] for r in rows[1:]), [r["reusedConnection"] for r in rows])


if __name__ == "__main__":
    unittest.main()
