import React from 'react';
import { AbsoluteFill, Audio, OffthreadVideo, Sequence, interpolate, staticFile, useCurrentFrame, Easing } from 'remotion';
import manifestV1 from './manifest.json';
import manifestV2 from './manifest-v2.json';
import manifestV3 from './manifest-v3.json';
import { cameraTransform, Diagram, diagramWeight, phraseAt } from './Extras';

export const FPS = 30;
const TITLE = 3 * FPS;   // title card
const END = 4 * FPS;     // end card
const GAP = 4;           // frames between scenes
const PROOF_TAIL = Math.round(2.5 * FPS);
// how long the picture stays after the voice ends, per scene (seconds)
const HOLD: Record<number, number> = { 3: 2.2 };
const REPO = 'github.com/mirazihsan21-web/PageForge';

// Windows 11 look, same tokens as the dashboard
const C = {
  window: '#F3F3F3', panel: '#FFFFFF', line: '#E5E5E5', ink: '#1B1B1B', mute: '#616161',
  accent: '#0F6CBD', good: '#107C10', purple: '#8764B8', grey: '#C8C6C4', red: '#C50F1F',
};
const FONT = '"Segoe UI Variable Display", "Segoe UI Variable Text", "Segoe UI", sans-serif';
const TEXT = '"Segoe UI Variable Text", "Segoe UI", sans-serif';

type Caption = { text: string; start: number; end: number; words: { w: string; t: number }[] };
type Scene = { n: number; title: string; voice: string; voiceSeconds: number; clips: { file: string; seconds: number }[]; captions: Caption[]; spoken: string; starts: number[] };
export type Version = 'v1' | 'v2' | 'v3';
const SCENES: Record<Version, Scene[]> = { v1: manifestV1.scenes as Scene[], v2: manifestV2.scenes as Scene[], v3: manifestV3.scenes as Scene[] };

const sceneFrames = (s: Scene) => {
  const clips = s.clips.reduce((a, c) => a + Math.round(c.seconds * FPS), 0);
  const want = Math.round((s.voiceSeconds + (HOLD[s.n] ?? 0.8)) * FPS);
  return (clips ? Math.min(clips, want) : Math.round(s.voiceSeconds * FPS) + PROOF_TAIL) + GAP;
};
export const totalFrames = (v: Version) => TITLE + SCENES[v].reduce((a, s) => a + sceneFrames(s), 0) + END;

const ease = (f: number, from: number, to: number) =>
  interpolate(f, [from, to], [0, 1], { extrapolateLeft: 'clamp', extrapolateRight: 'clamp', easing: Easing.out(Easing.cubic) });
const captionAt = (s: Scene, phrase: string) => s.captions.find((c) => c.text.includes(phrase))?.start ?? 0;

// ------------------------------------------------------------------ pieces
const Logo: React.FC<{ size: number }> = ({ size }) => {
  const q = size / 2 - 2;
  const sq = (bg: string) => <div style={{ width: q, height: q, background: bg, borderRadius: 2 }} />;
  return (
    <div style={{ display: 'grid', gridTemplateColumns: `${q}px ${q}px`, gap: 4, width: size }}>
      {sq(C.accent)}{sq(C.purple)}{sq(C.accent)}{sq(C.grey)}
    </div>
  );
};

const Captions: React.FC<{ s: Scene }> = ({ s }) => {
  const t = useCurrentFrame() / FPS;
  // a line appears as its first word is spoken; each word turns white when it is said
  const c = s.captions.find((x, i) => t >= x.start - 0.08 && t < (s.captions[i + 1]?.start ?? x.end + 0.6) - 0.08);
  if (!c) return null;
  return (
    <div style={{ position: 'absolute', left: 0, right: 0, bottom: 150, display: 'flex', justifyContent: 'center' }}>
      <div style={{ background: 'rgba(27,27,27,.86)', fontFamily: TEXT, fontSize: 36, lineHeight: 1.3,
        padding: '10px 24px', borderRadius: 8, maxWidth: 1500, textAlign: 'center' }}>
        {c.words.map((w, i) => (
          <span key={i} style={{ color: t >= w.t - 0.04 ? '#FFFFFF' : 'rgba(255,255,255,.42)' }}>{w.w}{i + 1 < c.words.length ? ' ' : ''}</span>
        ))}
      </div>
    </div>
  );
};

