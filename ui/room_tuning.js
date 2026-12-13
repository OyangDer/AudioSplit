// Local, deterministic analysis. Never mutate the live configuration or write a preset.
const RoomTuning = (() => {
  'use strict';

  const round = (x, step) => Math.round(x / step) * step;
  const median = values => {
    const a = [...values].sort((x, y) => x - y);
    return (a[Math.floor((a.length - 1) / 2)] + a[Math.floor(a.length / 2)]) / 2;
  };
  const db = x => (x > 0 ? '+' : '') + x.toFixed(1) + ' dB';
  const phase = inverted => inverted ? '180°' : '0°';
  const eqText = band => band.enabled
    ? `${band.freqHz} Hz · ${db(band.gainDb)} · Q ${band.q}` : '关闭';

  // Target levels relative to the midrange, in dB. They describe the desired
  // room response, never a set of EQ coefficients to apply directly.
  const anchors = [32, 65, 100, 200, 400, 900, 1500, 2400, 4000, 6000, 9000, 12000];
  const targets = {
    harman: { name: '暖调均衡（哈曼风格）', bassOffset: 0, levels: [5, 4.5, 3.5, 1.5, 0.5, 0, -0.5, -1, -1.5, -2, -2.5, -3] },
    treble: { name: '高音增强', bassOffset: -0.5, levels: [1, 1, 1, 0.5, 0, 0, 0, 0.5, 1.5, 3, 3.5, 3] },
    bass:   { name: '低音增强', bassOffset: 1.5, levels: [6, 6, 5, 2.5, 0, 0, 0, 0, -0.5, -1, -1, -1.5] },
    vocal:  { name: '人声增强', bassOffset: -1, levels: [-1, -1, -1, -1.5, -1, 0, 2, 3, 1.5, 0, -1, -1.5] },
    soft:   { name: '柔和耐听', bassOffset: 0, levels: [2, 2, 1, 0.5, 0, 0, -0.5, -1.5, -2.5, -3.5, -4, -4] },
    pop:    { name: '流行 V 形', bassOffset: 0.5, levels: [5, 5, 4, 2, 0, -1, 0, 0.5, 1.5, 2.5, 3, 2] }
  };

  function targetAt(profile, hz) {
    const i = anchors.findIndex(x => x >= hz);
    if (i < 0) return profile.levels.at(-1);
    if (!i) return profile.levels[0];
    const t = Math.log(hz / anchors[i - 1]) / Math.log(anchors[i] / anchors[i - 1]);
    return profile.levels[i - 1] * (1 - t) + profile.levels[i] * t;
  }

  // Magnitudes of the same bilinear-transform filters as core/biquad.h.
  const warp = (f, sr) => Math.tan(Math.PI * f / sr);
  function crossoverGain(ch, w, sr) {
    function gain(band, high) {
      if (!band.enabled) return 1;
      const x = w / warp(band.freqHz, sr);
      const order = band.slope === 48 ? 8 : 4;
      const mag = 1 / (1 + (high ? 1 / x : x) ** order);
      return band.slope === 12 ? Math.sqrt(mag) : mag;
    }
    return gain(ch.hpf, true) * gain(ch.lpf, false);
  }
  function eqGain(band, w, sr) {
    if (!band.enabled) return 1;
    const x = w / warp(band.freqHz, sr);
    const k = (band.q * (x - 1 / x)) ** 2;
    const g = 10 ** (band.gainDb / 20);
    return Math.sqrt((k + g) / (k + 1 / g));
  }

  function analysisPoints(config, m, usable, sr) {
    const [a, b] = config.channels;
    const fc = b.lpf.freqHz;
    const invert = a.phaseInvert !== b.phaseInvert;
    const points = [];
    for (const [i, hz] of m.freqsHz.entries()) {
      if (hz < Math.max(35, b.hpf.enabled ? b.hpf.freqHz * 1.2 : 0) || hz > Math.min(12000, sr * 0.44)) continue;
      const left = m.speakerA_dB[i];
      const right = i < m.bassFreqsHz.length ? m.speakerB_dB[i] : undefined;
      if ((hz >= fc * 0.75 && !usable(left)) || (hz <= fc * 1.3 && !usable(right))) continue;
      const w = warp(hz, sr);
      const l = usable(left) ? 10 ** (left / 20) : 0;
      const r = usable(right) ? 10 ** (right / 20) : 0;
      // Estimate the cross term from the recorded normal/inverted pair.
      // Unknown acoustic and EQ phase near crossover limits this estimate.
      let rho = 0;
      if (l && r && usable(m.combined0deg_dB[i]) && usable(m.combined180deg_dB[i])) {
        const delta = 10 ** (m.combined0deg_dB[i] / 10) - 10 ** (m.combined180deg_dB[i] / 10);
        rho = Math.max(-0.8, Math.min(0.8, (invert ? -delta : delta) / (4 * l * r)));
      }
      points.push({ hz, w, rho, mainDb: l ? left : null, subDb: r ? right : null,
        left: l * crossoverGain(a, w, sr), right: r * crossoverGain(b, w, sr) });
    }
    const count = (lo, hi) => points.filter(p => p.hz >= lo && p.hz <= hi).length;
    if (count(35, fc) < 3 || count(300, 1500) < 3 || count(1500, 4500) < 2 || !count(5000, 12000)) {
      return [];
    }
    return points;
  }

  const bassPoints = points => points.filter(p => p.hz >= 40 && p.hz <= 90 && p.subDb !== null);

  function bassCoverage(points) {
    const bass = bassPoints(points);
    return bass.length >= 4 && bass.some(p => p.hz <= 50) && bass.some(p => p.hz >= 80)
      && bass.some(p => p.hz >= 54 && p.hz <= 75);
  }

  // Use a stable voicing for the desktop pair. Starting from the active EQ
  // would compound the boosts every time a saved measurement is reused.
  function desktopVoicing(points, profile) {
    const clamp = (x, lo, hi) => Math.max(lo, Math.min(hi, x));
    const main = points.filter(p => p.mainDb !== null);
    const mid = median(main.filter(p => p.hz >= 300 && p.hz <= 1500).map(p => p.mainDb));
    const bass = bassPoints(points);

    // Set broadband balance from the median. A single hot mode should only
    // affect the notch. Back off further if the whole sub is much too loud.
    const bassLevel = median(bass.map(p => p.subDb));
    const excess = bassLevel - mid;
    const correction = clamp(-0.25 * excess, -1, 0.5) - Math.max(0, excess - 6) * 0.75;
    const balance = round(clamp(1.5 + profile.bassOffset + correction, -12, 3.5), 0.5);
    const peak = bass.filter(p => p.hz >= 54 && p.hz <= 75)
      .sort((a, b) => b.subDb - a.subDb)[0];
    const shoulders = bass.filter(p => p.hz <= 50 || p.hz >= 80);
    const prominence = peak.subDb - median(shoulders.map(p => p.subDb));
    const cut = round(clamp(0.85 * prominence, 0, 8.5), 0.5);
    const band = (freqHz, gainDb, q) => ({ enabled: gainDb !== 0, freqHz, gainDb, q });
    function accent(hz, boost, q) {
      const adjacent = bass.filter(p => Math.abs(Math.log2(p.hz / hz)) < 0.18);
      const hot = Math.max(0, ...adjacent.map(p => p.subDb - bassLevel - 3));
      return band(hz, round(Math.max(-3, boost - 0.75 * hot), 0.5), q);
    }
    const eq = [band(peak.hz, -cut, 3), accent(44, 5.5, 1.2), accent(85, 4.5, 1.5)];

    // Separate intentional tone from room correction. Estimate a local trend
    // over up to an octave and shrink uncertain corrections toward zero.
    const desired = points.map(p => {
      const near = main.filter(q => Math.abs(Math.log2(q.hz / p.hz)) <= 0.51);
      const trend = near.length >= 3 ? median(near.map(q => q.mainDb)) - mid : 0;
      const room = clamp(-0.45 * trend, -3, 1.5);
      const style = p.hz < 300 ? 0 : p.goal;
      return clamp(style + room, -5, 3);
    });
    return { balance, eq, desired };
  }

  function fitCurve(config, result, points, profile, sr) {
    const [a, b] = result.config.channels;
    const fc = b.lpf.freqHz;
    // Balance unevenly spaced samples by octave width. Downweight the overlap
    // and use a robust loss so an isolated room null cannot dominate the fit.
    const n = points.length;
    let total = 0;
    points.forEach((p, i) => {
      p.goal = targetAt(profile, p.hz);
      const width = Math.log2(points[Math.min(n - 1, i + 1)].hz / points[Math.max(0, i - 1)].hz) / 2;
      p.weight = Math.min(0.55, width) * (Math.abs(Math.log2(p.hz / fc)) < 0.4 ? 0.55 : 1);
      total += p.weight;
    });
    const desktop = isDesktop(config) ? desktopVoicing(points, profile) : null;
    const unity = points.map(() => 1);
    const predict = (i, aGain, bGain) => {
      const p = points[i], l = p.left * aGain, r = p.right * bGain;
      return 10 * Math.log10(Math.max(1e-15, l*l + r*r + 2*p.rho*l*r));
    };
    // Microphone sensitivity and playback level are unknown. Compare shape
    // after removing one common level offset, retaining the A/B level balance.
    const residual = new Float64Array(n);
    function score(l, r) {
      let voicingCost = 0;
      if (desktop) {
        for (let i = 0; i < n; i++) {
          if (points[i].hz < fc) continue;
          const error = 20 * Math.log10(l[i]) - desktop.desired[i];
          voicingCost += points[i].weight * error * error;
        }
      }
      let mean = 0;
      for (let i = 0; i < n; i++) {
        residual[i] = predict(i, l[i], r[i]) - points[i].goal;
        mean += residual[i] * points[i].weight;
      }
      mean /= total;
      let cost = 0;
      for (let i = 0; i < n; i++) {
        const x = Math.abs(residual[i] - mean);
        cost += points[i].weight * (x <= 4 ? x*x : 8*x - 16);
      }
      // Prefer the smooth response, but keep the combined-room residual
      // so broad peaks that shift the local median still get corrected.
      return (desktop ? 0.75 * voicingCost + 0.25 * cost : cost) / total;
    }

    // Search measured center frequencies, bounded boosts and broad Qs.
    // Each fit starts from the raw unfiltered sweeps, never the previous fit.
    const filters = [a, b].map((ch, side) => {
      const choices = [{ response: unity, penalty: 0, band: null }];
      if (desktop && side) return choices;
      for (const { hz } of points) {
        if (side ? hz > fc : hz < fc) continue;
        for (const q of (hz < 300 ? [0.7, 1.4, 2.5] : [0.6, 1.0])) {
          for (const gainDb of [-6, -4.5, -3, -2, -1, 1, 2, 3]) {
            // For bass emphasis, correct main-speaker peaks without
            // boosting presence enough to cancel the sub level advantage.
            if (desktop && profile === targets.bass && gainDb > 0) continue;
            if (gainDb > 0 && (q > 1.4 || (side && gainDb > 2))) continue;
            const band = { enabled: true, freqHz: hz, gainDb, q };
            choices.push({ band, response: points.map(p => eqGain(band, p.w, sr)),
              penalty: 0.04 + 0.006 * gainDb ** 2 * (gainDb > 0 ? 2 : 1) });
          }
        }
      }
      return choices;
    });
    const slots = filters.map(choices => Array(3).fill(choices[0]));
    if (desktop) {
      slots[1] = desktop.eq.map(band => ({ band, response: points.map(p => eqGain(band, p.w, sr)) }));
    }
    let balance = 0;
    const curve = (side, offset = balance) => points.map((p, i) => slots[side].reduce((v, s) => v * s.response[i],
      side ? 10 ** (offset / 20) : 1));
    function fitBalance() {
      const l = curve(0), r = curve(1, 0);
      let best = Infinity, next = 0;
      for (let db = -12; db <= 8; db += 0.5) {
        const gain = 10 ** (db / 20);
        const loss = score(l, r.map(x => x * gain)) + 0.005 * db * db;
        if (loss < best) { best = loss; next = db; }
      }
      return next;
    }
    for (let pass = 0; pass < 3; pass++) {
      balance = desktop ? desktop.balance : fitBalance();
      for (const side of (desktop ? [0] : [0, 1])) {
        const other = curve(1 - side);
        for (let j = 0; j < 3; j++) {
          slots[side][j] = filters[side][0];
          const base = curve(side);
          const used = slots[side].filter(s => s.band).map(s => s.band.freqHz);
          let best = Infinity;
          for (const choice of filters[side]) {
            if (choice.band && used.some(hz => Math.abs(Math.log2(hz / choice.band.freqHz)) < 0.45)) continue;
            const test = base.map((v, i) => v * choice.response[i]);
            const loss = (side ? score(other, test) : score(test, other)) + choice.penalty;
            if (loss < best) { best = loss; slots[side][j] = choice; }
          }
        }
      }
    }

    // Keep normal programme level near unity. The linked limiter handles
    // actual peaks; trim only unusually large fits, preserving A/B balance.
    const peaks = [0, 0];
    for (const [side, ch] of [a, b].entries()) {
      ch.eq = slots[side].map((s, j) => s.band || { ...ch.eq[j], enabled: false });
      for (let hz = 20; hz < Math.min(20000, sr * 0.45); hz *= 1.02) {
        const w = warp(hz, sr);
        const mag = ch.eq.reduce((g, band) => g * eqGain(band, w, sr), crossoverGain(ch, w, sr));
        peaks[side] = Math.max(peaks[side], 20 * Math.log10(mag));
      }
    }
    // Keep the original +6 dB ceiling. Spend excess bass gain on the
    // sub alone, avoiding a drop in programme level when changing style.
    if (desktop) balance = Math.min(balance, Math.floor((6 - peaks[1]) * 2) / 2);
    const maxDb = Math.max(peaks[0], peaks[1] + balance);
    const trim = Math.max(0, balance - 4, Math.ceil((maxDb - 6) * 2) / 2);
    a.gainDb = trim ? -trim : 0;
    b.gainDb = balance - trim;
    const l = curve(0), r = curve(1);
    const raw = points.map((p, i) => predict(i, 1, 1));
    const fitted = points.map((p, i) => predict(i, l[i], r[i]));
    const align = values => {
      const offset = points.reduce((sum, p, i) => sum + p.weight * (values[i] - p.goal), 0) / total;
      return values.map(x => x - offset);
    };
    const before = align(raw), after = align(fitted);
    if (desktop) {
      result.notes.push('以「桌面均衡」的 44 Hz 下潜和 85 Hz 鼓点为基准，按实测调整共振和两箱平衡。');
    }
    const bassChanges = [44, 65, 85].map(hz => {
      const w = warp(hz, sr);
      const level = ch => ch.gainDb + 20 * Math.log10(ch.eq.reduce((v, band) =>
        v * eqGain(band, w, sr), crossoverGain(ch, w, sr)));
      return { hz, delta: level(b) - level(config.channels[1]) };
    });
    result.fit = { desktop: !!desktop, bassChanges, name: profile.name, points: points.map((p, i) =>
      ({ hz: p.hz, goal: p.goal, before: before[i], after: after[i] })) };
    for (const [side, ch] of [a, b].entries()) {
      const prev = config.channels[side], label = side ? 'B' : 'A';
      result.rows.push({ label: label + ' 增益', before: db(prev.gainDb), after: db(ch.gainDb),
        reason: side ? '根据两箱测得的电平差匹配低频目标' : trim ? '限制过大的均衡提升' : '主箱保持标准增益，峰值由限幅器处理' });
      ch.eq.forEach((band, j) => {
        if (!band.enabled && !prev.eq[j].enabled) return;
        const reference = desktop && side && j > 0;
        const goal = targetAt(profile, band.freqHz);
        const reason = reference ? (j === 1 ? '参考桌面均衡和实测下潜' : '参考桌面均衡和实测鼓点频段')
          : desktop && side && band.enabled ? '仅衰减低频局部峰值'
          : band.enabled ? band.freqHz + ' Hz 目标 ' + db(goal) + '，结合相邻测点拟合'
          : '此段无需补偿';
        result.rows.push({ label: label + ' 均衡 ' + (j + 1), before: eqText(prev.eq[j]), after: eqText(band), reason });
      });
    }
    result.notes.push('风格曲线仅供参考。预计拟合按测量数据计算，听音位置的实际响应需复测确认。');
    return result;
  }

  function isDesktop(config) {
    const [a, b] = config.channels;
    const fc = config.linkedFreqHz;
    return config.linkCrossover && fc >= 80 && fc <= 110 && a.hpf.freqHz === fc &&
      b.lpf.freqHz === fc && b.hpf.enabled && b.hpf.freqHz >= 20 && b.hpf.freqHz <= 35 &&
      b.hpf.slope === 24;
  }

  function recommend(config, status, targetId = '', sampleRate = 48000) {
    if (targetId && !Object.hasOwn(targets, targetId)) throw new Error('请选择有效的拟合目标。');
    if (!Number.isFinite(sampleRate) || sampleRate < 16000) sampleRate = 48000;
    const copy = JSON.parse(JSON.stringify(config));
    const [a, b] = copy.channels;
    const rows = [];
    const notes = [];
    const result = { config: copy, rows, notes };
    const row = (label, before, after, reason) => rows.push({ label, before, after, reason });
    const delays = [status.recommendedDelayA, status.recommendedDelayB];
    if (!delays.every(x => Number.isFinite(x) && x >= 0 && x <= 150)) {
      throw new Error('延迟超出可调范围，请重新测量。');
    }
    for (const [i, ch] of copy.channels.entries()) {
      const delay = Math.round(delays[i] * 10) / 10;
      row(`${i ? 'B' : 'A'} 延迟`, ch.delayMs.toFixed(1) + ' ms', delay.toFixed(1) + ' ms',
        delay ? '补偿两路声音的到达时间差' : '保持这一路不加延迟');
      ch.delayMs = delay;
    }
    const m = status.measurement;
    if (!m) return result; // Quick measurement only.
    const f = m.bassFreqsHz;
    const fields = [m.speakerA_dB, m.speakerB_dB, m.combined0deg_dB, m.combined180deg_dB];
    const main = m.freqsHz, sub = m.subFreqsHz || main;
    const sorted = v => Array.isArray(v) && v.every((x, i) => Number.isFinite(x) && x > 0 && (!i || x > v[i - 1]));
    if (!sorted(main) || !sorted(sub) || !sorted(f) || f.length < 5 || !Number.isFinite(m.noiseFloorDb) ||
        main.length !== fields[0]?.length || sub.length !== fields[1]?.length ||
        !f.every((x, i) => x === main[i] && x === sub[i]) ||
        !fields.every(v => Array.isArray(v) && v.length >= f.length && v.every(Number.isFinite))) {
      throw new Error('频响数据不完整，请重新测量。');
    }
    const [left, right, normal, inverted] = fields;
    const current = b.lpf.freqHz;
    // Other topologies (e.g. a tweeter split) cannot use a subwoofer target.
    if (!a.hpf.enabled || a.lpf.enabled || !b.lpf.enabled ||
        a.hpf.slope !== 24 || b.lpf.slope !== 24 || current < 60 || current > 140 ||
        a.hpf.freqHz > current || (b.hpf.enabled && b.hpf.freqHz > current * 0.6)) {
      notes.push('当前分频组合仅推荐延迟。要拟合听感目标，请使用主箱和低音炮的 2.1 方案，如「桌面均衡」。');
      return result;
    }
    const floor = Math.max(-80, m.noiseFloorDb + 12);
    const usable = v => v > floor && v < -0.1;
    const overlap = f.map((_, i) => i).filter(i => usable(left[i]) && usable(right[i]) &&
      f[i] >= current / 1.4 && f[i] <= current * 1.4);
    if (overlap.length < 3) {
      notes.push('分频区内有效测点不足，仅推荐延迟。请降低环境噪声后重测。');
      return result;
    }

    function fitIfAvailable() {
      const points = analysisPoints(copy, m, usable, sampleRate);
      if (isDesktop(config) && !bassCoverage(points)) {
        result.canFit = false;
        notes.push('40–90 Hz 的测点不足，暂不重配音色，以免意外削弱低音炮。');
        return null;
      }
      result.canFit = points.length > 0 && a.gainDb > -40 && b.gainDb > -40;
      if (!result.canFit) notes.push('有效频段不足或通道增益过低，暂时无法拟合听感目标。');
      if (result.canFit && targetId) return fitCurve(config, result, points, targets[targetId], sampleRate);
      return null;
    }
    // Only linked complementary filters support the crossover and polarity
    // search. Fit other 2.1 layouts without moving their independent filters.
    if (!copy.linkCrossover || a.hpf.freqHz !== current || copy.linkedFreqHz !== current) {
      notes.push('保留独立分频点和当前极性。');
      return fitIfAvailable() || result;
    }

    // Prefer a well-balanced overlap; retain the current point unless a nearby
    // measured candidate materially improves both speakers' raw level match.
    const diff = i => left[i] - right[i];
    const candidates = overlap.filter(i => f[i] >= 60 && f[i] <= 140 &&
      Math.abs(f[i] - current) <= 20 && (!b.hpf.enabled || f[i] > b.hpf.freqHz * 1.7));
    const score = i => Math.abs(diff(i)) + 0.1 * Math.abs(f[i] - current);
    const best = candidates.sort((i, j) => score(i) - score(j))[0];
    const near = [...overlap].sort((i, j) => Math.abs(f[i] - current) - Math.abs(f[j] - current))[0];
    const keepDesktop = targetId && isDesktop(config);
    const move = !keepDesktop && best !== undefined && score(best) + 1.5 < Math.abs(diff(near));
    const fc = move ? f[best] : current;
    row('联动分频', current + ' Hz', fc + ' Hz', fc === current
      ? (keepDesktop ? '保留桌面方案的联动分频点' : '附近测点的电平差没有明显改善') : '两箱在此处的实测电平更接近');
    copy.linkedFreqHz = a.hpf.freqHz = b.lpf.freqHz = fc;

    const window = overlap.filter(i => f[i] >= fc / 1.34 && f[i] <= fc * 1.34);
    const contrasts = window.filter(i => usable(normal[i]) && usable(inverted[i]))
      .map(i => inverted[i] - normal[i]);
    const advantage = contrasts.length ? median(contrasts) : 0;
    if (contrasts.length >= 3 && Math.abs(advantage) >= 2 &&
        contrasts.filter(x => x * advantage > 0).length >= 0.75 * contrasts.length) {
      const invertB = a.phaseInvert !== (advantage > 0);
      row('B 极性', phase(b.phaseInvert), phase(invertB),
        `分频附近 ${contrasts.length} 个测点，${advantage > 0 ? '反相' : '同相'}时合声高 ${Math.abs(advantage).toFixed(1)} dB（中位数）`);
      b.phaseInvert = invertB;
    } else {
      notes.push('合声对比没有明确优势，保持当前极性。');
    }

    const fit = fitIfAvailable();
    if (fit) return fit;

    // Do not boost a quiet speaker or compensate a deep room null.
    const differences = window.map(i => diff(i) + a.gainDb - b.gainDb);
    if (differences.length >= 3 && Math.max(...differences) - Math.min(...differences) <= 6) {
      const offset = median(differences);
      const louder = offset > 0 ? a : b;
      const cut = Math.min(3, round(Math.abs(offset) / 2, 0.5));
      if (cut >= 1 && Math.min(a.gainDb, b.gainDb) > -40 && Math.abs(offset) <= 8) {
        const baseline = louder === a ? config.channels[0] : config.channels[1];
        const next = baseline.gainDb - cut;
        row(louder === a ? 'A 增益' : 'B 增益', db(louder.gainDb), db(next),
          `计入增益后电平差约 ${Math.abs(offset).toFixed(1)} dB，仅衰减较响的一路`);
        louder.gainDb = next;
      }
    }

    // Only cut local peaks inside each passband. Reuse a matching slot or a
    // disabled slot. Unrelated EQ bands and existing stronger cuts stay intact.
    for (const [ch, values, label] of [[a, left, 'A'], [b, right, 'B']]) {
      const peaks = [];
      for (let i = 1; i < f.length - 1; i++) {
        if (ch === a ? f[i] < fc : f[i] > fc || (b.hpf.enabled && f[i] <= b.hpf.freqHz)) continue;
        const [lo, x, hi] = values.slice(i - 1, i + 2);
        if (![lo, x, hi].every(usable) || x < Math.max(lo, hi) + 0.5) continue;
        const prominence = x - (lo + hi) / 2;
        if (prominence >= 3) peaks.push({ hz: f[i], prominence });
      }
      const used = new Set();
      for (const { hz, prominence } of peaks.sort((x, y) => y.prominence - x.prominence)) {
        let slot = ch.eq.findIndex(e => e.enabled && Math.abs(Math.log2(e.freqHz / hz)) < 0.23);
        if (slot < 0) slot = ch.eq.findIndex(e => !e.enabled);
        if (slot < 0 || used.has(slot)) continue;
        const old = ch.eq[slot];
        const gainDb = -Math.min(4.5, round(prominence * 0.55, 0.5));
        if (old.enabled && old.gainDb <= gainDb) {
          notes.push(`${label} 的 ${hz} Hz 附近已有 ${db(old.gainDb)} 衰减，不再叠加。`);
          continue;
        }
        const next = { enabled: true, freqHz: hz, gainDb, q: 2 };
        row(`${label} 均衡 ${slot + 1}`, eqText(old), eqText(next),
          `${hz} Hz 比两侧测点均值高 ${prominence.toFixed(1)} dB`);
        ch.eq[slot] = next;
        used.add(slot);
      }
    }
    return result;
  }

  function batchPresets(config, status, sampleRate, selections) {
    if (!selections.length) throw new Error('请至少选择一个拟合目标。');
    const seen = new Set();
    return selections.map(({ id, name }) => {
      name = name.trim();
      if (!name || seen.has(name)) throw new Error('请为每套预设填写不同的名称。');
      seen.add(name);
      const { config: fitConfig, fit } = recommend(config, status, id, sampleRate);
      if (!fit) throw new Error('有效测点不足，无法批量拟合。');
      const { channels, linkCrossover, linkedFreqHz } = fitConfig;
      const description = fitDescription(fit, channels);
      return { name, description, channels, linkCrossover, linkedFreqHz };
    });
  }

  function fitDescription(fit, channels) {
    return `${fit.desktop ? '桌面测麦' : '本地测麦'} · ${fit.name} · ${fit.points.length} 个有效测点 · ${channels[1].lpf.freqHz} Hz 低通`;
  }

  function reviewReport(config, report) {
    if (!report || typeof report !== 'object') throw new Error('找不到完整测麦报告，请先测麦。');
    const ids = report.deviceUids;
    if (ids !== undefined && (!Array.isArray(ids) || ids.length !== 2 ||
        ids.some((id, i) => id !== config.deviceUids[i]))) {
      throw new Error('上次测麦使用的输出设备或 A/B 顺序与现在不同，请重新测麦。');
    }
    const status = { recommendedDelayA: report.recommendedDelayA_ms,
      recommendedDelayB: report.recommendedDelayB_ms, measurement: report };
    recommend(config, status); // Same input checks as a fresh sweep.
    return status;
  }

  return { recommend, targets, batchPresets, fitDescription, reviewReport };
})();

if (typeof module !== 'undefined') module.exports = RoomTuning;
