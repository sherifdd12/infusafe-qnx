"""
Builds the InfuSafe demo video from a live run on QNX 8.0 (QEMU).

1. Text-to-speech for every segment (edge-tts).
2. A headless browser records the real dashboard (http://localhost:8080, served
   by dashd on QNX) while this script drives the scenarios through its API.
3. ffmpeg lays each narration clip at the time its segment started and muxes.

Run in WSL:  ~/vid/bin/python make_video.py
"""
import asyncio, json, os, re, subprocess, time, urllib.request, html

OUT = os.path.dirname(os.path.abspath(__file__))
TMP = os.path.join(OUT, "build")
os.makedirs(TMP, exist_ok=True)
API = "http://localhost:8080"
VOICE = "en-US-AndrewNeural"
ZOOM = "0.78"


def cmd(q):
    req = urllib.request.Request(f"{API}/api/cmd?{q}", method="POST")
    try:
        urllib.request.urlopen(req, timeout=3).read()
    except Exception as e:  # noqa: BLE001
        print("cmd failed", q, e)


SEGMENTS = [
    ("title", "Infusion pumps push medicine straight into a patient's vein. When something goes wrong, "
              "a blocked line, a failed sensor, or a software crash, the pump must stop, and fast. "
              "This is InfuSafe, an infusion pump safety stack built on QNX eight."),
    ("term", "Everything here runs on QNX eight in QEMU, built with the QNX q c c toolchain. "
             "Five always-on processes, plus an on-demand CPU stress generator, talk through QNX native message passing. "
             "The sensor runs at priority sixty, the safety controller at fifty eight, and the pump driver, a resource manager at slash dev slash pump, at fifty six."),
    ("drugs", "This is the live dashboard, served from QNX. Before any medicine runs, the pump checks its drug library. "
              "We ask for sixty milliliters per hour of heparin. The hard limit is forty, so the pump driver itself refuses, "
              "whoever asks. Thirty is above the soft limit, so the nurse must confirm it first."),
    ("start", "Now a basic infusion at one hundred twenty milliliters per hour. "
              "The sensor sends a pressure and flow sample every millisecond, and the safety controller checks every one of them."),
    ("occlusion", "Now we block the line. Pressure climbs, and after three samples above three hundred millimeters of mercury, "
                  "the safety controller stops the pump, a few microseconds after the sample arrived."),
    ("freeflow", "A free flow failure, where the medicine runs far too fast, is caught the same way."),
    ("air", "And an air bubble at the line's detector stops the pump on the very first sample."),
    ("crash", "Now the hard case. We crash the safety controller itself, in the middle of an infusion. "
              "Its open file to the pump driver is a safety link. When it dies, the QNX kernel closes that file, "
              "and the driver stops the pump at once. Here, in microseconds, long before the supervisor even notices. "
              "Then the guardian restarts the controller."),
    ("freeze", "If the sensor freezes, the safety controller raises sensor lost after twenty milliseconds, "
               "and the guardian kills and restarts the frozen process."),
    ("stress", "Finally, full CPU stress. Busy threads load every core to one hundred percent. "
               "The safety chain runs at higher fixed priorities, so nothing changes. "
               "We block the line again, and the pump still stops within microseconds."),
    ("end", "InfuSafe. Dose limits enforced in the driver, microsecond safety trips, crash proof by design, and fully open source, "
            "with a step by step tutorial. Built for QNX eight."),
]

CAPTIONS = {
    "drugs": "Drug library: soft and hard limits enforced inside the pump driver, not the UI",
    "start": "1 kHz sensor → safety controller → pump driver, all via QNX message passing",
    "occlusion": "Line occlusion: pressure > 300 mmHg for 3 samples → pump stopped",
    "freeflow": "Free flow: flow far above the set rate → pump stopped",
    "air": "Air in line: bubble ≥ 50 µL at the detector → pump stopped",
    "crash": "Crash safetyd: kernel closes its fd → /dev/pump stops the pump (io_close_ocb)",
    "freeze": "Freeze sensord: 'sensor lost' after 20 ms; guardian kills + restarts it",
    "stress": "CPU stress: every core at 100% (priority 15) → safety chain (56–60) unaffected",
}


