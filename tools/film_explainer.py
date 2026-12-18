#!/usr/bin/env python3
"""film_explainer.py - the explainer's run, from above, as a video.

    film_explainer.py [EXPLAINER.html] OUT.mp4

Plays the run inside viewer/underneath.html (the default) from its first tic to
its last on the 3D level: every world's marine (faces twice as tall), trails,
kills, forks and the collapse, without the memory parts. Ten tics a frame (ten times the game's
speed), slower through the first fork and the collapse, then the whole level.

The page runs in headless Chrome on a clock of its own: each frame is drawn,
then sent to a small local server, so the film has every frame whatever the
machine's speed. Needs google-chrome (or chromium) and ffmpeg. The output is
near lossless (crf 12), to be cut again: cut_highlights.py --then OUT.mp4.
"""
import http.server
import os
import shutil
import socket
import subprocess
import sys
import tempfile
import threading
import time

FPS = 35
FAST = 10           # tics a frame
HOLD = 2.5          # seconds on the whole level at the end

HEAD = """<script>
// film mode: the page's clock and its frames are driven from outside
window.__VT = 0; window.__RAF = [];
performance.now = () => window.__VT;
window.requestAnimationFrame = cb => { window.__RAF.push(cb); return window.__RAF.length; };
</script>
<style>#text,nav,#by{display:none!important}body{overflow:hidden}#stage{flex:none!important;width:1920px!important;height:1080px!important;min-height:0!important}</style>
"""

TAIL = """<script>
(async () => {
  const FPS = %(fps)d, FAST = %(fast)g, HOLD = %(hold)g;
  await document.fonts.ready;
  if (!FACES.complete) await new Promise(r => FACES.onload = r);
  await new Promise(r => setTimeout(r, 300));
  // the worlds, not their memory: no pages by the faces, no memory bar, no
  // floors tinted where worlds differ; faces twice as tall, for a video
  block = () => {}; drawBar = () => {};
  const tint0 = tintFloors; tintFloors = o => tint0(o, -1);
  const face0 = marine;
  marine = (p, idx, ring) => { const f = faceH; faceH = f * 2; face0(p, idx, ring); faceH = f; };
  const [KT, SV, , NWC] = LV.events.collapse;
  // tics a frame: slower through the first fork and the collapse
  const SLOW = [[FORK1 - 20, FORK1 + 50, 2.5, 60], [KT - 50, KT + 60, 1.2, 80]];
  const speed = t => SLOW.reduce((s, [a, b, v, ramp]) =>
    Math.min(s, v + (FAST - v) * Math.min(1, (t < a ? a - t : t > b ? t - b : 0) / ramp)), FAST);
  let FT = 0;
  function caption(T) {
    const n = T >= KT ? 1 : liveAt(T).length;      // folded in one tic; the faces fly after
    g.save();
    g.textAlign = "left"; g.textBaseline = "alphabetic";
    g.font = "400 30px DoomHUD"; g.fillStyle = "#ece9e4";
    g.fillText("THE SAME RUN, FROM ABOVE", 36, 58);
    g.font = "400 22px DoomHUD"; g.fillStyle = "#8d8880";
    g.fillText("TIC " + Math.floor(T) + "   " + n + (n === 1 ? " WORLD" : " WORLDS"), 36, 92);
    if (T >= KT && T < KT + 90) {
      g.fillStyle = C.read;
      g.fillText("FOLD: " + NWC + " WORLDS INTO TIMELINE " + SV, 36, 124);
    }
    g.restore();
  }
  scenes.push({title: "", detail: "", dur: 1e9, box: "full", minExt: 1700, T: () => FT,
               trail: () => ({T: FT, window: 420, fade: true, alpha: 0.6, width: 2.5}),
               draw(T) { drawLevel(T, {}); caption(T); }});
  go(scenes.length - 1);
  const out = document.createElement("canvas");
  out.width = glc.width; out.height = glc.height;
  const o = out.getContext("2d");
  let n = 0, held = 0;
  for (;;) {
    __VT += 1000 / FPS;
    for (const cb of __RAF.splice(0)) cb(__VT);
    o.drawImage(glc, 0, 0); o.drawImage(ov, 0, 0);
    const blob = await new Promise(r => out.toBlob(r, "image/jpeg", 0.95));
    await fetch("/frame?" + n++, {method: "POST", body: blob});
    if (FT >= LV.end) { if (++held >= HOLD * FPS) break; }
    else FT = Math.min(LV.end, FT + speed(FT));
  }
  await fetch("/done?" + n, {method: "POST", body: ""});
})().catch(e => fetch("/error", {method: "POST", body: String(e && e.stack || e)}));
</script>
"""


