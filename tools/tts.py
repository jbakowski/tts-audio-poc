#!/usr/bin/env python3
"""Turn the texts in messages.toml into speech with ElevenLabs.

Writes clips/area_001.wav and so on, as 16 kHz mono, ready for tools/pack.py. Only texts that are new or
have changed are generated, so repeated runs cost nothing. Files you recorded or edited yourself are never
touched.

The API key is read from the environment variable ELEVENLABS_API_KEY.
"""
import argparse, hashlib, json, os, re, sys, time, urllib.error, urllib.parse, urllib.request, wave
from pathlib import Path
import messages

BASE = os.environ.get("ELEVENLABS_BASE_URL", "https://api.elevenlabs.io").rstrip("/")
RATE = 16000
MANIFEST = ".tts.json"                                  # which files are ours, and what they were made from


class ApiError(Exception):
    pass


def explain(code, body):
    """ElevenLabs answers {"detail": {"status", "message"}}, {"detail": "text"} or a list of field errors."""
    try:
        d = json.loads(body)["detail"]
        if isinstance(d, dict):
            text = d.get("message") or d.get("status") or str(d)
        elif isinstance(d, list):
            text = "; ".join(f"{'.'.join(map(str, e.get('loc', [])))}: {e.get('msg')}" for e in d)
        else:
            text = str(d)
    except (ValueError, KeyError, TypeError, AttributeError):
        text = body[:200].decode(errors="replace").strip() or "no details"
    hint = {401: " (check ELEVENLABS_API_KEY and its permissions)", 404: " (check voice_id in messages.toml)"}
    return f"HTTP {code}: {text}{hint.get(code, '')}"


def request(key, path, query=None, body=None):
    url = f"{BASE}{path}" + ("?" + urllib.parse.urlencode(query) if query else "")
    for attempt in range(5):
        req = urllib.request.Request(url, data=json.dumps(body).encode() if body is not None else None,
                                     headers={"xi-api-key": key, "Content-Type": "application/json"})
        try:
            with urllib.request.urlopen(req, timeout=60) as r:
                return r.headers.get_content_type(), r.read()
        except urllib.error.HTTPError as e:
            text = explain(e.code, e.read())
            if e.code not in (429, 500, 502, 503, 504) or attempt == 4:
                raise ApiError(text)
            try:
                wait = min(float(e.headers.get("Retry-After", "")), 60)
            except ValueError:
                wait = 2 ** attempt
        except (urllib.error.URLError, TimeoutError, ConnectionError) as e:
            text = f"cannot reach {BASE}: {getattr(e, 'reason', e)}"
            if attempt == 4:
                raise ApiError(text)
            wait = 2 ** attempt
        print(f"  {text}; trying again in {wait:g} s", flush=True)
        time.sleep(wait)


def list_voices(key):
    page, query = {"has_more": True}, {"page_size": 100}
    while page.get("has_more"):
        page = json.loads(request(key, "/v2/voices", query)[1])
        for v in page["voices"]:
            labels = v.get("labels") or {}
            print(f"{v['voice_id']:24} {v.get('name', ''):40.40} " +
                  ", ".join(str(labels[k]) for k in ("language", "gender", "accent", "descriptive") if labels.get(k)))
        query["next_page_token"] = page.get("next_page_token")


def spoken(text):
    """A full stop makes the voice end the phrase instead of leaving it hanging."""
    return text if text[-1] in ".!?…" else text + "."


def plan_requests(texts, cfg):
    """{(category, number): JSON body}. Each part is told what a listener hears before and after it."""
    first = {c: next((spoken(t) for (cat, _), t in texts.items() if cat == c), None) for c in messages.CATEGORIES}
    model = cfg["model_id"]
    context = cfg.get("context", True) and not model.startswith("eleven_v3")          # v3 does not support it
    out = {}
    for (category, number), text in texts.items():
        body = {"text": spoken(text), "model_id": model, "language_code": cfg["language"]}
        for name in ("seed", "voice_settings"):
            if name in cfg:
                body[name] = cfg[name]
        i = messages.CATEGORIES.index(category)
        if context and i > 0 and first[messages.CATEGORIES[i - 1]]:
            body["previous_text"] = first[messages.CATEGORIES[i - 1]]
        if context and i < 2 and first[messages.CATEGORIES[i + 1]]:
            body["next_text"] = first[messages.CATEGORIES[i + 1]]
        out[category, number] = body
    return out


def write_wav(path, pcm):
    tmp = path.with_name("." + path.name + ".tmp")
    with wave.open(str(tmp), "wb") as w:
        w.setnchannels(1); w.setsampwidth(2); w.setframerate(RATE)
        w.writeframes(pcm)
    tmp.replace(path)


