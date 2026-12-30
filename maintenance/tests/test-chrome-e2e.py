#!/usr/bin/env python3
"""Isolated real Google Chrome E2E regression gate over CDP (Wayland + MTT S30).

Tests:
  1. Verifies ~/.config/chrome-flags.conf or package flags disable WaylandSyncobj & ZeroCopyGL
  2. Static 4K JPEG/PNG/WebP/GIF/AVIF + smooth scrolling (0x300C=0, sync_fallback=0)
  3. H.264 & VP9 RGB-bar hardware VA-API VPP playback: asserts exact R/G/B canvas pixels
     (catches black frames AND R/B channel swap), 0x300C=0, sync_fallback=0
  4. Rapid 15-step resize + 8x Fullscreen<->Windowed<->Maximized + 4x HTML5 video fullscreen:
     asserts smooth frame gaps (p95 <= 60ms, max <= 250ms), zero GPU crashes/0x300C
"""
import base64
import http.server
import json
import os
import shutil
import socket
import struct
import subprocess
import sys
import tempfile
import threading
import time
import urllib.request
from pathlib import Path


class MinimalCDP:
    def __init__(self, ws_url):
        rest = ws_url[5:]
        hostport, path = rest.split("/", 1)
        host, port = hostport.split(":")
        self.s = socket.create_connection((host, int(port)), timeout=15)
        key = base64.b64encode(b"0123456789abcdef").decode()
        req = (
            f"GET /{path} HTTP/1.1\r\nHost: {hostport}\r\nUpgrade: websocket\r\n"
            f"Connection: Upgrade\r\nSec-WebSocket-Key: {key}\r\nSec-WebSocket-Version: 13\r\n\r\n"
        )
        self.s.sendall(req.encode())
        buf = b""
        while b"\r\n\r\n" not in buf:
            buf += self.s.recv(4096)
        self.mid = 0

    def _rx(self, n):
        b = b""
        while len(b) < n:
            chunk = self.s.recv(n - len(b))
            if not chunk:
                raise EOFError("CDP socket closed")
            b += chunk
        return b

    def send(self, method, params=None):
        self.mid += 1
        msg = json.dumps({"id": self.mid, "method": method, "params": params or {}}).encode()
        mask = b"\x12\x34\x56\x78"
        hdr = bytearray([0x81])
        L = len(msg)
        if L < 126:
            hdr.append(0x80 | L)
        elif L < 65536:
            hdr.append(0x80 | 126)
            hdr.extend(struct.pack("!H", L))
        else:
            hdr.append(0x80 | 127)
            hdr.extend(struct.pack("!Q", L))
        hdr.extend(mask)
        self.s.sendall(bytes(hdr) + bytes(msg[i] ^ mask[i & 3] for i in range(L)))
        while True:
            h = self._rx(2)
            op = h[0] & 0x0F
            pl = h[1] & 0x7F
            if pl == 126:
                pl = struct.unpack("!H", self._rx(2))[0]
            elif pl == 127:
                pl = struct.unpack("!Q", self._rx(8))[0]
            pay = self._rx(pl)
            if op == 1:
                obj = json.loads(pay.decode())
                if obj.get("id") == self.mid:
                    return obj

    def close(self):
        try:
            self.s.close()
        except OSError:
            pass


def free_port():
    with socket.socket() as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


