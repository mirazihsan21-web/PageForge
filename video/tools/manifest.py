"""Write src/manifest.json: clip lengths and timed captions for each scene."""
import json, os, re, subprocess

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
PUB = os.path.join(ROOT, 'public')
V = '-' + os.environ['PF_V'] if os.environ.get('PF_V') else ''  # '' = version 1, '-v2' = version 2

# scene -> clips that play one after another over that scene's voice clip
SCENES = [
    (1, 'Never loses a key', ['scene1']),
    (2, 'How it works: real page faults', ['scene2']),
    (3, 'Threads and synchronisation', ['scene3']),
    (4, 'Classic OS results on real faults', ['scene4']),
    (5, 'Optimization', ['scene5a', 'scene5b']),
    (6, 'Speed against Redis', ['scene6']),
    (7, 'Proof', []),
]
TITLES_V2 = {1: 'A cache that never loses a key', 2: 'Mechanism: real page faults', 3: 'Concurrency and synchronisation',
             4: 'Classical results on real faults', 6: 'Performance against Redis', 7: 'Verification'}
# spoken spelling -> written spelling, for captions
WRITE = [('Virtual Alloc', 'VirtualAlloc'), ('Virtual Protect', 'VirtualProtect'), ('Virtual Free', 'VirtualFree'),
         ('L Z 4', 'LZ4'), ('K swap D', 'kswapd'), ('Bell-ah-dee', 'Belady'), ('fife-oh', 'FIFO'),
         ('P F cache', 'pfcache'), ('I O completion', 'I/O completion')]


def duration(path):
    return float(subprocess.check_output(['ffprobe', '-v', 'error', '-show_entries', 'format=duration',
                                          '-of', 'csv=p=0', path]).decode().strip())


def captions(n):
    d = json.load(open(os.path.join(PUB, f'voice{V}', f'scene{n}.json')))
    a = d['alignment']
    chars, st, en = a['characters'], a['character_start_times_seconds'], a['character_end_times_seconds']
    text = ''.join(chars)
    # blank out break tags, keep indexes aligned
    text = re.sub(r'<break[^>]*/>', lambda m: ' ' * len(m.group(0)), text)
    words = [(m.group(0), st[m.start()], en[m.end() - 1]) for m in re.finditer(r'\S+', text)]
    out, cur = [], []
    for i, w in enumerate(words):
        cur.append(w)
        n_words = len(cur)
        ends = w[0][-1] in '.:;?!'
        comma = w[0][-1] == ','
        gap = i + 1 < len(words) and words[i + 1][1] - w[2] > 0.35
        if ends or (comma and n_words >= 5) or n_words >= 11 or gap or i + 1 == len(words):
            s = ' '.join(x[0] for x in cur)
            for a_, b_ in WRITE:
                s = s.replace(a_, b_)
            out.append({'text': s, 'start': round(cur[0][1], 3), 'end': round(cur[-1][2], 3)})
            cur = []
    return out


def main():
    scenes = []
    for n, title, clips in SCENES:
        voice = duration(os.path.join(PUB, f'voice{V}', f'scene{n}.mp3'))
        cl = [{'file': f'clips{V}/{c}.mp4', 'seconds': round(duration(os.path.join(PUB, f'clips{V}', f'{c}.mp4')), 3)} for c in clips]
        al = json.load(open(os.path.join(PUB, f'voice{V}', f'scene{n}.json')))['alignment']
        scenes.append({'n': n, 'title': (TITLES_V2.get(n, title) if V else title), 'voice': f'voice{V}/scene{n}.mp3', 'voiceSeconds': round(voice, 3),
                       'clips': cl, 'captions': captions(n),
                       'spoken': ''.join(al['characters']),
                       'starts': [round(x, 3) for x in al['character_start_times_seconds']]})
    json.dump({'scenes': scenes}, open(os.path.join(ROOT, 'src', f'manifest{V}.json'), 'w'), indent=1)
    for s in scenes:
        print(s['n'], s['voiceSeconds'], [c['seconds'] for c in s['clips']], len(s['captions']), 'captions')


if __name__ == '__main__':
    main()
