"""Generate one ElevenLabs voice clip per scene, with character timings.

Reads the "Text to paste into ElevenLabs" blocks from docs/video-script.md and
writes public/voice/sceneN.mp3 plus public/voice/sceneN.json (alignment).
Usage: python tools/voice.py [scene numbers...]   (default: all missing)
"""
import base64, io, json, os, re, sys, urllib.request

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
# version 1: Daniel, docs/video-script.md -> public/voice
# version 2: Eric, docs/video-script-v2.md -> public/voice-v2   (set PF_V=v2)
V = os.environ.get('PF_V', '')
SCRIPT = os.path.join(ROOT, '..', 'docs', f"video-script{'-' + V if V else ''}.md")
OUT = os.path.join(ROOT, 'public', f"voice{'-' + V if V else ''}")
VOICE = {'': 'onwK4e9ZLuTAKqWW03F9', 'v2': 'cjVigY5qzO86Huf0OWal', 'v3': 'cjVigY5qzO86Huf0OWal'}[V]  # Daniel, Eric, Eric (premade)
SPEED = float(os.environ.get('PF_SPEED', '1.12'))

def blocks():
    t = io.open(SCRIPT, encoding='utf-8').read()
    t = t.split('## Text to paste into ElevenLabs', 1)[1]
    return {int(n): b.strip() for n, b in re.findall(r'\*\*Scene (\d)\*\*\s*```\s*(.*?)```', t, re.S)}

def tts(text):
    body = json.dumps({
        'text': text,
        'model_id': 'eleven_multilingual_v2',
        'voice_settings': {'stability': 0.5, 'similarity_boost': 0.75, 'style': 0.0,
                           'use_speaker_boost': True, 'speed': SPEED},
    }).encode()
    req = urllib.request.Request(
        f'https://api.elevenlabs.io/v1/text-to-speech/{VOICE}/with-timestamps?output_format=mp3_44100_128',
        data=body, method='POST',
        headers={'xi-api-key': os.environ['ELEVENLABS_API_KEY'], 'Content-Type': 'application/json'})
    with urllib.request.urlopen(req, timeout=300) as r:
        return json.load(r)

def main():
    os.makedirs(OUT, exist_ok=True)
    want = [int(a) for a in sys.argv[1:]] or None
    for n, text in sorted(blocks().items()):
        mp3 = os.path.join(OUT, f'scene{n}.mp3')
        if want is None and os.path.exists(mp3):
            continue
        if want is not None and n not in want:
            continue
        d = tts(text)
        open(mp3, 'wb').write(base64.b64decode(d['audio_base64']))
        json.dump({'text': text, 'alignment': d.get('alignment'), 'normalized': d.get('normalized_alignment')},
                  open(os.path.join(OUT, f'scene{n}.json'), 'w'))
        print('scene', n, len(text), 'chars')

if __name__ == '__main__':
    main()