def chrome():
    for c in ("google-chrome", "google-chrome-stable", "chromium", "chromium-browser"):
        if shutil.which(c):
            return c
    sys.exit("film_explainer.py: needs google-chrome or chromium")


def main():
    args = sys.argv[1:]
    if len(args) == 1:
        args = [os.path.join(os.path.dirname(__file__), "..", "viewer", "underneath.html")] + args
    if len(args) != 2:
        sys.exit(__doc__)
    page, out = args
    html = open(page).read()
    assert "<head>" in html and "</body>" in html, "not the explainer page"
    html = html.replace("<head>", "<head>\n" + HEAD, 1)
    html = html.replace("</body>", TAIL % {"fps": FPS, "fast": FAST, "hold": HOLD} + "</body>", 1)

    with tempfile.TemporaryDirectory() as td:
        os.mkdir(os.path.join(td, "frames"))
        open(os.path.join(td, "film.html"), "w").write(html)
        state = {"done": None, "error": None}

        class H(http.server.SimpleHTTPRequestHandler):
            def __init__(self, *a, **k):
                super().__init__(*a, directory=td, **k)

            def do_POST(self):
                body = self.rfile.read(int(self.headers.get("Content-Length", 0)))
                path, _, q = self.path.partition("?")
                if path == "/frame":
                    open(os.path.join(td, "frames", "%06d.jpg" % int(q)), "wb").write(body)
                elif path == "/done":
                    state["done"] = int(q)
                elif path == "/error":
                    state["error"] = body.decode(errors="replace")
                self.send_response(204)
                self.end_headers()

            def log_message(self, *a):
                pass

        with socket.socket() as s:
            s.bind(("127.0.0.1", 0))
            port = s.getsockname()[1]
        srv = http.server.ThreadingHTTPServer(("127.0.0.1", port), H)
        threading.Thread(target=srv.serve_forever, daemon=True).start()
        br = subprocess.Popen([chrome(), "--headless=new", "--no-first-run", "--no-default-browser-check",
                               "--user-data-dir=" + os.path.join(td, "profile"), "--window-size=1920,1200",
                               "--force-device-scale-factor=1", "--hide-scrollbars",
                               "--use-angle=swiftshader", "--enable-unsafe-swiftshader",
                               "http://127.0.0.1:%d/film.html" % port],
                              stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        try:
            t0, last = time.time(), -1
            while state["done"] is None and state["error"] is None:
                time.sleep(1)
                n = len(os.listdir(os.path.join(td, "frames")))
                if n != last:
                    t0, last = time.time(), n
                    print("\r%d frames" % n, end="", file=sys.stderr, flush=True)
                elif time.time() - t0 > 60:
                    sys.exit("\nfilm_explainer.py: no new frame for a minute")
                if br.poll() is not None:
                    sys.exit("\nfilm_explainer.py: the browser stopped")
        finally:
            br.terminate()
            br.wait()
            srv.shutdown()
        print(file=sys.stderr)
        if state["error"]:
            sys.exit("film_explainer.py: the page failed: " + state["error"])
        n = state["done"]
        # a dip to black at the end; the start is faded where it is cut in. JPEG
        # frames are full range: made limited and untagged like the game's own
        # recording, so the two join into one stream with one set of colours
        subprocess.run(["ffmpeg", "-loglevel", "error", "-y", "-framerate", str(FPS),
                        "-i", os.path.join(td, "frames", "%06d.jpg"),
                        "-vf", "scale=out_range=tv,format=yuv420p,setparams=range=unknown:colorspace=unknown,"
                               "fade=t=out:st=%.3f:d=0.6" % (n / FPS - 0.6),
                        "-c:v", "libx264", "-preset", "veryfast", "-crf", "12", "-pix_fmt", "yuv420p",
                        "-r", str(FPS), out], check=True)
        print("%s: %d frames, %.1f s" % (out, n, n / FPS))


if __name__ == "__main__":
    main()