const Chapter: React.FC<{ s: Scene; total: number }> = ({ s, total }) => {
  const f = useCurrentFrame();
  const o = ease(f, 6, 20) * (1 - ease(f, 4.2 * FPS, 4.8 * FPS));
  if (o <= 0) return null;
  return (
    <div style={{ position: 'absolute', right: 40, top: 32, opacity: o, transform: `translateY(${(1 - o) * -8}px)`,
      background: C.panel, border: `1px solid ${C.line}`, borderRadius: 8, boxShadow: '0 8px 24px rgba(0,0,0,.14)',
      padding: '14px 22px', display: 'flex', alignItems: 'center', gap: 16, fontFamily: FONT }}>
      <span style={{ fontSize: 22, color: C.mute }}>{s.n} of {total}</span>
      <span style={{ width: 3, height: 26, background: C.accent, borderRadius: 2 }} />
      <span style={{ fontSize: 28, fontWeight: 600, color: C.ink }}>{s.title}</span>
    </div>
  );
};

const Card: React.FC<{ children: React.ReactNode; width?: number }> = ({ children, width = 1500 }) => (
  <div style={{ width, background: C.panel, border: `1px solid ${C.line}`, borderRadius: 8, boxShadow: '0 8px 24px rgba(0,0,0,.14)', padding: '48px 56px' }}>{children}</div>
);

// ------------------------------------------------------------------ title and end cards
const TitleCard: React.FC = () => {
  const f = useCurrentFrame();
  const a = ease(f, 8, 30), b = ease(f, 22, 44), out = 1 - ease(f, TITLE - 12, TITLE);
  return (
    <AbsoluteFill style={{ background: C.window, alignItems: 'center', justifyContent: 'center', opacity: out }}>
      <div style={{ width: 1400 }}>
        <div style={{ display: 'flex', alignItems: 'center', gap: 28, opacity: a, transform: `translateY(${(1 - a) * 16}px)` }}>
          <Logo size={92} />
          <div style={{ fontFamily: FONT, fontSize: 112, fontWeight: 600, color: C.ink, letterSpacing: -1 }}>PageForge</div>
        </div>
        <div style={{ opacity: b, transform: `translateY(${(1 - b) * 12}px)`, marginTop: 28 }}>
          <div style={{ fontFamily: FONT, fontSize: 44, color: C.ink, maxWidth: 1300, lineHeight: 1.25 }}>
            A memory manager driven by real page faults, and a Redis-compatible cache that compresses instead of forgetting.
          </div>
          <div style={{ fontFamily: TEXT, fontSize: 28, color: C.mute, marginTop: 30 }}>CSE323 Operating Systems project, Windows 11, C++17</div>
        </div>
      </div>
    </AbsoluteFill>
  );
};

// The closing card: shown when the voice says the last sentence, and kept as the end card.
const taglineOf = (s: Scene) =>
  s.spoken.includes('rebuilt and proven')
    ? "An operating system's memory manager, rebuilt and proven."
    : "An operating system's memory manager, reimplemented and measured.";

const Closing: React.FC<{ tagline: string; link: number }> = ({ tagline, link }) => (
  <AbsoluteFill style={{ alignItems: 'center', justifyContent: 'center' }}>
    <div style={{ display: 'flex', flexDirection: 'column', alignItems: 'center', gap: 24, marginTop: -60 }}>
      <Logo size={72} />
      <div style={{ fontFamily: FONT, fontSize: 92, fontWeight: 600, color: C.ink, letterSpacing: -1 }}>PageForge</div>
      <div style={{ fontFamily: FONT, fontSize: 38, color: C.ink }}>{tagline}</div>
      <div style={{ opacity: link, transform: `translateY(${(1 - link) * 10}px)`, marginTop: 18, display: 'flex', flexDirection: 'column', alignItems: 'center', gap: 8 }}>
        <div style={{ fontFamily: FONT, fontSize: 44, fontWeight: 600, color: C.accent }}>{REPO}</div>
        <div style={{ fontFamily: TEXT, fontSize: 28, color: C.mute }}>Code, measurements and documentation</div>
      </div>
    </div>
  </AbsoluteFill>
);

const EndCard: React.FC<{ tagline: string }> = ({ tagline }) => (
  <AbsoluteFill style={{ background: C.window }}><Closing tagline={tagline} link={1} /></AbsoluteFill>
);

