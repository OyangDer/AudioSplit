'use strict';
const assert = require('node:assert/strict');
const { recommend } = require('../ui/room_tuning.js');
const channel = () => ({
  hpf: { enabled: false, freqHz: 95, slope: 24 },
  lpf: { enabled: false, freqHz: 95, slope: 24 },
  phaseInvert: false, delayMs: 0, gainDb: 0,
  eq: Array.from({ length: 3 }, () => ({ enabled: false, freqHz: 120, gainDb: 0, q: 2 }))
});
const config = { linkCrossover: true, linkedFreqHz: 95, channels: [channel(), channel()] };
config.channels[0].hpf.enabled = config.channels[1].lpf.enabled = true;
const quick = { recommendedDelayA: 21.88, recommendedDelayB: 0 };
const freq = [48, 56, 65, 75, 88, 100, 115, 135, 160, 190];
const report = {
  noiseFloorDb: -62, freqsHz: freq, bassFreqsHz: freq,
  speakerA_dB: freq.map(() => -20), speakerB_dB: freq.map(x => x === 65 ? -18 : -24),
  combined0deg_dB: freq.map(() => -35), combined180deg_dB: freq.map(() => -22)
};
const full = { ...quick, measurement: report };
const before = JSON.stringify(config);
const result = recommend(config, full);
assert.equal(JSON.stringify(config), before);
assert.equal(result.config.channels[0].delayMs, 21.9);
assert.equal(result.config.channels[0].gainDb, -2);
assert.equal(result.config.channels[1].phaseInvert, true);
assert.equal(result.config.channels[1].eq[0].freqHz, 65);
assert.ok(result.config.channels[1].eq[0].gainDb < 0);
assert.equal(recommend(config, quick).rows.length, 2);
assert.equal(recommend({ ...config, linkCrossover: false }, full).rows.length, 2);
assert.equal(recommend(config, { ...quick, measurement: { ...report, noiseFloorDb: -25 } }).rows.length, 2);
assert.throws(() => recommend(config, { ...quick, recommendedDelayA: NaN }));
assert.throws(() => recommend(config, { ...quick, measurement: {} }));
const same = recommend(result.config, full);
assert.deepEqual(same.config.channels[1].eq, result.config.channels[1].eq);
report.combined180deg_dB = report.combined0deg_dB;
assert.equal(recommend(config, full).config.channels[1].phaseInvert, false);
console.log('Local tuning, input validation and non-destructive review passed.');

// Same microphone sweep, six different target responses. The main measurement
// now has additional vocal/treble points beyond the original subwoofer grid.
const { targets } = require('../ui/room_tuning.js');
const bass = [32, 40, 48, 56, 65, 75, 88, 100, 115, 135, 160, 190, 230, 280];
const sub = [...bass, 350, 450, 600, 900, 1500, 3000, 6000];
const main = [...bass, 350, 450, 600, 900, 1200, 1500, 2000, 2400, 3000, 4000, 5000, 6000, 7500, 9000, 10500, 12000];
const sweep = {
  noiseFloorDb: -65, freqsHz: main, subFreqsHz: sub, bassFreqsHz: bass,
  speakerA_dB: main.map(f => f === 350 ? -22 : -27),
  speakerB_dB: sub.map(f => f === 65 ? -19 : -27),
  combined0deg_dB: bass.map(() => -21), combined180deg_dB: bass.map(() => -34)
};
const initialSweep = JSON.stringify(sweep);
const fit = (key, measurement = sweep, settings = config) =>
  recommend(settings, { ...quick, measurement }, key);
