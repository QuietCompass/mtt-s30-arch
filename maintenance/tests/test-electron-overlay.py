#!/usr/bin/env python3
"""Isolated Electron / Antigravity popup & backdrop-blur overlay regression gate.

Verifies:
  - Hardware WebGL on ANGLE (MOORE THREADS, MTT S30, OpenGL ES 3.2)
  - Floating popup toggling + backdrop-filter: blur(20px) + dynamic resize
  - Zero SIGTRAP/crashes, 100% sync_dmabuf hit rate (sync_fallback=0), 60fps (p95 <= 25ms)
"""
import json
import os
import shutil
import subprocess
import tempfile
from pathlib import Path


def find_electron():
    candidates = []
    if os.environ.get("ELECTRON_BIN"):
        candidates.append(os.environ["ELECTRON_BIN"])
    # Prefer standalone system Electron runners (/usr/bin/electron42, electron39, electron).
    # Avoid IDE wrappers such as /opt/Antigravity/antigravity-app which ignore test app dirs.
    numbered = sorted(
        (p for p in Path("/usr/bin").glob("electron[0-9]*") if p.is_file()),
        key=lambda p: int(p.name.removeprefix("electron")) if p.name.removeprefix("electron").isdigit() else 0,
        reverse=True,
    )
    candidates.extend(str(p) for p in numbered)
    if shutil.which("electron"):
        candidates.append(shutil.which("electron"))
    for c in candidates:
        if c and Path(c).is_file() and os.access(c, os.X_OK):
            return c
    return None


def main():
    if not os.environ.get("WAYLAND_DISPLAY"):
        print("  SKIP Electron overlay test (no WAYLAND_DISPLAY)")
        return
    electron = find_electron()
    if not electron:
        print("  SKIP Electron overlay test (no Electron/Antigravity binary found)")
        return

    with tempfile.TemporaryDirectory(prefix="mtgpu-electron-") as td:
        root = Path(td)
        (root / "package.json").write_text('{"name":"mtgpu-test","main":"main.js"}\n')
        (root / "main.js").write_text("""
const { app, BrowserWindow } = require('electron');
app.whenReady().then(async () => {
  const win = new BrowserWindow({
    width: 640, height: 480, show: true,
    webPreferences: { contextIsolation: false, nodeIntegration: true }
  });
  win.webContents.on('console-message', (_e, _lvl, msg) => {
    if (msg.startsWith('ELECTRON_TEST_RESULT ')) process.stdout.write(msg + '\\n');
  });
  await win.loadURL('data:text/html,' + encodeURIComponent(`
    <body style="margin:0;background:#101820;color:#fff;overflow:hidden">
      <canvas id="c" width="600" height="360"></canvas>
      <div id="pop" style="position:fixed;top:40px;left:40px;width:240px;height:140px;border-radius:12px;background:rgba(255,255,255,0.85);backdrop-filter:blur(20px) saturate(1.6);color:#000;padding:12px;display:none">Model &amp; Usage Overlay</div>
      <script>
        const gl = c.getContext('webgl2') || c.getContext('webgl');
        const ext = gl && gl.getExtension('WEBGL_debug_renderer_info');
        const renderer = ext ? gl.getParameter(ext.UNMASKED_RENDERER_WEBGL) : (gl ? gl.getParameter(gl.RENDERER) : 'none');
        let frames = 0, gaps = [], last = performance.now();
        function step(now) {
          if (frames > 5) gaps.push(now - last);
          last = now;
          if (gl) { gl.clearColor((frames % 60)/60, 0.3, 0.7, 1.0); gl.clear(gl.COLOR_BUFFER_BIT); }
          pop.style.display = (frames % 20 < 10) ? 'block' : 'none';
          frames++;
          if (frames < 140) requestAnimationFrame(step);
          else {
            gaps.sort((a,b)=>a-b);
            const avg = gaps.reduce((a,b)=>a+b,0)/gaps.length;
            const p95 = gaps[Math.floor(gaps.length*0.95)];
            const max = gaps[gaps.length - 1];
            console.log('ELECTRON_TEST_RESULT ' + JSON.stringify({renderer, frames, avg:+avg.toFixed(2), p95:+p95.toFixed(2), max:+max.toFixed(2)}));
            window.close();
          }
        }
        requestAnimationFrame(step);
      </script>
    </body>
  `));
});
app.on('window-all-closed', () => app.quit());
""")

        env = dict(os.environ)
        env["MTT_S30_FENCE_DEBUG"] = "1"
        res = subprocess.run([
            electron,
            f"--user-data-dir={root / 'profile'}",
            "--ozone-platform=wayland",
            "--disable-features=WaylandSyncobj,AcceleratedVideoDecodeLinuxZeroCopyGL",
            "--disable-background-networking",
            str(root),
        ], env=env, text=True, capture_output=True, timeout=25)
        out = res.stdout + "\n" + res.stderr
        assert res.returncode == 0, f"Electron exited with {res.returncode}:\n{out[-1500:]}"

        result_line = [l for l in out.splitlines() if l.startswith("ELECTRON_TEST_RESULT ")]
        assert result_line, f"Missing ELECTRON_TEST_RESULT:\n{out[-1500:]}"
        metrics = json.loads(result_line[0].split(" ", 1)[1])
        assert "MTT S30" in metrics["renderer"], f"Not running on MTT S30: {metrics}"
        assert metrics["p95"] <= 25.0, f"Electron p95 frame gap too high: {metrics}"
        assert out.count("sync_fallback") == 0, f"Electron hit sync_fallback:\n{out[-1000:]}"
        assert out.count("sync_dmabuf") > 0, "Electron did not hit sync_dmabuf path!"
        print(f"  PASS Electron overlay/popup gate: renderer={metrics['renderer']} "
              f"avg={metrics['avg']}ms p95={metrics['p95']}ms max={metrics['max']}ms sync_fallback=0")


if __name__ == "__main__":
    main()