// ------------------------------------------------------------------ scene 6: against Redis
const Bars: React.FC<{ title: string; note: string; rows: { label: string; value: number; text: string; color: string }[]; grow: number }> = ({ title, note, rows, grow }) => {
  const max = Math.max(...rows.map((r) => r.value));
  return (
    <div style={{ flex: 1 }}>
      <div style={{ fontFamily: FONT, fontSize: 34, fontWeight: 600, color: C.ink }}>{title}</div>
      <div style={{ fontFamily: TEXT, fontSize: 24, color: C.mute, marginTop: 6, marginBottom: 26 }}>{note}</div>
      {rows.map((r) => (
        <div key={r.label} style={{ marginBottom: 22 }}>
          <div style={{ fontFamily: TEXT, fontSize: 26, color: C.ink, marginBottom: 8 }}>{r.label}</div>
          <div style={{ display: 'flex', alignItems: 'center', gap: 16 }}>
            <div style={{ height: 40, width: `${(r.value / max) * 78 * grow}%`, background: r.color, borderRadius: 4 }} />
            <div style={{ fontFamily: FONT, fontSize: 34, fontWeight: 600, color: C.ink, opacity: grow }}>{r.text}</div>
          </div>
        </div>
      ))}
    </div>
  );
};

const RedisOverlay: React.FC<{ s: Scene }> = ({ s }) => {
  const f = useCurrentFrame();
  const t0 = phraseAt(s, ['With the same', 'Under the same']) * FPS - 10;
  const tSpeed = phraseAt(s, ['and served', 'and sustained']) * FPS - 6;
  const tLimit = phraseAt(s, ['On data that does not compress', 'For incompressible data']) * FPS - 6;
  const o = ease(f, t0, t0 + 14);
  if (o <= 0) return null;
  return (
    <AbsoluteFill style={{ background: `rgba(243,243,243,${0.94 * o})`, alignItems: 'center', justifyContent: 'center' }}>
      <div style={{ opacity: o, transform: `translateY(${(1 - o) * 20}px)` }}>
        <Card width={1640}>
          <div style={{ fontFamily: FONT, fontSize: 46, fontWeight: 600, color: C.ink }}>pfcache against Redis 8.12.2</div>
          <div style={{ fontFamily: TEXT, fontSize: 24, color: C.mute, marginTop: 8 }}>
            Same Windows laptop. 100,000 keys of 1 KB JSON-like text. Redis is the community Windows build.
          </div>
          <div style={{ display: 'flex', gap: 80, marginTop: 44 }}>
            <Bars title="Keys kept in a 40 MB limit" note="--maxmemory 40mb (Redis: allkeys-lru)" grow={ease(f, t0 + 6, t0 + 30)} rows={[
              { label: 'pfcache', value: 95900, text: '95,900', color: C.accent },
              { label: 'Redis', value: 37200, text: '37,200', color: C.grey },
            ]} />
            <Bars title="Requests per second" note="Plenty of RAM, 50 clients" grow={ease(f, tSpeed, tSpeed + 24)} rows={[
              { label: 'pfcache', value: 120000, text: '120,000', color: C.accent },
              { label: 'Redis', value: 38300, text: '38,300', color: C.grey },
            ]} />
          </div>
          <div style={{ fontFamily: TEXT, fontSize: 26, color: C.ink, marginTop: 18, opacity: ease(f, tLimit, tLimit + 14),
            borderLeft: `4px solid ${C.purple}`, paddingLeft: 18 }}>
            On random bytes, which do not compress, Redis keeps more: 37,400 keys against 31,600.
          </div>
        </Card>
      </div>
    </AbsoluteFill>
  );
};