const profiles = Object.keys(targets);
assert.equal(profiles.length, 6);
const fits = profiles.map(key => fit(key));
assert.equal(new Set(fits.map(r => JSON.stringify(r.config.channels))).size, profiles.length);
for (const r of fits) {
  assert.equal(r.fit.points.at(-1).hz, 12000);
  const loss = prop => r.fit.points.reduce((acc, p) => acc + (p[prop] - p.goal)**2, 0);
  assert.ok(loss('after') < loss('before'), r.fit.name);
  assert.equal(r.config.channels[0].delayMs, 21.9);
  const [a, b] = r.config.channels;
  // Only trim this fixture if the fitted bass balance hits the +4 dB cap.
  if (a.gainDb < 0) assert.equal(b.gainDb, 4);
  assert.ok(a.gainDb >= -2 && a.gainDb <= 0);
  for (const ch of r.config.channels) {
    assert.ok(ch.gainDb <= 4);
    assert.equal(ch.eq.length, 3);
    assert.ok(ch.eq.every(b => !b.enabled || (b.gainDb >= -6 && b.gainDb <= 3)));
  }
}
const level = (key, hz) => fit(key).fit.points.find(p => p.hz === hz).after;
assert.ok(level('treble', 9000) > level('soft', 9000) + 2);
assert.ok(level('vocal', 2400) > level('bass', 2400) + 1);
assert.ok(level('bass', 56) > level('vocal', 56) + 2);
const bright = { ...sweep, speakerA_dB: main.map(f => f >= 5000 ? -18 : -27) };
assert.notDeepEqual(fit('treble', bright).config.channels[0].eq, fit('treble').config.channels[0].eq);
assert.deepEqual(fit('harman'), fits[0]);
assert.equal(JSON.stringify(config), before);
assert.equal(JSON.stringify(sweep), initialSweep);
assert.ok(!fit('harman', { ...sweep, speakerA_dB: main.map(f => f >= 5000 ? -90 : -27) }).fit);
assert.ok(!recommend(config, quick, 'bass').fit);
assert.throws(() => fit('missing'));
assert.throws(() => fit('bass', { ...sweep, speakerA_dB: [-2] }));
const independent = JSON.parse(before);
independent.linkCrossover = false;
independent.channels[0].hpf.freqHz = 55;
const fitted = fit('bass', sweep, independent);
assert.ok(fitted.fit && fitted.config.channels[0].hpf.freqHz === 55);
assert.equal(fitted.config.channels[1].lpf.freqHz, 95);
console.log('Six measured target fits, response differences, bounds, coverage and repeatability passed.');

const { batchPresets } = require('../ui/room_tuning.js');
const selections = profiles.map(id => ({ id, name: targets[id].name }));
const batch = batchPresets(config, { ...quick, measurement: sweep }, 48000, selections);
assert.equal(batch.length, profiles.length);
batch.forEach((preset, i) => assert.deepEqual(preset.channels, fits[i].config.channels));
assert.throws(() => batchPresets(config, full, 48000, []));
assert.throws(() => batchPresets(config, { ...quick, measurement: sweep }, 48000, [selections[0], selections[0]]));
assert.equal(JSON.stringify(config), before);

// Desktop regression: fitting the whole sub from a blank EQ lost the deep
// bass and kick even on the bass profile. A narrow 65 Hz peak must not set
// the level of the entire sub. This is a synthetic room, not a saved preset.
const desk = JSON.parse(before);
desk.channels[1].hpf = { enabled: true, slope: 24, freqHz: 28 };
desk.channels[1].gainDb = 1.5;
desk.channels[1].eq = [[65,-4.5,2],[44,5.5,1.2],[85,4.5,1.5]]
  .map(([freqHz,gainDb,q]) => ({ enabled: true, freqHz, gainDb, q }));
const room = { ...sweep,
  speakerA_dB: main.map(hz => hz < 48 ? -64 : hz < 200 ? -23 : hz === 2400 ? -49 : -29),
  speakerB_dB: sub.map(hz => ({40:-40,48:-29,56:-24,65:-19,75:-33,88:-29})[hz] ?? -28)
};
// Evaluate emitted EQ with the complex digital filter transfer function.
function response(ch, hz) {
  const w = Math.PI * hz / 24000;
  let db = ch.gainDb;
  for (const band of ch.eq.filter(b => b.enabled)) {
    const w0 = Math.PI * band.freqHz / 24000, a = 10 ** (band.gainDb / 40);
    const x = Math.cos(w) - Math.cos(w0), y = Math.sin(w0) * Math.sin(w) / (2 * band.q);
    db += 20 * Math.log10(Math.hypot(x,y*a) / Math.hypot(x,y/a));
  }
  return db;
}
const deskFit = (key, m = room) => fit(key, m, desk).config;
for (const key of profiles) {
  const next = deskFit(key);
  assert.equal(next.linkedFreqHz, 95);
  for (const hz of [44,85]) {
    const delta = response(next.channels[1], hz) - response(desk.channels[1], hz);
    assert.ok(delta >= (key === 'bass' ? 0.5 : -2) && delta <= 2.5, key+' '+hz+' Hz: '+delta);
  }
  const b = next.channels[1];
  assert.equal(next.channels[0].gainDb, 0);
  assert.ok(response(b,65) < response(b,44)-3);
  assert.ok(response(b,65) < response(b,85)-2);
  assert.deepEqual(fit(key, room, next).config.channels, next.channels);
}
const subAt = (m, hz) => response(deskFit('harman',m).channels[1],hz);
const noPeak = { ...room, speakerB_dB: sub.map(() => -29) };
assert.ok(subAt(room,65) < subAt(noPeak,65)-2);
const loudSub = { ...room, speakerB_dB: sub.map(() => -14) };
assert.ok(subAt(loudSub,44) < subAt(noPeak,44)-4);
const mainAt = (key, hz, m) => response(deskFit(key,m).channels[0], hz);
assert.ok(mainAt('vocal',2400) > mainAt('harman',2400)+1.5);
assert.ok(mainAt('treble',9000) > mainAt('soft',9000)+3);
assert.ok(mainAt('treble',9000,bright) < mainAt('treble',9000)-1);
assert.ok(mainAt('harman',2400) < 1.5, 'do not chase a single microphone null');
console.log('Desktop sub balance, measured resonance, style and repeat-fit checks passed.');