def probe_dur(path):
    out = subprocess.run(["ffprobe", "-v", "error", "-show_entries", "format=duration",
                          "-of", "default=nw=1:nk=1", path], capture_output=True, text=True, check=True)
    return float(out.stdout.strip())


def tts():
    dur = {}
    for key, text in SEGMENTS:
        mp3 = os.path.join(TMP, f"{key}.mp3")
        if os.path.exists(mp3):
            os.remove(mp3)
        subprocess.run([os.path.expanduser("~/vid/bin/edge-tts"), "--voice", VOICE, "--rate", "+4%",
                        "--text", text, "--write-media", mp3], check=True)
        dur[key] = probe_dur(mp3)
    return dur


CARD_CSS = """
body{margin:0;background:#0b0f14;color:#e6edf3;font-family:'DejaVu Sans',sans-serif;height:100vh;
display:flex;flex-direction:column;justify-content:center;align-items:center;text-align:center}
h1{font-size:64px;margin:0 0 12px} h2{font-size:28px;font-weight:400;color:#9fb0c0;margin:0 0 36px}
.tag{display:inline-block;margin:6px;padding:8px 16px;border:1px solid #2b3a4a;border-radius:8px;font-size:20px;color:#cfe3f5}
.acc{color:#4fd1a5}
table{border-collapse:collapse;font-size:22px;margin-top:10px}td{padding:8px 18px;border-bottom:1px solid #223}
td:first-child{text-align:left;color:#9fb0c0}td:last-child{text-align:right;color:#4fd1a5;font-weight:bold}
"""


def title_html():
    return f"""<html><head><style>{CARD_CSS}</style></head><body>
<h1>Infu<span class=acc>Safe</span></h1>
<h2>A fault-tolerant infusion-pump safety stack on QNX 8.0</h2>
<div><span class=tag>1 kHz hard real-time safety loop</span><span class=tag>kernel-closed safety link</span>
<span class=tag>crash &amp; hang recovery</span><span class=tag>live dashboard</span></div>
</body></html>"""


def term_html(text):
    return f"""<html><head><style>
body{{margin:0;background:#0b0f14;height:100vh;display:flex;align-items:center;justify-content:center}}
.win{{width:1160px;background:#11161d;border:1px solid #2b3a4a;border-radius:10px;overflow:hidden}}
.bar{{background:#1a222c;padding:8px 14px;color:#9fb0c0;font:15px 'DejaVu Sans Mono',monospace}}
pre{{margin:0;padding:18px 22px;color:#d6e2ee;font:17px/1.45 'DejaVu Sans Mono',monospace;white-space:pre-wrap}}
.p{{color:#4fd1a5}}
</style></head><body><div class=win><div class=bar>root@infusafe (QNX 8.0, QEMU x86_64) · host: qcc 12.2.0 gcc_ntox86_64</div>
<pre>{text}</pre></div></body></html>"""


def end_html(measured):
    trips = measured.get("trips") or []
    trip_str = f"{min(trips)} – {max(trips)} µs" if len(trips) >= 2 else (f"{trips[0]} µs" if trips else "—")
    stress_str = f"{measured['stress_trip']} µs" if measured.get("stress_trip") is not None else "—"
    crash_str = f"{measured['crash_us']} µs" if measured.get("crash_us") is not None else "—"
    restart_str = f"{measured['restart_ms']} ms" if measured.get("restart_ms") is not None else "—"
    return f"""<html><head><style>{CARD_CSS}</style></head><body>
<h1>Infu<span class=acc>Safe</span></h1>
<h2>Measured in this live run on QNX 8.0 (QEMU/KVM)</h2>
<table>
<tr><td>Fault detected → pump stopped (idle CPU)</td><td>{trip_str}</td></tr>
<tr><td>Occlusion trip with every CPU at 100%</td><td>{stress_str}</td></tr>
<tr><td>Safety controller crash → pump stopped</td><td>{crash_str}</td></tr>
<tr><td>Crashed safety controller restarted</td><td>{restart_str}</td></tr>
</table>
<h2 style="margin-top:36px;font-size:24px">github.com/sherifdd12/infusafe-qnx · MIT · tutorial included</h2>
</body></html>"""


