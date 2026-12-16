#!/usr/bin/env python3
"""From text to a phone call, with a local stand-in for the ElevenLabs API (no key, no network, no credits)."""
import array, hashlib, http.server, json, math, os, subprocess, sys, threading, wave
from urllib.parse import parse_qs, urlparse
import test_device as td
from test_device import ROOT, T, Device, Phone, check

KEY, VOICE = "test-key", "voice/1"
W = T / "tts"                                               # a working folder of its own
W.mkdir()
requests, answers = [], []                                  # answers: (status, headers, body) to give first


def speech(text):
    """A tone per text, 60 ms per character."""
    hz = 200 + int(hashlib.sha256(text.encode()).hexdigest(), 16) % 800
    return array.array("h", (int(6000 * math.sin(2 * math.pi * hz * i / 16000)) for i in range(960 * len(text)))).tobytes()


class Fake(http.server.BaseHTTPRequestHandler):
    def log_message(self, *a):
        pass

    def answer(self, code, kind, body, headers={}):
        self.send_response(code)
        for k, v in {"Content-Type": kind, "Content-Length": len(body), **headers}.items():
            self.send_header(k, str(v))
        self.end_headers()
        self.wfile.write(body)

    def refused(self):
        if self.headers["xi-api-key"] != KEY:
            self.answer(401, "application/json", b'{"detail": {"status": "invalid_api_key", "message": "Invalid API key"}}')
            return True

    def do_GET(self):
        u, q = urlparse(self.path), parse_qs(urlparse(self.path).query)
        if self.refused():
            return
        if u.path != "/v2/voices":
            return self.answer(404, "text/plain", b"")
        second = q.get("next_page_token") == ["p2"]
        v = {"voice_id": "id-2" if second else "id-1", "name": "Ola" if second else "Jan", "labels": {"language": "pl"}}
        self.answer(200, "application/json", json.dumps({"voices": [v], "has_more": not second,
                                                         "next_page_token": None if second else "p2"}).encode())

    def do_POST(self):
        body = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
        if self.refused():
            return
        if answers:
            code, headers, text = answers.pop(0)
            return self.answer(code, "application/json", text, headers)
        if urlparse(self.path).path != "/v1/text-to-speech/voice%2F1":
            return self.answer(404, "application/json", b'{"detail": {"status": "voice_not_found", "message": "No such voice"}}')
        check(parse_qs(urlparse(self.path).query) == {"output_format": ["pcm_16000"]}, "query", self.path)
        requests.append(body)
        self.answer(200, "audio/pcm", speech(body["text"]))


server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Fake)
threading.Thread(target=server.serve_forever, daemon=True).start()


def config(areas, voice=VOICE, model="eleven_v4", alarm="Burglary", language='language = "pl"'):
    rows = "".join(f'{n} = "{t}"\n' for n, t in areas.items())
    (W / "messages.toml").write_text(f'[elevenlabs]\nvoice_id = "{voice}"\nmodel_id = "{model}"\n{language}\nseed = 7\n'
                                     f'[elevenlabs.voice_settings]\nstability = 0.7\n[area]\n{rows}'
                                     f'[zone]\n1 = "Wejście główne"\n[alarm]\n1 = "{alarm}"\n2 = "Fire alarm!"\n')


def tts(*args, ok=True, key=KEY):
    """Runs the script. Returns its output and the texts it paid for."""
    requests.clear()
    env = {**os.environ, "ELEVENLABS_API_KEY": key, "no_proxy": "127.0.0.1",
           "ELEVENLABS_BASE_URL": f"http://127.0.0.1:{server.server_port}"}
    r = subprocess.run([sys.executable, str(ROOT / "tools/tts.py"), *args], cwd=W, env=env, capture_output=True, text=True)
    out = r.stdout + r.stderr
    check((r.returncode == 0) == ok and "Traceback" not in out, f"tts.py {args} returned {r.returncode}", out)
    check(KEY not in out, "the key is printed", out)
    return out, [b["text"] for b in requests]


def pack():
    r = subprocess.run([sys.executable, str(ROOT / "tools/pack.py"), "clips", "library"], cwd=W, capture_output=True, text=True)
    check(r.returncode == 0, "pack.py", r.stdout + r.stderr)
    td.PCM.clear()
    for f in (W / "library/audio").glob("*/*.ima"):
        td.PCM[f.parent.name, int(f.stem)] = td.decode(f.read_bytes()[64:])


def ok(what):
    print("ok", what, flush=True)


clips = W / "clips"
config({1: "Building complex number four", 2: "North warehouse"})
out, paid = tts("--voices")
check("id-1" in out and "Jan" in out and "id-2" in out, "both pages of voices", out)
out, paid = tts("--dry-run")
check("5 to generate" in out and not paid and not clips.exists(), "dry run", out)
out, paid = tts("--dry-run", key="")
out, paid = tts(ok=False, key="")
check("read -rs ELEVENLABS_API_KEY" in out, "no key", out)
out, paid = tts(ok=False, key="wrong")
check("Invalid API key" in out and out.count("FAILED") == 1, "stops at a wrong key", out)
ok("voices, dry run, missing and wrong key")