// A pronounced resonance should stay controlled even on the bass preset.
// Don't blindly apply desktop boosts where a different room already peaks.
assert.ok(response(deskFit('bass').channels[1],65) < response(desk.channels[1],65)-0.5);
for (const hz of [44,85]) {
  const hot = { ...noPeak, speakerB_dB: sub.map(f => Math.abs(f-hz)<6 ? -15 : -29) };
  assert.ok(subAt(hot,hz) < subAt(noPeak,hz)-3, 'hot '+hz+' Hz');
}
const sparse = { ...room, speakerB_dB: sub.map(f => f<=50 ? -90 : -29) };
assert.ok(!fit('bass',sparse,desk).fit?.desktop);
const measured = { ...quick, measurement: room };
batchPresets(desk, measured, 48000, selections).forEach((p,i) =>
  assert.deepEqual(p.channels,deskFit(profiles[i]).channels));

// Reusing the numeric report must preserve the measured delays, reject a
// swapped pair, and never replace the live config when opening a review.
const { reviewReport } = require('../ui/room_tuning.js');
const storedReport = { ...room, recommendedDelayA_ms: 22, recommendedDelayB_ms: 0 };
const routed = { ...desk, deviceUids: ['usb','jack'] };
const snapshot = JSON.stringify(routed);
const replay = reviewReport(routed, storedReport);
assert.equal(recommend(routed,replay,'bass').config.channels[0].delayMs,22);
assert.equal(JSON.stringify(routed),snapshot);
assert.throws(() => reviewReport(routed,{ ...storedReport,deviceUids:['jack','usb'] }));
assert.throws(() => reviewReport(routed,{ ...storedReport,recommendedDelayA_ms:-12 }));
assert.throws(() => reviewReport(routed,null));
assert.throws(() => reviewReport(routed,{ ...storedReport,freqsHz:[] }));

// A small crossover adjustment should not revert to the old thin EQ.
// Independent crossover and unprotected/full-range outputs stay independent.
for (const fc of [85,90,100,110]) {
  const adjusted = JSON.parse(JSON.stringify(desk));
  adjusted.linkedFreqHz = adjusted.channels[0].hpf.freqHz = adjusted.channels[1].lpf.freqHz = fc;
  adjusted.channels[1].hpf.freqHz = 30;
  const next = fit('vocal',room,adjusted);
  assert.equal(next.config.linkedFreqHz,fc);
  assert.ok(response(next.config.channels[1],44) >= response(desk.channels[1],44)-2);
}
assert.ok(!fit('vocal',room,{ ...desk,linkCrossover:false }).fit.desktop);
const changed = fit('harman',room,desk);
assert.ok(changed.fit.bassChanges.every(({hz,delta}) =>
  Math.abs(delta - (response(changed.config.channels[1],hz) - response(desk.channels[1],hz))) < 0.01));
assert.deepEqual(changed.fit.bassChanges.map(p=>p.hz),[44,65,85]);

// The local median can itself sit on a broad low-mid hump. Keep the
// combined response in the objective so that correction doesn't reverse.
const thick = { ...room, speakerA_dB: main.map(hz=>hz >= 350 && hz <= 600 ? -22 : -29) };
for (const hz of [350,450,600]) assert.ok(mainAt('harman',hz,thick) < -0.5);

// With a broadly recessed upper register, the old bass fit raised presence
// even more than the sub, undoing the requested shift in tonal balance.
const uneven = { ...room, speakerA_dB: main.map(f => f < 600 ? -23 : f < 1200 ? -28 : -36) };
const bassBoost = response(deskFit('bass',uneven).channels[1],44) - response(desk.channels[1],44);
assert.ok(bassBoost > mainAt('bass',2400,uneven) + 0.5);