CAPTION_JS = """(t)=>{let c=document.getElementById('cap');if(!c){c=document.createElement('div');c.id='cap';
c.style.cssText='position:fixed;left:0;right:0;top:0;padding:9px 24px;background:#0b0f14;'+
'color:#fff;font:600 21px DejaVu Sans,sans-serif;text-align:center;border-bottom:2px solid #4fd1a5;z-index:99';
document.body.appendChild(c);const h=document.querySelector('header');if(h)h.style.visibility='hidden';} c.textContent=t; c.style.display=t?'block':'none';}"""


def last_event(pattern):
    try:
        d = json.load(urllib.request.urlopen(f"{API}/api/state", timeout=3))
    except Exception:  # noqa: BLE001
        return None
    for e in d.get("events", []):
        m = re.search(pattern, e["text"])
        if m:
            return m
    return None


RESULTS = {
    "occlusion": (r"SAFETY TRIP: occlusion, pump stopped (\d+) us", "Occlusion detected → pump stopped {} µs after the sample"),
    "freeflow": (r"SAFETY TRIP: free-flow, pump stopped (\d+) us", "Free flow detected → pump stopped {} µs after the sample"),
    "air": (r"SAFETY TRIP: air-in-line, pump stopped (\d+) us", "Air bubble detected → pump stopped {} µs after the sample"),
    "crash": (r"Safety link stopped the pump (\d+) us", "safetyd crashed → kernel closed its link → pump stopped {} µs later"),
    "freeze": (r"sensord missed heartbeats for (\d+) ms", "Sensor lost → pump stopped; frozen sensord killed after {} ms and restarted"),
    "stress": (r"SAFETY TRIP: occlusion, pump stopped (\d+) us", "Every CPU at 100% → occlusion still stopped the pump in {} µs"),
}


def qnx_terminal_text():
    ssh = ["ssh", "-p", "2222", "-o", "StrictHostKeyChecking=no", "-o", "UserKnownHostsFile=/dev/null",
           "-o", "LogLevel=ERROR", "root@localhost"]
    def run(c):
        return subprocess.run(ssh + [c], capture_output=True, text=True).stdout.rstrip()
    uname = run("uname -a")
    pump = run("cat /dev/pump")
    pidin = run("pidin -f aNp | grep -E 'guardian|pumpd|safetyd|sensord|dashd' | sort -u")
    esc = html.escape
    return (f"<span class=p>$</span> make   <span style='color:#6b7c8f'># on the host</span>\n"
            f"qcc -Vgcc_ntox86_64 -Wall -Wextra -O2 -Iinclude src/safetyd.c common.o -o build/x86_64/safetyd\n\n"
            f"<span class=p>#</span> uname -a\n{esc(uname)}\n\n"
            f"<span class=p>#</span> cat /dev/pump\n{esc(pump)}\n\n"
            f"<span class=p>#</span> pidin -f aNp      <span style='color:#6b7c8f'># pid  name  priority (f = FIFO, r = round-robin)</span>\n{esc(pidin)}")


async def record_card(b, name, html_text, sec):
    cdir = os.path.join(TMP, f"clip_{name}")
    os.makedirs(cdir, exist_ok=True)
    for f in os.listdir(cdir):
        os.remove(os.path.join(cdir, f))
    ctx = await b.new_context(viewport={"width": 1280, "height": 720},
                              record_video_dir=cdir, record_video_size={"width": 1280, "height": 720})
    pg = await ctx.new_page()
    await pg.set_content(html_text)
    await pg.wait_for_timeout(int((sec + 0.4) * 1000))
    vpath = await pg.video.path()
    await ctx.close()
    out = os.path.join(TMP, f"seg_{name}.mp4")
    subprocess.run(["ffmpeg", "-nostdin", "-y", "-loglevel", "error", "-ss", "0.25", "-i", vpath, "-t", f"{sec:.2f}",
                    "-c:v", "libx264", "-preset", "medium", "-crf", "20", "-pix_fmt", "yuv420p", "-r", "30", "-an", out],
                   check=True)
    return out, probe_dur(out)