out, paid = tts()
check(paid == ["Building complex number four.", "North warehouse.", "Wejście główne.", "Burglary.", "Fire alarm!"], "texts", out)
check(requests[2] == {"text": "Wejście główne.", "model_id": "eleven_v4", "language_code": "pl", "seed": 7, "voice_settings": {"stability": 0.7},
                      "previous_text": "Building complex number four.", "next_text": "Burglary."}, "request", requests[2])
check("previous_text" not in requests[0] and "next_text" not in requests[4], "nothing before an area or after an alarm")
with wave.open(str(clips / "zone_001.wav")) as w:
    check(w.getparams()[:3] == (1, 2, 16000) and w.readframes(10 ** 6) == speech("Wejście główne."), "WAV contents")
ok("every text becomes a clip")

out, paid = tts()
check(not paid and "5 unchanged" in out, "second run", out)
config({1: "Building complex number five", 2: "North warehouse"})
out, paid = tts()
check(paid == ["Building complex number five."], "only the changed text", paid)
config({1: "Building complex number five"})
out, paid = tts()
check(not paid and not (clips / "area_002.wav").exists(), "a text taken out", out)
ok("only changes are paid for")

(clips / "alarm_002_me.wav").write_bytes((clips / "zone_001.wav").read_bytes())            # own recording of alarm 2
(clips / "zone_001.wav").write_bytes((clips / "alarm_001.wav").read_bytes())               # edited by hand
(clips / "area_009_other.wav").write_bytes((clips / "alarm_001.wav").read_bytes())         # not in messages.toml
before = {f: f.read_bytes() for f in (clips / "alarm_002_me.wav", clips / "zone_001.wav", clips / "area_009_other.wav")}
out, paid = tts("--force")
check(paid == ["Building complex number five.", "Burglary."] and out.count("keeping your own") == 2, "own recordings", out)
check(all(f.read_bytes() == data for f, data in before.items()), "own recordings are untouched")
check(not (clips / "alarm_002.wav").exists(), "one file per clip")
pack()
for f in before:
    f.unlink()
out, paid = tts()
check(sorted(paid) == ["Fire alarm!", "Wejście główne."], "generated again once they are gone", paid)
ok("own recordings are kept")

config({1: "North gate"})
answers[:] = [(429, {"Retry-After": 0}, b'{"detail": {"status": "too_many", "message": "Slow down"}}'), (503, {"Retry-After": 0}, b"oops")]
out, paid = tts()
check(paid == ["North gate."] and "Slow down" in out, "retries", out)
config({1: "South gate"}, alarm="Glass break")
answers[:] = [(422, {}, b'{"detail": [{"loc": ["body", "seed"], "msg": "bad seed"}]}')]
out, paid = tts(ok=False)
check(paid == ["Glass break."] and "body.seed: bad seed" in out, "one failure does not stop the others", out)
answers[:] = [(200, {}, b'{"surprise": 1}')]
out, paid = tts(ok=False)
check("unexpected answer" in out, "not audio", out)
out, paid = tts()
check(paid == ["South gate."], "continues where it stopped", paid)
config({1: "South gate"}, voice="nobody")
out, paid = tts(ok=False)
check("No such voice" in out and "check voice_id" in out and out.count("FAILED") == 1, "wrong voice", out)
config({1: "South gate"}, model="eleven_v3")
out, paid = tts()
check(len(paid) == 4 and not any("next_text" in b or "previous_text" in b for b in requests), "no context for v3")
for language in ("", 'language = "Polish"'):
    config({1: "South gate"}, language=language)
    out, paid = tts(ok=False)
    check("Set the language" in out and not paid, "no valid language", out)
config({1: "South gate"}, model="eleven_multilingual_v2")
out, paid = tts(ok=False)
check("Set model_id to eleven_v4" in out and not paid, "a model without language selection", out)
ok("errors")

config({1: "South gate"}, language='language = "de"')
out, paid = tts()
check(len(paid) == 4 and all(b["language_code"] == "de" for b in requests), "another language: everything again", requests)
ok("the language is set explicitly")

config({1: "Building complex number four", 2: "North warehouse"})
tts()
pack()
ph = Phone("tts", "--auto-answer", 0.1)
d = Device(ph, W / "library.lfs")
d.wait(r"^\[module\] ready")
d.cmd("set repeats 1")
d.cmd("call 2 1 2")
d.wait(r'^\+CALL: "North warehouse\. Wejście główne\. Fire alarm!"')
d.wait(r"^\+CALL: ended, finished", 60)
td.heard_exactly(ph, (2, 1, 2))
ok("text to phone call")

config({1: "Building complex number four", 2: "North warehouse"}, alarm="Glass break detector")
out, paid = tts()
check(paid == ["Glass break detector."], "one new text", paid)
pack()
d.cmd(f"sim sync {W / 'library'}")
d.wait(r'^\+UPLOAD: alarm 1 stored, "Glass break detector"')
d.wait(r"^\+UPLOAD: .*1 sent, 4 unchanged")
d.call((1, 1, 1))
td.heard_exactly(ph, (1, 1, 1))
d.stop()
ph.stop()
ok("a changed text reaches the running device")
print("all text-to-speech tests passed")
