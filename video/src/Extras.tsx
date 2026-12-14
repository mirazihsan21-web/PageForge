import React from 'react';
import { interpolate, Easing } from 'remotion';

export const FPS = 30;
const C = { panel: '#FFFFFF', line: '#E5E5E5', ink: '#1B1B1B', mute: '#616161', accent: '#0F6CBD', accentSoft: '#EBF3FC', purple: '#8764B8' };
const FONT = '"Segoe UI Variable Display", "Segoe UI Variable Text", "Segoe UI", sans-serif';
const TEXT = '"Segoe UI Variable Text", "Segoe UI", sans-serif';
const MONO = '"Cascadia Mono", Consolas, monospace';

export type Timed = { spoken: string; starts: number[] };
// seconds into the scene when the voice starts saying `phrase` (spoken spelling)
// A cue may list several phrases (version 1 wording, version 2 wording): the first one spoken wins.
export type Cue = string | string[];
export const phraseAt = (s: Timed, phrase: Cue) => {
  for (const p of Array.isArray(phrase) ? phrase : [phrase]) {
    const i = s.spoken.indexOf(p);
    if (i >= 0) return s.starts[i];
  }
  throw new Error('phrase not found: ' + phrase);
};
const ramp = (t: number, a: number, b: number) =>
  interpolate(t, [a, b], [0, 1], { extrapolateLeft: 'clamp', extrapolateRight: 'clamp', easing: Easing.inOut(Easing.cubic) });

// ------------------------------------------------------------------ zoom-ins
// x, y: the point (in 1920x1080 footage) to bring to the centre; s: zoom factor.
type Zoom = { from: Cue | number; fromOff?: number; to: Cue | number; toOff?: number; x: number; y: number; s: number };
export const ZOOMS: Record<number, Zoom[]> = {
  1: [
    { from: ['it compresses the ones', 'contracts from'], fromOff: 0.2, to: ['Every key is still there', 'No key is lost'], toOff: -0.2, x: 860, y: 400, s: 1.75 },
    { from: ['every byte checks out', 'verified byte for byte'], fromOff: 0.2, to: 999, x: 700, y: 720, s: 1.7 },
  ],
  2: [
    { from: ["Windows' own meter", "Windows' own accounting"], fromOff: 0.1, to: 'sixteen megabytes of data', toOff: 0.3, x: 1480, y: 640, s: 2.2 },
    { from: 'sixteen megabytes of data', fromOff: 0.5, to: 999, x: 780, y: 560, s: 1.8 },
  ],
  3: [
    { from: 'A scanner thread', fromOff: 0.2, to: ['Write-protecting a page', 'The read-only lock'], toOff: -1.3, x: 1415, y: 500, s: 1.9 },
    { from: ['concurrent writes are lost', 'writes are lost'], fromOff: 0.2, to: ['Put it back', 'with it restored'], toOff: -0.6, x: 1180, y: 440, s: 1.55 },
    { from: ['the count is zero', 'the loss is zero'], fromOff: 0.2, to: 999, x: 1420, y: 420, s: 1.8 },
  ],
  4: [
    { from: ['four frames give', 'four frames incur'], fromOff: 0.6, to: ['The advisor finds', 'The advisor locates'], toOff: -0.7, x: 760, y: 500, s: 1.3 },
    { from: 'sixty-four', fromOff: -0.5, to: 999, x: 1080, y: 623, s: 1.18 },
  ],
  5: [
    { from: ['keeps running', 'the library preserves'], fromOff: 0.3, to: ['Batching evictions', 'Measured individually'], toOff: -0.4, x: 1350, y: 760, s: 1.6 },
    { from: ['Batching evictions', 'Measured individually'], fromOff: -0.1, to: 999, x: 960, y: 700, s: 1.5 },
  ],
  7: [ // version 3: the 64 MB limit has dropped least-recently-used keys
    { from: 'and a configured memory limit', fromOff: 2.2, to: 'Snapshots are crash-safe', toOff: -0.4, x: 860, y: 400, s: 1.75 },
  ],
  6: [
    { from: ['so existing clients', 'so standard clients'], fromOff: -0.3, to: ['With the same', 'Under the same'], toOff: -0.4, x: 1386, y: 560, s: 1.8 },
  ],
};
const RAMP = 0.6; // seconds to zoom in or out

export function cameraTransform(s: Timed & { n: number }, t: number): string {
  let w = 0, x = 960, y = 540, z = 1;
  for (const zm of ZOOMS[s.n] ?? []) {
    let a: number, b: number;
    try { // a zoom whose words this version does not say is skipped
      a = (typeof zm.from === 'number' ? zm.from : phraseAt(s, zm.from)) + (zm.fromOff ?? 0);
      b = (typeof zm.to === 'number' ? zm.to : phraseAt(s, zm.to)) + (zm.toOff ?? 0);
    } catch { continue; }
    const k = ramp(t, a, a + RAMP) * (1 - ramp(t, b - RAMP, b));
    if (k > w) { w = k; x = zm.x; y = zm.y; z = zm.s; }
  }
  if (w === 0) return 'none';
  const sc = 1 + (z - 1) * w, cx = 960 + (x - 960) * w, cy = 540 + (y - 540) * w;
  return `translate(${960 - cx * sc}px, ${540 - cy * sc}px) scale(${sc})`;
}