def digest(data):
    return hashlib.sha256(data).hexdigest()


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--messages", type=Path, default=Path("messages.toml"))
    ap.add_argument("--clips", type=Path, default=Path("clips"))
    ap.add_argument("--voices", action="store_true", help="list the voices you can use, then stop")
    ap.add_argument("--dry-run", action="store_true", help="show what would be generated, without using credits")
    ap.add_argument("--force", action="store_true", help="generate everything again")
    a = ap.parse_args()

    key = os.environ.get("ELEVENLABS_API_KEY", "").strip()
    if not key and not a.dry_run:
        sys.exit("Set your ElevenLabs API key first, without it ending up in the shell history:\n"
                 "  read -rs ELEVENLABS_API_KEY && export ELEVENLABS_API_KEY")
    try:
        if a.voices:
            return list_voices(key)
        texts, cfg = messages.load(a.messages)
    except (messages.MessagesError, ApiError) as e:
        sys.exit(str(e))
    cfg.setdefault("model_id", "eleven_v4")
    if not re.fullmatch("[a-z]{2,3}", str(cfg.get("language", ""))):
        sys.exit(f'Set the language of the texts in {a.messages}, under [elevenlabs]: language = "en", "pl" and so on')
    if "multilingual_v2" in cfg["model_id"]:
        sys.exit(f"{cfg['model_id']} cannot be told which language to use. Set model_id to eleven_v4 in {a.messages}")
    voice = str(cfg.get("voice_id", "")).strip()
    if not voice and not a.dry_run:
        sys.exit(f"Choose a voice: run 'make voices' and put its ID in {a.messages} as voice_id")

    if not a.dry_run:
        a.clips.mkdir(exist_ok=True)
    manifest_path = a.clips / MANIFEST
    try:
        manifest = json.loads(manifest_path.read_text())
    except FileNotFoundError:
        manifest = {}

    def save():
        text = json.dumps(manifest, indent=1, sort_keys=True) + "\n"
        if not manifest_path.exists() or manifest_path.read_text() != text:
            manifest_path.write_text(text)

    def ours(name):
        """Generated by this script and not changed since."""
        f = a.clips / name
        return name in manifest and f.exists() and digest(f.read_bytes()) == manifest[name]["file"]

    own = {}
    for f in sorted(a.clips.iterdir()) if a.clips.is_dir() else []:
        parsed = messages.parse_name(f.name)
        if parsed and not ours(f.name):
            own[parsed[:2]] = f.name

    todo, unchanged = [], 0
    for k, body in plan_requests(texts, cfg).items():
        name = f"{k[0]}_{k[1]:03}.wav"
        # The neighbours' wording only sets the tone, so changing it is no reason to generate this one again.
        key_fields = {f: v for f, v in body.items() if f not in ("previous_text", "next_text")}
        made_from = digest(json.dumps([voice, "previous_text" in body or "next_text" in body, key_fields],
                                      sort_keys=True).encode())
        if k in own:
            print(f"{k[0]} {k[1]}: keeping your own {own[k]}")
            if ours(name) and not a.dry_run:
                (a.clips / name).unlink()               # two clips with one number would be rejected
                del manifest[name]
        elif ours(name) and manifest[name]["request"] == made_from and not a.force:
            unchanged += 1
        else:
            todo.append((k, name, body, made_from))

    total = sum(len(body["text"]) for _, _, body, _ in todo)
    print(f"{len(todo)} to generate ({total} characters), {unchanged} unchanged; {cfg['model_id']}, language {cfg['language']}")
    if a.dry_run:
        for (category, number), _, body, _ in todo:
            print(f"  {category} {number}: {body['text']}")
        return

    failed = 0
    for (category, number), name, body, made_from in todo:
        try:
            kind, pcm = request(key, f"/v1/text-to-speech/{urllib.parse.quote(voice, safe='')}",
                                {"output_format": f"pcm_{RATE}"}, body)
            if kind.startswith("text/") or kind == "application/json" or len(pcm) < RATE // 5 or len(pcm) % 2:
                raise ApiError(f"unexpected answer, {len(pcm)} bytes of {kind}")
        except ApiError as e:
            print(f"{category} {number}: FAILED, {e}", flush=True)
            failed += 1
            if str(e).startswith(("HTTP 401", "HTTP 402", "HTTP 404", "cannot reach")):
                break                                   # the rest would fail the same way
            continue
        write_wav(a.clips / name, pcm)
        manifest[name] = {"file": digest((a.clips / name).read_bytes()), "request": made_from}
        save()                                          # after every clip: never pay twice
        print(f"{category} {number}: {len(pcm) / 2 / RATE:.1f} s  {body['text']}", flush=True)

    wanted = {f"{c}_{n:03}.wav" for c, n in texts}
    for name in [n for n in manifest if n not in wanted]:
        if ours(name):
            (a.clips / name).unlink()
            print(f"{name}: removed, no longer in {a.messages}")
        del manifest[name]
    save()
    if failed:
        sys.exit("Not everything was generated. Run it again to continue where it stopped.")


if __name__ == "__main__":
    main()