async def record(dur):
    from playwright.async_api import async_playwright
    clips = []
    marks = []
    offset = 0.0
    measured = {"trips": [], "stress_trip": None, "crash_us": None, "restart_ms": None}

    # Ensure clean target state before capturing terminal card and dashboard
    cmd("stop"); cmd("fault=none"); cmd("load=0"); cmd("reset")
    time.sleep(0.3)

    async with async_playwright() as p:
        b = await p.chromium.launch()

        # 1. title card
        c_title, d_title = await record_card(b, "title", title_html(), dur["title"] + 0.6)
        clips.append(c_title)
        marks.append(("title", offset))
        offset += d_title

        # 2. terminal card
        c_term, d_term = await record_card(b, "term", term_html(qnx_terminal_text()), dur["term"] + 0.6)
        clips.append(c_term)
        marks.append(("term", offset))
        offset += d_term

        # 3. live dashboard recording (single continuous clip)
        ddir = os.path.join(TMP, "clip_dash")
        os.makedirs(ddir, exist_ok=True)
        for f in os.listdir(ddir):
            os.remove(os.path.join(ddir, f))
        ctx = await b.new_context(viewport={"width": 1280, "height": 720},
                                  record_video_dir=ddir, record_video_size={"width": 1280, "height": 720})
        pg = await ctx.new_page()
        cmd("stop"); cmd("fault=none"); cmd("load=0"); cmd("reset")
        await pg.goto(f"{API}/")
        await pg.evaluate(f"document.body.style.zoom='{ZOOM}'")
        await pg.evaluate(CAPTION_JS, CAPTIONS["drugs"])
        await pg.wait_for_timeout(400)
        t0 = time.monotonic()
        dash_marks = []

        async def seg(key, extra=0.6):
            dash_marks.append((key, time.monotonic() - t0))
            return dur[key] + extra

        async def hold(sec):
            if sec > 0:
                await pg.wait_for_timeout(int(sec * 1000))

        async def scene(key, actions):
            await pg.evaluate(CAPTION_JS, CAPTIONS.get(key, ""))
            total = await seg(key)
            start = time.monotonic()
            for at, q in actions:
                wait = at - (time.monotonic() - start)
                if wait > 0:
                    await hold(wait)
                if q.startswith("@js:"):
                    await pg.evaluate(q[4:])
                elif q == "@result":
                    pat, tpl = RESULTS[key]
                    m = last_event(pat)
                    if m:
                        val = int(m.group(1))
                        if key in ("occlusion", "freeflow", "air"):
                            measured["trips"].append(val)
                        elif key == "stress":
                            measured["stress_trip"] = val
                        elif key == "crash":
                            measured["crash_us"] = val
                            mr = last_event(r"safetyd crashed.*restarted in (\d+) ms")
                            if mr:
                                measured["restart_ms"] = int(mr.group(1))
                        await pg.evaluate(CAPTION_JS, tpl.format(val))
                else:
                    cmd(q)
            rest = total - (time.monotonic() - start)
            if rest > 0:
                await hold(rest)

        UI = "(()=>{{drugIn.value='{d}';showLimits();rateIn.value='{r}';startInfusion({c});}})()"
        await scene("drugs", [(0.2, "@js:(()=>{drugIn.value='2';showLimits();})()"),
                              (3.6, "@js:" + UI.format(d=2, r=60, c=0)),
                              (9.0, "@js:" + UI.format(d=2, r=30, c=0)),
                              (13.0, "@js:" + UI.format(d=2, r=30, c=1))])
        await scene("start", [(0.0, "stop"), (0.3, "@js:" + UI.format(d=0, r=120, c=0))])
        await scene("occlusion", [(0.8, "fault=occlusion"), (3.0, "@result")])
        await scene("freeflow", [(0.0, "fault=none"), (0.1, "start=120"), (1.2, "fault=freeflow"), (2.6, "@result")])
        await scene("air", [(0.0, "fault=none"), (0.1, "start=120"), (0.8, "fault=air"), (2.0, "@result")])
        await scene("crash", [(0.0, "fault=none"), (0.1, "start=120"), (3.0, "crash=safety"), (4.0, "@result")])
        await scene("freeze", [(0.0, "start=120"), (1.5, "hang=sensor"), (2.6, "@result")])
        await scene("stress", [(0.0, "fault=none"), (0.1, "reset"), (0.2, "load=1"), (0.6, "start=120"),
                               (7.0, "fault=occlusion"), (8.5, "@result")])
        wall_dash = time.monotonic() - t0
        dash_raw = await pg.video.path()
        await ctx.close()

        # Trim the initial page-load frame lead so dash starts cleanly on the dashboard
        raw_dur = probe_dur(dash_raw)
        lead = max(0.0, raw_dur - wall_dash)
        c_dash = os.path.join(TMP, "seg_dash.mp4")
        subprocess.run(["ffmpeg", "-nostdin", "-y", "-loglevel", "error", "-ss", f"{lead:.2f}", "-i", dash_raw,
                        "-c:v", "libx264", "-preset", "medium", "-crf", "20", "-pix_fmt", "yuv420p", "-r", "30", "-an", c_dash],
                       check=True)
        d_dash = probe_dur(c_dash)
        scale = d_dash / wall_dash if wall_dash > 0 else 1.0
        for key, dt in dash_marks:
            marks.append((key, offset + dt * scale))
        clips.append(c_dash)
        offset += d_dash

        cmd("load=0"); cmd("fault=none"); cmd("stop")

        # 4. end card with live numbers from this exact run (separate clip -> zero audio/visual desync)
        c_end, d_end = await record_card(b, "end", end_html(measured), dur["end"] + 1.5)
        clips.append(c_end)
        marks.append(("end", offset))
        offset += d_end

        await b.close()

    lst = os.path.join(TMP, "clips.txt")
    with open(lst, "w", encoding="utf-8") as f:
        for c in clips:
            f.write(f"file '{c}'\n")
    video_only = os.path.join(TMP, "video_only.mp4")
    subprocess.run(["ffmpeg", "-nostdin", "-y", "-loglevel", "error", "-f", "concat", "-safe", "0",
                    "-i", lst, "-c", "copy", video_only], check=True)
    print("measured:", measured)
    return video_only, marks