// ------------------------------------------------------------------ scene 7: proof
const Proof: React.FC<{ s: Scene }> = ({ s }) => {
  const f = useCurrentFrame();
  const items = [
    { at: ['Five test suites', 'Correctness is verified'], big: '5 test suites', small: '40 C++ test cases with about 96,000 checks, plus end-to-end tests over TCP for every command' },
    { at: ['A one-hour soak', 'a one-hour soak'], big: '33.4 million replies, 0 wrong', small: 'One hour of mixed traffic with real memory squeezes; no keys dropped, no leaked handles' },
    { at: ['and testing caught', 'Testing also exposed'], big: 'A real deadlock, fixed', small: 'Client and server waited on each other (circular wait). Each connection now receives and sends at the same time, and a test guards it' },
  ];
  // "PageForge: ..." -> the proof card gives way to the closing card; the link appears with "The code is on GitHub"
  const k = ease(f, phraseAt(s, 'PageForge:') * FPS - 8, phraseAt(s, 'PageForge:') * FPS + 8);
  const link = ease(f, phraseAt(s, ['The code is on GitHub', 'The code is available']) * FPS - 4, phraseAt(s, ['The code is on GitHub', 'The code is available']) * FPS + 12);
  return (
    <AbsoluteFill style={{ background: C.window }}>
    <AbsoluteFill style={{ opacity: k }}><Closing tagline={taglineOf(s)} link={link} /></AbsoluteFill>
    <AbsoluteFill style={{ alignItems: 'center', justifyContent: 'flex-start', paddingTop: 60, opacity: 1 - k }}>
      <Card width={1500}>
        <div style={{ fontFamily: FONT, fontSize: 52, fontWeight: 600, color: C.ink, marginBottom: 28 }}>How we know it works</div>
        {items.map((it) => {
          const st = phraseAt(s, it.at) * FPS - 6;
          const a = ease(f, st, st + 14);
          return (
            <div key={it.big} style={{ display: 'flex', gap: 24, alignItems: 'flex-start', padding: '20px 0', borderTop: `1px solid ${C.line}`,
              opacity: 0.18 + 0.82 * a, transform: `translateX(${(1 - a) * 12}px)` }}>
              <div style={{ width: 30, height: 30, borderRadius: 15, background: a > 0.5 ? C.good : C.grey, marginTop: 8, flexShrink: 0,
                display: 'flex', alignItems: 'center', justifyContent: 'center', color: '#fff', fontSize: 20, fontFamily: TEXT }}>✓</div>
              <div>
                <div style={{ fontFamily: FONT, fontSize: 38, fontWeight: 600, color: C.ink }}>{it.big}</div>
                <div style={{ fontFamily: TEXT, fontSize: 26, color: C.mute, marginTop: 4, maxWidth: 1250 }}>{it.small}</div>
              </div>
            </div>
          );
        })}
      </Card>
    </AbsoluteFill>
    </AbsoluteFill>
  );
};

// ------------------------------------------------------------------ version 3, scene 7: operations
const MONO = '"Cascadia Mono", Consolas, monospace';
const OpsOverlay: React.FC<{ s: Scene }> = ({ s }) => {
  const f = useCurrentFrame();
  const at = (p: string) => phraseAt(s, p) * FPS;
  const win = (a: number, b: number) => ease(f, a - 9, a + 6) * (1 - ease(f, b - 9, b));
  const snap = win(at('Snapshots are crash-safe'), at('I O completion ports'));
  const io = win(at('I O completion ports'), at('The cache also runs'));
  const svc = win(at('The cache also runs'), at('Under genuine pressure'));
  const w = Math.max(snap, io, svc);
  if (w <= 0) return null;
  const step = (p: string) => ease(f, at(p) - 6, at(p) + 8);
  const steps = [
    { p: 'written to a temporary', label: 'Write every key to FILE.tmp', code: 'WriteFile' },
    { p: 'flushed to disk', label: 'Force it onto the disk', code: 'FlushFileBuffers' },
    { p: 'swapped in with', label: 'Replace the old file in one atomic step', code: 'MoveFileEx(MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)' },
    { p: 'so a crash mid-save', label: 'A crash at any moment leaves the old or the new snapshot, never half of one', code: 'tested: 8 kills in the middle of SAVE; a CRC-32 rejects damaged files' },
  ];
  return (
    <AbsoluteFill style={{ background: `rgba(243,243,243,${0.94 * w})`, alignItems: 'center', justifyContent: 'flex-start', paddingTop: 90 }}>
      {snap > 0 && <div style={{ position: 'absolute', top: 90, opacity: snap }}><Card width={1500}>
        <div style={{ fontFamily: FONT, fontSize: 46, fontWeight: 600, color: C.ink, marginBottom: 22 }}>Crash-safe snapshots</div>
        {steps.map((x, i) => { const a = step(x.p); return (
          <div key={x.p} style={{ display: 'flex', gap: 20, alignItems: 'flex-start', padding: '14px 0', borderTop: `1px solid ${C.line}`, opacity: 0.25 + 0.75 * a }}>
            <div style={{ width: 34, height: 34, borderRadius: 17, background: a > 0.5 ? (i === 3 ? C.good : C.accent) : C.grey, color: '#fff', fontFamily: TEXT, fontSize: 20,
              display: 'flex', alignItems: 'center', justifyContent: 'center', flexShrink: 0 }}>{i === 3 ? '✓' : i + 1}</div>
            <div><div style={{ fontFamily: TEXT, fontSize: 32, color: C.ink }}>{x.label}</div>
              <div style={{ fontFamily: MONO, fontSize: 22, color: C.mute, marginTop: 4 }}>{x.code}</div></div>
          </div>); })}
      </Card></div>}
      {io > 0 && <div style={{ position: 'absolute', top: 120, opacity: io }}><Card width={1640}>
        <div style={{ fontFamily: FONT, fontSize: 46, fontWeight: 600, color: C.ink }}>5,000 idle clients</div>
        <div style={{ fontFamily: TEXT, fontSize: 24, color: C.mute, marginTop: 8 }}>I/O completion ports against one thread per client. Measured with engine/tests/io_models.py.</div>
        <div style={{ display: 'flex', gap: 80, marginTop: 40 }}>
          <Bars title="Threads" note="fewer is better" grow={ease(f, at('I O completion ports'), at('I O completion ports') + 24)} rows={[
            { label: 'I/O completion ports', value: 19, text: '19', color: C.accent },
            { label: 'Thread per client', value: 5007, text: '5,007', color: C.grey },
          ]} />
          <Bars title="Private memory" note="fewer is better" grow={ease(f, at('nineteen threads'), at('nineteen threads') + 24)} rows={[
            { label: 'I/O completion ports', value: 32.8, text: '32.8 MB', color: C.accent },
            { label: 'Thread per client', value: 522.7, text: '522.7 MB', color: C.grey },
          ]} />
        </div>
      </Card></div>}
      {svc > 0 && <div style={{ position: 'absolute', top: 160, opacity: svc }}><Card width={1500}>
        <div style={{ fontFamily: FONT, fontSize: 46, fontWeight: 600, color: C.ink, marginBottom: 24 }}>A Windows service</div>
        <div style={{ background: '#1B1B1B', borderRadius: 8, padding: '22px 26px', fontFamily: MONO, fontSize: 24, color: '#F3F3F3', lineHeight: 1.6 }}>
          <div>&gt; pfcache.exe service install --port 6379 --maxmemory 1gb --snapshot pfcache.snap</div>
          <div>&gt; pfcache.exe service start</div>
        </div>
        <div style={{ fontFamily: TEXT, fontSize: 28, color: C.ink, marginTop: 24, opacity: step('restarts itself') }}>
          Starts with Windows, runs as LocalService, and is restarted automatically if its process is killed (tested).
        </div>
      </Card></div>}
    </AbsoluteFill>
  );
};