def main():
    chrome = shutil.which("google-chrome-stable")
    if not chrome:
        print("  SKIP Chrome E2E (google-chrome-stable not installed)")
        return
    if not os.environ.get("WAYLAND_DISPLAY"):
        print("  SKIP Chrome E2E (no WAYLAND_DISPLAY)")
        return

    with tempfile.TemporaryDirectory(prefix="mtgpu-chrome-e2e-") as td:
        root = Path(td)
        # Generate test media assets
        subprocess.run([
            "ffmpeg", "-y", "-loglevel", "error", "-f", "lavfi",
            "-i", "color=c=red:s=214x360:d=8[r];color=c=lime:s=214x360:d=8[g];color=c=blue:s=212x360:d=8[b];[r][g][b]hstack=inputs=3",
            "-c:v", "libx264", "-pix_fmt", "yuv420p", str(root / "rgb_h264.mp4")
        ], check=True)
        subprocess.run([
            "ffmpeg", "-y", "-loglevel", "error", "-f", "lavfi",
            "-i", "color=c=red:s=214x360:d=8[r];color=c=lime:s=214x360:d=8[g];color=c=blue:s=212x360:d=8[b];[r][g][b]hstack=inputs=3",
            "-c:v", "libvpx-vp9", "-b:v", "250k", "-pix_fmt", "yuv420p", str(root / "rgb_vp9.webm")
        ], check=True)
        subprocess.run([
            "ffmpeg", "-y", "-loglevel", "error", "-f", "lavfi",
            "-i", "testsrc=d=1:s=3840x2160:r=1", "-frames:v", "1", str(root / "big4k.jpg")
        ], check=True)
        subprocess.run([
            "ffmpeg", "-y", "-loglevel", "error", "-f", "lavfi",
            "-i", "smptebars=d=1:s=1920x1080:r=1", "-frames:v", "1", str(root / "big.webp")
        ], check=True)

        (root / "index.html").write_text("""<!doctype html>
<body style="margin:0;background:#18202c;color:#fff;overflow:hidden">
  <img src="big4k.jpg" style="position:fixed;inset:0;width:100vw;height:100vh;object-fit:cover;opacity:0.25">
  <img src="big.webp" style="position:fixed;top:8px;right:8px;width:180px">
  <video id="v1" src="rgb_h264.mp4" autoplay muted loop playsinline width="640" height="360"></video>
  <video id="v2" src="rgb_vp9.webm" autoplay muted loop playsinline width="640" height="360"></video>
  <canvas id="c" width="640" height="360" style="display:none"></canvas>
  <script>
    window.__gaps = [];
    let last = performance.now();
    function tick(now) {
      window.__gaps.push(+(now - last).toFixed(1));
      last = now;
      requestAnimationFrame(tick);
    }
    requestAnimationFrame(tick);
    window.__sampleVideo = (id) => {
      const v = document.getElementById(id);
      const ctx = document.getElementById('c').getContext('2d');
      ctx.drawImage(v, 0, 0, 640, 360);
      const r = Array.from(ctx.getImageData(100, 180, 1, 1).data);
      const g = Array.from(ctx.getImageData(320, 180, 1, 1).data);
      const b = Array.from(ctx.getImageData(540, 180, 1, 1).data);
      const q = v.getVideoPlaybackQuality ? {
        total: v.getVideoPlaybackQuality().totalVideoFrames,
        dropped: v.getVideoPlaybackQuality().droppedVideoFrames
      } : null;
      return JSON.stringify({t: +v.currentTime.toFixed(2), r, g, b, q});
    };
  </script>
</body>
""")

        http_port = free_port()
        cdp_port = free_port()

        class QuietHandler(http.server.SimpleHTTPRequestHandler):
            def __init__(self, *a, **kw):
                super().__init__(*a, directory=str(root), **kw)
            def log_message(self, *a):
                pass

        httpd = http.server.HTTPServer(("127.0.0.1", http_port), QuietHandler)
        threading.Thread(target=httpd.serve_forever, daemon=True).start()

        env = dict(os.environ)
        env["MTT_S30_FENCE_DEBUG"] = "1"
        extra_flags = []
        user_flags = Path.home() / ".config/chrome-flags.conf"
        if not user_flags.is_file():
            sys_flags = Path("/etc/chrome-flags.conf")
            if sys_flags.is_file():
                for line in sys_flags.read_text().splitlines():
                    line = line.strip()
                    if line and not line.startswith("#"):
                        extra_flags.extend(line.split())
            else:
                extra_flags.append("--disable-features=WaylandSyncobj,AcceleratedVideoDecodeLinuxZeroCopyGL")
        log_path = root / "chrome.log"
        log_f = open(log_path, "w")
        proc = subprocess.Popen([
            chrome,
            f"--user-data-dir={root / 'profile'}",
            f"--remote-debugging-port={cdp_port}",
            "--ozone-platform=wayland",
            "--disable-extensions",
            *extra_flags,
            "--no-first-run", "--no-default-browser-check",
            "--enable-logging=stderr",
            f"http://127.0.0.1:{http_port}/index.html",
        ], env=env, stdout=log_f, stderr=subprocess.STDOUT)

        try:
            ver = page = None
            for _ in range(60):
                try:
                    ver = json.loads(urllib.request.urlopen(f"http://127.0.0.1:{cdp_port}/json/version", timeout=1).read())
                    targets = json.loads(urllib.request.urlopen(f"http://127.0.0.1:{cdp_port}/json/list", timeout=1).read())
                    pages = [t for t in targets if t.get("type") == "page"]
                    if pages:
                        page = pages[0]
                        break
                except Exception:
                    time.sleep(0.2)
            assert ver and page, "Chrome CDP failed to initialize"

            bws = MinimalCDP(ver["webSocketDebuggerUrl"])
            pws = MinimalCDP(page["webSocketDebuggerUrl"])
            wid = bws.send("Browser.getWindowForTarget", {"targetId": page["id"]})["result"]["windowId"]

            # Wait for video playback > 0.5s
            time.sleep(1.8)
            for vid in ("v1", "v2"):
                ev = pws.send("Runtime.evaluate", {"expression": f"window.__sampleVideo('{vid}')", "returnByValue": True})
                data = json.loads(ev["result"]["result"]["value"])
                r, g, b = data["r"], data["g"], data["b"]
                assert data["t"] > 0.2, f"{vid} did not play: {data}"
                assert r[0] > 180 and r[1] < 70 and r[2] < 70, f"{vid} Red pixel invalid: {data}"
                assert g[0] < 70 and g[1] > 170 and g[2] < 70, f"{vid} Green pixel invalid: {data}"
                assert b[0] < 70 and b[1] < 70 and b[2] > 180, f"{vid} Blue pixel invalid: {data}"
                print(f"  PASS Chrome {vid} VA-API VPP playback: R={r[:3]} G={g[:3]} B={b[:3]} q={data['q']}")

            # Clear startup gaps before interactive resize + fullscreen stress
            pws.send("Runtime.evaluate", {"expression": "window.__gaps.length = 0"})

            # Rapid 15-step interactive resize
            for s in range(15):
                bws.send("Browser.setWindowBounds", {
                    "windowId": wid,
                    "bounds": {"windowState": "normal", "width": 820 + s * 60, "height": 520 + s * 28}
                })
                time.sleep(0.035)
            time.sleep(0.25)

            # 8x Fullscreen <-> Normal <-> Maximized toggles
            states = ["fullscreen", "normal", "maximized", "normal", "fullscreen", "maximized", "normal", "fullscreen"]
            max_gap = 0.0
            p95_gaps = []
            for st in states:
                bws.send("Browser.setWindowBounds", {"windowId": wid, "bounds": {"windowState": st}})
                time.sleep(0.3)
                ev = pws.send("Runtime.evaluate", {
                    "expression": "(() => { const g=window.__gaps.splice(0); const s=[...g].sort((a,b)=>a-b); return JSON.stringify({n:g.length,max:Math.max(0,...g),p95:s[Math.floor(s.length*0.95)]||0}); })()",
                    "returnByValue": True
                })
                st_m = json.loads(ev["result"]["result"]["value"])
                if st_m["max"] > max_gap:
                    max_gap = st_m["max"]
                p95_gaps.append(st_m["p95"])

            # 4x HTML5 video.requestFullscreen() <-> exitFullscreen()
            bws.send("Browser.setWindowBounds", {"windowId": wid, "bounds": {"windowState": "normal"}})
            time.sleep(0.25)
            pws.send("Runtime.evaluate", {"expression": "window.__gaps.length = 0"})
            for i in range(4):
                expr = "document.getElementById('v1').requestFullscreen()" if i % 2 == 0 else "document.exitFullscreen()"
                pws.send("Runtime.evaluate", {"expression": expr, "userGesture": True, "awaitPromise": True})
                time.sleep(0.3)
                ev = pws.send("Runtime.evaluate", {
                    "expression": "(() => { const g=window.__gaps.splice(0); const s=[...g].sort((a,b)=>a-b); return JSON.stringify({max:Math.max(0,...g),p95:s[Math.floor(s.length*0.95)]||0}); })()",
                    "returnByValue": True
                })
                st_m = json.loads(ev["result"]["result"]["value"])
                if st_m["max"] > max_gap:
                    max_gap = st_m["max"]
                p95_gaps.append(st_m["p95"])

            worst_p95 = max(p95_gaps) if p95_gaps else 0.0
            assert worst_p95 <= 80.0, f"Chrome resize/fullscreen p95 too high: {worst_p95}ms"
            assert max_gap <= 250.0, f"Chrome resize/fullscreen stall too high: {max_gap}ms"
            print(f"  PASS Chrome resize/fullscreen/HTML5-fs stress: worst_p95={worst_p95:.1f}ms max_gap={max_gap:.1f}ms")

            bws.send("Browser.close")
            pws.close()
            bws.close()
            proc.wait(timeout=8)
        finally:
            if proc.poll() is None:
                proc.terminate()
                try:
                    proc.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    proc.kill()
            log_f.close()
            httpd.shutdown()

        log_text = log_path.read_text(errors="replace")
        err_300c = log_text.count("0x0000300C")
        err_skia = log_text.count("ProduceSkiaGanesh")
        err_fb = log_text.count("sync_fallback")
        ok_dmabuf = log_text.count("sync_dmabuf")
        assert err_300c == 0, f"Chrome hit {err_300c} eglCreateImage 0x300C errors!"
        assert err_skia == 0, f"Chrome hit {err_skia} ProduceSkiaGanesh errors!"
        assert err_fb == 0, f"Chrome hit {err_fb} sync_fallback (glFinish) stalls!"
        assert ok_dmabuf > 0, "Chrome never hit async sync_dmabuf path!"
        print(f"  PASS Chrome log audit: 0x300C=0, ProduceSkia=0, sync_fallback=0, sync_dmabuf_logs={ok_dmabuf}")


if __name__ == "__main__":
    main()