def mux(video, marks):
    inputs, filters = [], []
    for i, (key, at) in enumerate(marks):
        inputs += ["-i", os.path.join(TMP, f"{key}.mp3")]
        ms = int(at * 1000) + 150
        filters.append(f"[{i+1}:a]adelay={ms}|{ms}[a{i}]")
    mix = "".join(f"[a{i}]" for i in range(len(marks)))
    fc = ";".join(filters) + f";{mix}amix=inputs={len(marks)}:normalize=0[aout]"
    out = os.path.join(OUT, "infusafe-demo.mp4")
    subprocess.run(["ffmpeg", "-y", "-loglevel", "error", "-i", video, *inputs, "-filter_complex", fc,
                    "-map", "0:v", "-map", "[aout]", "-c:v", "libx264", "-preset", "medium", "-crf", "20",
                    "-pix_fmt", "yuv420p", "-r", "30", "-c:a", "aac", "-b:a", "160k", "-shortest", out], check=True)
    return out


if __name__ == "__main__":
    d = tts()
    total = sum(d.values())
    print("narration seconds:", round(total, 1), {k: round(v, 1) for k, v in d.items()})
    v, m = asyncio.run(record(d))
    print("marks:", [(k, round(t, 1)) for k, t in m])
    print("video:", mux(v, m))