// ------------------------------------------------------------------ one scene
const SceneView: React.FC<{ s: Scene; total: number }> = ({ s, total }) => {
  const f = useCurrentFrame();
  const fadeIn = ease(f, 0, 8);
  const t = f / FPS;
  const dw = s.n === 2 ? diagramWeight(s, t) : 0;
  const split = dw > 0 ? `translate(${48 * dw}px, ${216 * dw}px) scale(${1 - 0.4 * dw})` : '';
  const cam = cameraTransform(s, t);
  const footage = [split, cam === 'none' ? '' : cam].filter(Boolean).join(' ') || 'none';
  let at = 0;
  return (
    <AbsoluteFill style={{ background: C.window }}>
      <AbsoluteFill style={{ opacity: fadeIn, transform: footage, transformOrigin: '0 0', overflow: 'hidden',
        boxShadow: dw > 0 ? `0 8px 24px rgba(0,0,0,${0.18 * dw})` : 'none', borderRadius: 8 * dw }}>
        {s.clips.length ? s.clips.map((c, i) => {
          const d = Math.round(c.seconds * FPS), from = at;
          at += d;
          return (
            <Sequence key={c.file} from={from} durationInFrames={i === s.clips.length - 1 ? Math.max(1, sceneFrames(s) - from) : d}>
              <OffthreadVideo src={staticFile(c.file)} muted />
            </Sequence>
          );
        }) : <Proof s={s} />}
      </AbsoluteFill>
      {s.n === 2 && dw > 0 && <Diagram s={s} t={t} w={dw} />}
      {s.n === 6 && <RedisOverlay s={s} />}
      {s.spoken.includes('Snapshots are crash-safe') && <OpsOverlay s={s} />}
      <Audio src={staticFile(s.voice)} />
      <Chapter s={s} total={total} />
      <Captions s={s} />
    </AbsoluteFill>
  );
};

export const PageForgeVideo: React.FC<{ v: Version }> = ({ v }) => {
  let at = TITLE;
  return (
    <AbsoluteFill style={{ background: C.window }}>
      <Sequence durationInFrames={TITLE}><TitleCard /></Sequence>
      {SCENES[v].map((s) => {
        const d = sceneFrames(s), from = at;
        at += d;
        return <Sequence key={s.n} from={from} durationInFrames={d}><SceneView s={s} total={SCENES[v].length} /></Sequence>;
      })}
      <Sequence from={at} durationInFrames={END}><EndCard tagline={taglineOf(SCENES[v][SCENES[v].length - 1])} /></Sequence>
    </AbsoluteFill>
  );
};