// ------------------------------------------------------------------ scene 2 diagram
const LANES = [
  {
    title: 'Bringing a page in',
    steps: [
      { at: ['Memory is reserved', 'The region is reserved'], label: 'Reserve the memory, locked', detail: 'VirtualAlloc(MEM_RESERVE, PAGE_NOACCESS)' },
      { at: ['When the program touches', 'On first access'], label: 'The program touches a page', detail: 'an ordinary read or write' },
      { at: ['the CPU faults', 'the processor raises'], label: 'The CPU raises a page fault', detail: 'EXCEPTION_ACCESS_VIOLATION' },
      { at: ['our exception handler', 'a vectored exception handler'], label: "PageForge's handler catches it", detail: 'AddVectoredExceptionHandler' },
      { at: ['brings the page in', 'commits the page'], label: 'Bring the page in', detail: 'VirtualAlloc(MEM_COMMIT) + LZ4 decompress' },
      { at: ['unlocks it with', 'grants access with'], label: 'Unlock it', detail: 'VirtualProtect(PAGE_READWRITE)' },
      { at: ['in a few microseconds', 'within a few microseconds'], label: 'The program carries on', detail: 'a few microseconds later' },
    ],
  },
  {
    title: 'Moving a page out',
    steps: [
      { at: ['When RAM is full', 'When the frame budget'], label: 'RAM is full', detail: 'the frame budget is used up' },
      { at: ['the Clock policy', 'the Clock algorithm'], label: 'Clock picks a page not used recently', detail: 'software reference bits' },
      { at: ['locks it read-only', 'It is made read-only'], label: 'Lock it read-only', detail: 'VirtualProtect(PAGE_READONLY)' },
      { at: ['compresses it with', 'compressed with'], label: 'Compress it', detail: 'LZ4, about 2 µs per 4 KB page' },
      { at: ['hands the RAM back', 'decommitted with'], label: 'Give the RAM back to Windows', detail: 'VirtualFree(MEM_DECOMMIT)' },
    ],
  },
];
export const DIAGRAM: { from: Cue; fromOff: number; to: Cue; toOff: number } = { from: ['Memory is reserved', 'The region is reserved'], fromOff: -0.5, to: ["Windows' own meter", "Windows' own accounting"], toOff: -0.7 };

export function diagramWeight(s: Timed, t: number) {
  const a = phraseAt(s, DIAGRAM.from) + DIAGRAM.fromOff, b = phraseAt(s, DIAGRAM.to) + DIAGRAM.toOff;
  return ramp(t, a, a + 0.7) * (1 - ramp(t, b - 0.7, b));
}

export const Diagram: React.FC<{ s: Timed; t: number; w: number }> = ({ s, t, w }) => {
  const lane2At = phraseAt(s, LANES[1].steps[0].at) - 0.3;
  const k = ramp(t, lane2At, lane2At + 0.5); // 0 = lane 1, 1 = lane 2
  return (
    <div style={{ position: 'absolute', right: 48, top: 120, width: 700, opacity: w, transform: `translateX(${(1 - w) * 60}px)` }}>
      {LANES.map((lane, li) => {
        const o = li === 0 ? 1 - k : k;
        if (o <= 0.001) return null;
        return (
          <div key={lane.title} style={{ position: 'absolute', inset: 0, opacity: o }}>
            <div style={{ background: C.panel, border: `1px solid ${C.line}`, borderRadius: 8, boxShadow: '0 8px 24px rgba(0,0,0,.14)', padding: '30px 34px' }}>
              <div style={{ fontFamily: TEXT, fontSize: 22, color: C.mute }}>{li === 0 ? 'Step by step, on real hardware' : 'When RAM runs out'}</div>
              <div style={{ fontFamily: FONT, fontSize: 40, fontWeight: 600, color: C.ink, marginBottom: 18 }}>{lane.title}</div>
              {lane.steps.map((st, i) => {
                const when = phraseAt(s, st.at) - 0.15;
                const on = ramp(t, when, when + 0.35);
                const next = i + 1 < lane.steps.length ? phraseAt(s, lane.steps[i + 1].at) - 0.15 : Infinity;
                const current = t >= when && t < next;
                return (
                  <div key={st.label}>
                    {i > 0 && <div style={{ width: 2, height: 14, marginLeft: 23, background: on > 0.5 ? C.accent : C.line }} />}
                    <div style={{ display: 'flex', gap: 16, alignItems: 'center', padding: '10px 14px', borderRadius: 6,
                      background: current ? C.accentSoft : 'transparent', border: `1px solid ${current ? C.accent : 'transparent'}`,
                      opacity: 0.35 + 0.65 * on }}>
                      <div style={{ width: 20, height: 20, borderRadius: 10, flexShrink: 0, marginLeft: 0,
                        background: on > 0.5 ? (li === 0 ? C.accent : C.purple) : C.line }} />
                      <div>
                        <div style={{ fontFamily: TEXT, fontSize: 27, color: C.ink, fontWeight: current ? 600 : 400 }}>{st.label}</div>
                        <div style={{ fontFamily: MONO, fontSize: 19, color: C.mute, marginTop: 2 }}>{st.detail}</div>
                      </div>
                    </div>
                  </div>
                );
              })}
            </div>
          </div>
        );
      })}
    </div>
  );
};
