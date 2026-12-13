(() => {
  'use strict';

  // Cross-platform WebView bridge (macOS WKWebView / Windows WebView2 / Browser Preview)
  const Bridge = {
    send(action, payload = {}) {
      const message = { action, payload };
      if (window.webkit && window.webkit.messageHandlers && window.webkit.messageHandlers.audiosplit) {
        window.webkit.messageHandlers.audiosplit.postMessage(message);
        return true;
      }
      if (window.chrome && window.chrome.webview) {
        window.chrome.webview.postMessage(message);
        return true;
      }
      return false;
    }
  };

  // App state synced from native core
  let appState = null;
  let devices = [];
  let telemetry = {
    running: false,
    sampleRate: 48000,
    bufferFrames: 256,
    statusMessage: '准备就绪',
    errorMessage: '',
    inputMeter: { rmsDbL: -90, rmsDbR: -90, peakDbL: -90, peakDbR: -90 },
    outputMeters: [
      { rmsDbL: -90, rmsDbR: -90, peakDbL: -90, peakDbR: -90 },
      { rmsDbL: -90, rmsDbR: -90, peakDbL: -90, peakDbR: -90 }
    ]
  };

  // Frequency mapping helpers (logarithmic 20 Hz - 20 kHz)
  const MIN_FREQ = 20;
  const MAX_FREQ = 20000;
  const LOG_MIN = Math.log10(MIN_FREQ);
  const LOG_MAX = Math.log10(MAX_FREQ);

  function freqToNorm(freq) {
    const f = Math.max(MIN_FREQ, Math.min(MAX_FREQ, freq));
    return (Math.log10(f) - LOG_MIN) / (LOG_MAX - LOG_MIN);
  }

  function normToFreq(norm) {
    const n = Math.max(0, Math.min(1, norm));
    return Math.pow(10, LOG_MIN + n * (LOG_MAX - LOG_MIN));
  }

  function formatFreq(hz) {
    if (hz >= 1000) {
      return (hz / 1000).toFixed(hz >= 10000 ? 1 : 2) + ' kHz';
    }
    return Math.round(hz) + ' Hz';
  }

  function dbToPercent(db) {
    const clamped = Math.max(-60, Math.min(0, db));
    return ((clamped + 60) / 60) * 100;
  }

  // Exact analytical frequency response matching core/biquad.h (BW2 / LR4 / LR8)
  function biquadComplex(sampleRate, freqHz, q, isHighPass, evalFreq) {
    const fc = Math.max(15, Math.min(sampleRate * 0.45, freqHz));
    const w0 = (2 * Math.PI * fc) / sampleRate;
    const cosW0 = Math.cos(w0);
    const sinW0 = Math.sin(w0);
    const alpha = sinW0 / (2 * q);
    const a0 = 1 + alpha;

    let b0, b1, b2;
    if (isHighPass) {
      b0 = ((1 + cosW0) * 0.5) / a0;
      b1 = -(1 + cosW0) / a0;
      b2 = ((1 + cosW0) * 0.5) / a0;
    } else {
      b0 = ((1 - cosW0) * 0.5) / a0;
      b1 = (1 - cosW0) / a0;
      b2 = ((1 - cosW0) * 0.5) / a0;
    }
    const a1 = (-2 * cosW0) / a0;
    const a2 = (1 - alpha) / a0;

    const w = (2 * Math.PI * evalFreq) / sampleRate;
    const cw = Math.cos(w), sw = Math.sin(w);
    const c2w = Math.cos(2 * w), s2w = Math.sin(2 * w);

    const numRe = b0 + b1 * cw + b2 * c2w;
    const numIm = -b1 * sw - b2 * s2w;
    const denRe = 1 + a1 * cw + a2 * c2w;
    const denIm = -a1 * sw - a2 * s2w;
    const denom = denRe * denRe + denIm * denIm + 1e-30;

    return {
      re: (numRe * denRe + numIm * denIm) / denom,
      im: (numIm * denRe - numRe * denIm) / denom
    };
  }

  function cMul(a, b) {
    return { re: a.re * b.re - a.im * b.im, im: a.re * b.im + a.im * b.re };
  }

  function filterComplexResponse(band, isHighPass, sampleRate, evalFreq) {
    if (!band.enabled) return { re: 1, im: 0 };
    if (band.slope === 12) {
      return biquadComplex(sampleRate, band.freqHz, Math.SQRT1_2, isHighPass, evalFreq);
    }
    if (band.slope === 48) {
      const q1 = 0.541196100146197;
      const q2 = 1.3065629648763766;
      const h1 = biquadComplex(sampleRate, band.freqHz, q1, isHighPass, evalFreq);
      const h2 = biquadComplex(sampleRate, band.freqHz, q2, isHighPass, evalFreq);
      const stage = cMul(h1, h2);
      return cMul(stage, stage);
    }
    // 24 dB/oct LR4
    const h = biquadComplex(sampleRate, band.freqHz, Math.SQRT1_2, isHighPass, evalFreq);
    return cMul(h, h);
  }

  function peakingEqComplex(sampleRate, freqHz, gainDb, q, evalFreq) {
    if (Math.abs(gainDb) < 0.01) return { re: 1, im: 0 };
    const fc = Math.max(15, Math.min(sampleRate * 0.45, freqHz));
    const safeQ = Math.max(0.3, Math.min(12, q || 1.8));
    const A = Math.pow(10, gainDb / 40);
    const w0 = (2 * Math.PI * fc) / sampleRate;
    const cosW0 = Math.cos(w0);
    const sinW0 = Math.sin(w0);
    const alpha = sinW0 / (2 * safeQ);
    const a0 = 1 + alpha / A;

    const b0 = (1 + alpha * A) / a0;
    const b1 = (-2 * cosW0) / a0;
    const b2 = (1 - alpha * A) / a0;
    const a1 = (-2 * cosW0) / a0;
    const a2 = (1 - alpha / A) / a0;

    const w = (2 * Math.PI * evalFreq) / sampleRate;
    const cw = Math.cos(w), sw = Math.sin(w);
    const c2w = Math.cos(2 * w), s2w = Math.sin(2 * w);

    const numRe = b0 + b1 * cw + b2 * c2w;
    const numIm = -b1 * sw - b2 * s2w;
    const denRe = 1 + a1 * cw + a2 * c2w;
    const denIm = -a1 * sw - a2 * s2w;
    const denom = denRe * denRe + denIm * denIm + 1e-30;
    return {
      re: (numRe * denRe + numIm * denIm) / denom,
      im: (numIm * denRe - numRe * denIm) / denom
    };
  }

  function channelComplexResponse(ch, sampleRate, evalFreq, anySolo, bypass, abSoloMainPure, chIdx) {
    const audible = abSoloMainPure ? (chIdx === 0) : (ch.enabled && !ch.muted && (!anySolo || ch.solo));
    if (!audible) return { re: 0, im: 0 };
    if (bypass || abSoloMainPure) {
      const gain = ch.gainDb <= -47.5 ? 0 : Math.pow(10, ch.gainDb / 20);
      return { re: gain, im: 0 };
    }

    const hpf = filterComplexResponse(ch.hpf, true, sampleRate, evalFreq);
    const lpf = filterComplexResponse(ch.lpf, false, sampleRate, evalFreq);
    let h = cMul(hpf, lpf);
    if (Array.isArray(ch.eq)) {
      for (const band of ch.eq) {
        if (band && band.enabled) {
          h = cMul(h, peakingEqComplex(sampleRate, band.freqHz, band.gainDb, band.q, evalFreq));
        }
      }
    }
    const gain = (ch.gainDb <= -47.5 ? 0 : Math.pow(10, ch.gainDb / 20)) * (ch.phaseInvert ? -1 : 1);
    h.re *= gain;
    h.im *= gain;
    return h;
  }

  // Push config to native engine immediately
  let pushTimer = null;
  function pushConfig(immediate = false) {
    if (!appState) return;
    drawGraph();
    if (immediate) {
      if (pushTimer) { clearTimeout(pushTimer); pushTimer = null; }
      Bridge.send('updateConfig', appState.config);
    } else if (!pushTimer) {
      pushTimer = setTimeout(() => {
        pushTimer = null;
        Bridge.send('updateConfig', appState.config);
      }, 20);
    }
  }

  // DOM References
  const statusText = document.getElementById('statusText');
  const engineToggleBtn = document.getElementById('engineToggleBtn');
  const engineDot = document.getElementById('engineDot');
  const engineToggleLabel = document.getElementById('engineToggleLabel');
  const bypassBtn = document.getElementById('bypassBtn');
  const abSoloMainBtn = document.getElementById('abSoloMainBtn');
  const quickDelayBtn = document.getElementById('quickDelayBtn');
  const roomMeasureBtn = document.getElementById('roomMeasureBtn');
  const calBanner = document.getElementById('calBanner');
  const calBannerText = document.getElementById('calBannerText');
  const calBannerPct = document.getElementById('calBannerPct');
  const applyCalDelayBtn = document.getElementById('applyCalDelayBtn');
  let lastMeasuredDelay = null;
  const masterGainSlider = document.getElementById('masterGainSlider');
  const masterGainVal = document.getElementById('masterGainVal');
  const testSignalSelect = document.getElementById('testSignalSelect');
  const errorBanner = document.getElementById('errorBanner');
  const errorBannerText = document.getElementById('errorBannerText');
  const dismissErrorBtn = document.getElementById('dismissErrorBtn');
  const presetList = document.getElementById('presetList');
  const presetDesc = document.getElementById('presetDesc');
  const linkCrossoverCheck = document.getElementById('linkCrossoverCheck');
  const swapBandsBtn = document.getElementById('swapBandsBtn');
  const refreshDevicesBtn = document.getElementById('refreshDevicesBtn');
  const channelsGrid = document.getElementById('channelsGrid');
  const freqCanvas = document.getElementById('freqCanvas');
  const legendA = document.getElementById('legendA');
  const legendB = document.getElementById('legendB');

  // Modal helpers
  const modalBackdrop = document.getElementById('modalBackdrop');
  const modalTitle = document.getElementById('modalTitle');
  const modalBody = document.getElementById('modalBody');
  const modalCancelBtn = document.getElementById('modalCancelBtn');
  const modalConfirmBtn = document.getElementById('modalConfirmBtn');
  let modalConfirmHandler = null;

  function openModal(title, bodyHtml, onConfirm, confirmLabel = '确定') {
    modalTitle.textContent = title;
    modalBody.innerHTML = bodyHtml;
    modalConfirmBtn.textContent = confirmLabel;
    modalConfirmHandler = onConfirm;
    modalBackdrop.classList.remove('hidden');
  }

  function closeModal() {
    modalBackdrop.classList.add('hidden');
    modalConfirmHandler = null;
  }

  modalCancelBtn.addEventListener('click', closeModal);
  modalBackdrop.addEventListener('click', (e) => {
    if (e.target === modalBackdrop) closeModal();
  });
  modalConfirmBtn.addEventListener('click', () => {
    if (modalConfirmHandler && modalConfirmHandler() !== false) {
      closeModal();
    }
  });

  function showError(msg) {
    if (!msg) {
      errorBanner.classList.add('hidden');
      return;
    }
    errorBannerText.textContent = msg;
    errorBanner.classList.remove('hidden');
  }

  dismissErrorBtn.addEventListener('click', () => errorBanner.classList.add('hidden'));

  // Detect channel band role for highlight
  function detectChannelRole(ch) {
    if (!ch.hpf.enabled && !ch.lpf.enabled) return 'full';
    if (ch.lpf.enabled && (!ch.hpf.enabled || ch.hpf.freqHz <= 55)) return 'low';
    if (ch.hpf.enabled && !ch.lpf.enabled) return 'high';
    return 'mid';
  }

  function applyRoleShortcut(idx, role) {
    const ch = appState.config.channels[idx];
    if (role === 'full') {
      ch.hpf.enabled = false;
      ch.lpf.enabled = false;
      ch.channelMode = 0; // Stereo
    } else if (role === 'low') {
      ch.hpf.enabled = true;
      ch.hpf.freqHz = 38;
      ch.hpf.slope = 24;
      ch.lpf.enabled = true;
      ch.lpf.freqHz = appState.config.linkCrossover ? appState.config.linkedFreqHz : 125;
      ch.lpf.slope = 24;
      ch.channelMode = 1; // Mono sum for sub
    } else if (role === 'high') {
      ch.hpf.enabled = true;
      ch.hpf.freqHz = appState.config.linkCrossover ? appState.config.linkedFreqHz : 2500;
      ch.hpf.slope = 24;
      ch.lpf.enabled = false;
      ch.channelMode = 0;
    } else if (role === 'mid') {
      ch.hpf.enabled = true;
      ch.hpf.freqHz = 200;
      ch.lpf.enabled = true;
      ch.lpf.freqHz = 2800;
      ch.channelMode = 0;
    }
    renderChannels();
    pushConfig(true);
  }

  function syncLinkedCrossover(newFreq) {
    const f = Math.max(25, Math.min(16000, newFreq));
    appState.config.linkedFreqHz = f;
    appState.config.channels[0].hpf.freqHz = f;
    appState.config.channels[1].lpf.freqHz = f;
  }

  // Perceptual nonlinear volume taper (Stevens loudness law: -9 dB ≈ 50%, -30 dB ≈ 10%, 0 dB = 100%)
  function percentToMasterDb(pct) {
    const p = Math.max(0, Math.min(100, Number(pct) || 0));
    if (p <= 0) return -60.0;
    return Math.max(-60.0, 30.0 * Math.log10(p / 100.0));
  }

  function masterDbToPercent(db) {
    if (db <= -59.5) return 0;
    return Math.max(0, Math.min(100, Math.round(Math.pow(10, db / 30.0) * 100)));
  }

  function updateMasterSliderVisual(pct) {
    const p = Math.max(0, Math.min(100, pct));
    masterGainSlider.style.background = `linear-gradient(90deg, var(--accent-a) 0%, var(--accent-a) ${p}%, #dde3ec ${p}%, #dde3ec 100%)`;
  }

  function formatMasterGain(db) {
    const pct = masterDbToPercent(db);
    if (pct <= 0) return '🔇 静音';
    return `${pct}% (${db.toFixed(1)}dB)`;
  }

  function renderTopbar() {
    if (!appState) return;
    const cfg = appState.config;
    const pct = masterDbToPercent(cfg.masterGainDb);
    masterGainSlider.value = String(pct);
    updateMasterSliderVisual(pct);
    masterGainVal.textContent = formatMasterGain(cfg.masterGainDb);
    testSignalSelect.value = String(cfg.testSignal || 0);
    linkCrossoverCheck.checked = !!cfg.linkCrossover;

    bypassBtn.classList.toggle('active-warn', !!cfg.bypass);
    bypassBtn.textContent = cfg.bypass ? '直通对比中 (已旁路)' : '直通对比';

    if (abSoloMainBtn) {
      abSoloMainBtn.classList.toggle('active-warn', !!cfg.abSoloMainPure);
      abSoloMainBtn.textContent = cfg.abSoloMainPure ? '🎧 纯主箱对比中（点此切回2.1）' : '🎧 纯主箱对比';
    }

    engineToggleBtn.classList.toggle('running', !!telemetry.running);
    engineDot.classList.toggle('on', !!telemetry.running);
    engineToggleLabel.textContent = telemetry.running ? '停止分频引擎' : '启动分频引擎';

    const srK = (telemetry.sampleRate / 1000).toFixed(1);
    const latMs = telemetry.sampleRate > 0 ? ((telemetry.bufferFrames / telemetry.sampleRate) * 1000).toFixed(1) : '0';
    statusText.textContent = telemetry.running
      ? `${telemetry.statusMessage} · ${srK} kHz / ${telemetry.bufferFrames} 帧 (~${latMs} ms)`
      : `${telemetry.statusMessage || '已停止（系统音频直通）'}`;

    if (telemetry.errorMessage) {
      showError(telemetry.errorMessage);
    }
  }

  function renderPresets() {
    if (!appState) return;
    presetList.innerHTML = '';
    let activePreset = null;
    appState.presets.forEach((p) => {
      const isActive = p.id === appState.activePresetId;
      if (isActive) activePreset = p;
      const btn = document.createElement('button');
      btn.className = 'preset-chip' + (isActive ? ' active' : '');
      btn.innerHTML = `<span>${escapeHtml(p.name)}</span>${p.builtin ? '' : '<span class="tag-custom">自定义</span>'}`;
      btn.addEventListener('click', () => {
        Bridge.send('applyPreset', { id: p.id });
      });
      presetList.appendChild(btn);
    });

    presetDesc.textContent = activePreset && activePreset.description
      ? activePreset.description
      : '提示：每个音箱都可独立开关高通/低通滤波，或拖动画布上的分频手柄实时试听。';

    const deleteBtn = document.getElementById('deletePresetBtn');
    const updateBtn = document.getElementById('updatePresetBtn');
    const canDelete = activePreset && !activePreset.builtin;
    deleteBtn.disabled = !canDelete;
    deleteBtn.style.opacity = canDelete ? '1' : '0.45';
    updateBtn.disabled = !activePreset;
  }

  function formatDeviceOption(d) {
    let tag = d.transport || 'Audio';
    if (tag === 'Built-in') tag = '3.5mm / 内置';
    if (tag === 'Bluetooth') tag = '蓝牙 ⚠高延迟';
    const defMark = d.isDefaultOutput ? ' ★默认' : '';
    return `${d.name} [${tag} · ${Math.round(d.sampleRate / 1000)}kHz]${defMark}`;
  }

  function formatGainDisplay(db) {
    if (db <= -47.5) return '静音 (-∞)';
    const pct = Math.round(Math.pow(10, db / 20) * 100);
    const sign = db >= 0 ? '+' : '';
    return `${pct}% (${sign}${db.toFixed(1)} dB)`;
  }

  function resolveChannelColor(ch, idx) {
    const raw = (ch && ch.color ? String(ch.color).toLowerCase() : '');
    if (!raw || raw === '#38bdf8') return idx === 0 ? '#5a82a6' : '#c07b5d';
    if (raw === '#f97316') return '#c07b5d';
    return ch.color;
  }

  function renderChannels() {
    if (!appState) return;
    legendA.textContent = appState.config.channels[0].label || '通道 A · 主音箱';
    legendB.textContent = appState.config.channels[1].label || '通道 B · 低音炮';

    channelsGrid.innerHTML = '';

    appState.config.channels.forEach((ch, idx) => {
      const card = document.createElement('div');
      card.className = 'channel-card';
      card.style.setProperty('--ch-color', resolveChannelColor(ch, idx));

      const role = detectChannelRole(ch);
      const selectedUid = appState.config.deviceUids[idx] || '';
      const selectedDev = devices.find((d) => d.uid === selectedUid);
      const hwVolPct = selectedDev ? Math.round((selectedDev.hardwareVolume ?? 1) * 100) : 100;
      const showHwVol = !!(selectedDev && selectedDev.hasHardwareVolume);
      const lowHwVol = showHwVol && (hwVolPct < 75 || selectedDev.hardwareMuted);

      const devOptions = [
        `<option value="">（未分配输出设备）</option>`,
        ...devices.map(
          (d) =>
            `<option value="${escapeAttr(d.uid)}" ${d.uid === selectedUid ? 'selected' : ''}>${escapeHtml(formatDeviceOption(d))}</option>`
        )
      ].join('');

      const hwVolHtml = showHwVol
        ? `<div class="hw-vol-bar ${lowHwVol ? '' : 'normal'}" data-hwvol-wrap>
             <span class="hw-vol-label">${lowHwVol ? '⚠ 系统口硬件音量偏低' : '系统口硬件音量'}</span>
             <input type="range" min="0" max="100" step="1" data-field="hwVol" value="${hwVolPct}" />
             <span class="hw-vol-pct" data-readout="hwVol">${hwVolPct}%</span>
             <button class="btn btn-sm btn-secondary" data-btn="hwVolFull" title="接有源音箱/低音炮建议设为 100% 满电平输出">100%</button>
           </div>`
        : '';

      card.innerHTML = `
        <div class="channel-top">
          <input type="text" class="channel-title-input" data-field="label" value="${escapeAttr(ch.label)}" title="点击自定义通道名称" />
          <div class="channel-quick-btns">
            <button class="pill-btn ${ch.enabled ? 'active-on' : ''}" data-btn="enabled" title="开启/关闭此音箱输出">ON</button>
            <button class="pill-btn ${ch.muted ? 'active-mute' : ''}" data-btn="muted" title="静音">M</button>
            <button class="pill-btn ${ch.solo ? 'active-solo' : ''}" data-btn="solo" title="独奏试听此音箱">S</button>
            <button class="pill-btn ${ch.phaseInvert ? 'active-phase' : ''}" data-btn="phaseInvert" title="反相 180°（低频抵消时可切换试听）">${ch.phaseInvert ? '180°' : '0°'}</button>
          </div>
        </div>

        <div class="device-row">
          <select data-field="deviceUid">${devOptions}</select>
          <div class="channel-meter" title="输出实时电平">
            <div class="meter-track"><div class="meter-fill" id="outMeter${idx}L"></div></div>
            <div class="meter-track"><div class="meter-fill" id="outMeter${idx}R"></div></div>
          </div>
          <span class="meter-db" id="outMeter${idx}Db">-∞</span>
        </div>
        ${hwVolHtml}

        <!-- Prominent Per-Speaker Independent Volume Control -->
        <div class="volume-hero">
          <div class="volume-hero-top">
            <span class="volume-hero-title">独立音量（可压低主箱 / 推高炮声）</span>
            <div class="volume-hero-right">
              <button class="vol-step-btn" data-vol-delta="-3">-3dB</button>
              <button class="vol-step-btn" data-vol-reset>0dB</button>
              <button class="vol-step-btn" data-vol-delta="3">+3dB</button>
              <span class="volume-hero-val" data-readout="gain">${formatGainDisplay(ch.gainDb)}</span>
            </div>
          </div>
          <input type="range" min="-48" max="24" step="0.5" data-field="gainDb" value="${ch.gainDb}" />
        </div>

        <div class="role-shortcuts">
          <span class="role-label">快捷频段：</span>
          <button class="role-btn ${role === 'full' ? 'current' : ''}" data-role="full">全频发声</button>
          <button class="role-btn ${role === 'low' ? 'current' : ''}" data-role="low">纯低音炮</button>
          <button class="role-btn ${role === 'mid' ? 'current' : ''}" data-role="mid">中频带通</button>
          <button class="role-btn ${role === 'high' ? 'current' : ''}" data-role="high">纯高音</button>
        </div>

        <!-- HPF -->
        <div class="filter-box ${ch.hpf.enabled ? '' : 'disabled'}">
          <div class="filter-row-top">
            <label class="filter-toggle">
              <input type="checkbox" data-filter="hpf" data-prop="enabled" ${ch.hpf.enabled ? 'checked' : ''} />
              高通滤波 HPF（滤除低频，只留高频）
            </label>
            <div class="slope-group">
              <select class="slope-select" data-filter="hpf" data-prop="slope">
                <option value="12" ${ch.hpf.slope === 12 ? 'selected' : ''}>12 dB/oct</option>
                <option value="24" ${ch.hpf.slope === 24 ? 'selected' : ''}>24 dB/oct (LR4)</option>
                <option value="48" ${ch.hpf.slope === 48 ? 'selected' : ''}>48 dB/oct (LR8)</option>
              </select>
              <span class="freq-readout" data-readout="hpf">${formatFreq(ch.hpf.freqHz)}</span>
            </div>
          </div>
          <input type="range" min="0" max="1" step="0.001" data-filter="hpf" data-prop="freqNorm" value="${freqToNorm(ch.hpf.freqHz).toFixed(4)}" />
        </div>

        <!-- LPF -->
        <div class="filter-box ${ch.lpf.enabled ? '' : 'disabled'}">
          <div class="filter-row-top">
            <label class="filter-toggle">
              <input type="checkbox" data-filter="lpf" data-prop="enabled" ${ch.lpf.enabled ? 'checked' : ''} />
              低通滤波 LPF（滤除中高频，只留低频）
            </label>
            <div class="slope-group">
              <select class="slope-select" data-filter="lpf" data-prop="slope">
                <option value="12" ${ch.lpf.slope === 12 ? 'selected' : ''}>12 dB/oct</option>
                <option value="24" ${ch.lpf.slope === 24 ? 'selected' : ''}>24 dB/oct (LR4)</option>
                <option value="48" ${ch.lpf.slope === 48 ? 'selected' : ''}>48 dB/oct (LR8)</option>
              </select>
              <span class="freq-readout" data-readout="lpf">${formatFreq(ch.lpf.freqHz)}</span>
            </div>
          </div>
          <input type="range" min="0" max="1" step="0.001" data-filter="lpf" data-prop="freqNorm" value="${freqToNorm(ch.lpf.freqHz).toFixed(4)}" />
        </div>

        <!-- 3-Band Sculpting EQ (De-Boom / Punch / Tone) -->
        <div class="eq-panel">
          <div class="eq-header">
            <span>3 段质感均衡 EQ（去驻波轰头 / 提鼓点弹性 / 细节微调）</span>
            <span>频点 Hz · 增益 dB</span>
          </div>
          ${(ch.eq || []).map((band, bi) => {
            const labels = ['去轰驻波', '鼓点弹性', '中频微调'];
            const sign = band.gainDb >= 0 ? '+' : '';
            return `
              <div class="eq-row ${band.enabled ? '' : 'off'}" data-eq-row="${bi}">
                <label class="eq-check">
                  <input type="checkbox" data-eq-idx="${bi}" data-eq-prop="enabled" ${band.enabled ? 'checked' : ''} />
                  <span>${labels[bi] || ('EQ ' + (bi + 1))}</span>
                </label>
                <input type="number" class="eq-freq-input" min="20" max="16000" step="5" data-eq-idx="${bi}" data-eq-prop="freqHz" value="${Math.round(band.freqHz)}" title="中心频率 (Hz)" />
                <input type="range" min="-12" max="12" step="0.5" data-eq-idx="${bi}" data-eq-prop="gainDb" value="${band.gainDb}" />
                <span class="eq-gain-val" data-eq-readout="${bi}">${sign}${band.gainDb.toFixed(1)}dB</span>
              </div>
            `;
          }).join('')}
        </div>

        <!-- Delay & Channel Mode -->
        <div class="tune-grid">
          <div class="tune-item">
            <div class="tune-label">
              <span>延迟对齐（精确到 0.1ms，双击归零）</span>
              <span style="display:inline-flex;align-items:center;gap:4px;">
                <button class="vol-step-btn" data-delay-delta="-0.5">-0.5</button>
                <strong data-readout="delay">${ch.delayMs.toFixed(1)} ms</strong>
                <button class="vol-step-btn" data-delay-delta="0.5">+0.5</button>
              </span>
            </div>
            <input type="range" min="0" max="150" step="0.1" data-field="delayMs" value="${ch.delayMs.toFixed(1)}" />
          </div>
          <div class="tune-item">
            <div class="tune-label">
              <span>声道混音（低音炮推荐单声道）</span>
            </div>
            <select data-field="channelMode">
              <option value="0" ${ch.channelMode === 0 ? 'selected' : ''}>立体声 (Stereo)</option>
              <option value="1" ${ch.channelMode === 1 ? 'selected' : ''}>单声道合并 (L+R Mono)</option>
              <option value="2" ${ch.channelMode === 2 ? 'selected' : ''}>仅左声道 (Left)</option>
              <option value="3" ${ch.channelMode === 3 ? 'selected' : ''}>仅右声道 (Right)</option>
            </select>
          </div>
        </div>
      `;

      // Wire events for this card
      card.querySelector('[data-field="label"]').addEventListener('change', (e) => {
        ch.label = e.target.value.trim() || (idx === 0 ? '音箱 A' : '音箱 B');
        legendA.textContent = appState.config.channels[0].label;
        legendB.textContent = appState.config.channels[1].label;
        pushConfig(true);
      });

      card.querySelectorAll('[data-btn]').forEach((btn) => {
        btn.addEventListener('click', () => {
          const prop = btn.dataset.btn;
          ch[prop] = !ch[prop];
          renderChannels();
          pushConfig(true);
        });
      });

      card.querySelector('[data-field="deviceUid"]').addEventListener('change', (e) => {
        appState.config.deviceUids[idx] = e.target.value;
        Bridge.send('setDevices', { deviceUids: appState.config.deviceUids });
      });

      const hwSlider = card.querySelector('[data-field="hwVol"]');
      const hwReadout = card.querySelector('[data-readout="hwVol"]');
      const hwFullBtn = card.querySelector('[data-btn="hwVolFull"]');
      const hwWrap = card.querySelector('[data-hwvol-wrap]');
      if (hwSlider && selectedDev) {
        const applyHwVol = (pct) => {
          const scalar = Math.max(0, Math.min(1, pct / 100));
          selectedDev.hardwareVolume = scalar;
          selectedDev.hardwareMuted = false;
          hwSlider.value = String(pct);
          if (hwReadout) hwReadout.textContent = pct + '%';
          if (hwWrap) {
            hwWrap.classList.toggle('normal', pct >= 75);
            const lbl = hwWrap.querySelector('.hw-vol-label');
            if (lbl) lbl.textContent = pct < 75 ? '⚠ 系统口硬件音量偏低' : '系统口硬件音量';
          }
          Bridge.send('setDeviceVolume', { uid: selectedDev.uid, volume: scalar });
        };
        hwSlider.addEventListener('input', () => applyHwVol(Number(hwSlider.value)));
        if (hwFullBtn) hwFullBtn.addEventListener('click', () => applyHwVol(100));
      }

      card.querySelectorAll('[data-role]').forEach((btn) => {
        btn.addEventListener('click', () => applyRoleShortcut(idx, btn.dataset.role));
      });

      // Filter checkboxes & slopes
      card.querySelectorAll('[data-filter]').forEach((el) => {
        const bandName = el.dataset.filter; // 'hpf' or 'lpf'
        const prop = el.dataset.prop;
        if (prop === 'enabled') {
          el.addEventListener('change', () => {
            ch[bandName].enabled = el.checked;
            renderChannels();
            pushConfig(true);
          });
        } else if (prop === 'slope') {
          el.addEventListener('change', () => {
            ch[bandName].slope = Number(el.value);
            if (appState.config.linkCrossover && ((idx === 0 && bandName === 'hpf') || (idx === 1 && bandName === 'lpf'))) {
              appState.config.channels[0].hpf.slope = ch[bandName].slope;
              appState.config.channels[1].lpf.slope = ch[bandName].slope;
              renderChannels();
            }
            pushConfig(true);
          });
        } else if (prop === 'freqNorm') {
          el.addEventListener('input', () => {
            const hz = Math.round(normToFreq(Number(el.value)));
            ch[bandName].freqHz = hz;
            if (appState.config.linkCrossover && ((idx === 0 && bandName === 'hpf') || (idx === 1 && bandName === 'lpf'))) {
              syncLinkedCrossover(hz);
              updateFilterSliderReadouts();
            } else {
              card.querySelector(`[data-readout="${bandName}"]`).textContent = formatFreq(hz);
            }
            pushConfig(false);
          });
        }
      });

      // Independent Volume slider & quick -3dB / 0dB / +3dB buttons
      const gainSlider = card.querySelector('[data-field="gainDb"]');
      const gainReadout = card.querySelector('[data-readout="gain"]');
      const setGain = (val, immediate) => {
        const clamped = Math.max(-48, Math.min(24, Math.round(val * 2) / 2));
        ch.gainDb = clamped;
        gainSlider.value = String(clamped);
        gainReadout.textContent = formatGainDisplay(clamped);
        pushConfig(immediate);
      };
      gainSlider.addEventListener('input', () => setGain(Number(gainSlider.value), false));
      card.querySelectorAll('[data-vol-delta]').forEach((b) => {
        b.addEventListener('click', () => setGain(ch.gainDb + Number(b.dataset.volDelta), true));
      });
      const resetVolBtn = card.querySelector('[data-vol-reset]');
      if (resetVolBtn) resetVolBtn.addEventListener('click', () => setGain(0, true));

      const delaySlider = card.querySelector('[data-field="delayMs"]');
      const delayReadout = card.querySelector('[data-readout="delay"]');
      const setDelay = (val, immediate) => {
        const clamped = Math.max(0, Math.min(150, Math.round(val * 10) / 10));
        ch.delayMs = clamped;
        delaySlider.value = clamped.toFixed(1);
        delayReadout.textContent = clamped.toFixed(1) + ' ms';
        pushConfig(immediate);
      };
      delaySlider.addEventListener('input', () => setDelay(Number(delaySlider.value), false));
      delayReadout.addEventListener('dblclick', () => setDelay(0, true));
      card.querySelectorAll('[data-delay-delta]').forEach((b) => {
        b.addEventListener('click', () => setDelay(ch.delayMs + Number(b.dataset.delayDelta), true));
      });

      card.querySelector('[data-field="channelMode"]').addEventListener('change', (e) => {
        ch.channelMode = Number(e.target.value);
        pushConfig(true);
      });

      // Wire 3-Band EQ events
      if (!Array.isArray(ch.eq)) {
        ch.eq = [
          { enabled: false, freqHz: 60, gainDb: 0, q: 2.0 },
          { enabled: false, freqHz: 105, gainDb: 0, q: 1.4 },
          { enabled: false, freqHz: 250, gainDb: 0, q: 1.2 }
        ];
      }
      card.querySelectorAll('[data-eq-idx]').forEach((el) => {
        const bi = Number(el.dataset.eqIdx);
        const prop = el.dataset.eqProp;
        if (prop === 'enabled') {
          el.addEventListener('change', () => {
            ch.eq[bi].enabled = el.checked;
            const row = card.querySelector(`[data-eq-row="${bi}"]`);
            if (row) row.classList.toggle('off', !el.checked);
            pushConfig(true);
          });
        } else if (prop === 'freqHz') {
          el.addEventListener('change', () => {
            ch.eq[bi].freqHz = Math.max(20, Math.min(16000, Number(el.value) || 60));
            el.value = String(Math.round(ch.eq[bi].freqHz));
            pushConfig(true);
          });
        } else if (prop === 'gainDb') {
          el.addEventListener('input', () => {
            ch.eq[bi].gainDb = Number(el.value);
            if (!ch.eq[bi].enabled && Math.abs(ch.eq[bi].gainDb) >= 0.5) {
              ch.eq[bi].enabled = true;
              const chk = card.querySelector(`[data-eq-idx="${bi}"][data-eq-prop="enabled"]`);
              if (chk) chk.checked = true;
              const row = card.querySelector(`[data-eq-row="${bi}"]`);
              if (row) row.classList.remove('off');
            }
            const ro = card.querySelector(`[data-eq-readout="${bi}"]`);
            if (ro) ro.textContent = (ch.eq[bi].gainDb >= 0 ? '+' : '') + ch.eq[bi].gainDb.toFixed(1) + 'dB';
            pushConfig(false);
          });
        }
      });

      channelsGrid.appendChild(card);
    });
  }

  function updateFilterSliderReadouts() {
    const cards = channelsGrid.querySelectorAll('.channel-card');
    appState.config.channels.forEach((ch, idx) => {
      const card = cards[idx];
      if (!card) return;
      ['hpf', 'lpf'].forEach((b) => {
        const ro = card.querySelector(`[data-readout="${b}"]`);
        const sl = card.querySelector(`[data-filter="${b}"][data-prop="freqNorm"]`);
        if (ro) ro.textContent = formatFreq(ch[b].freqHz);
        if (sl) sl.value = freqToNorm(ch[b].freqHz).toFixed(4);
      });
    });
  }

  // Interactive Canvas Frequency Response Graph
  const PAD = { left: 42, right: 16, top: 16, bottom: 26 };
  const DB_MIN = -36;
  const DB_MAX = 12;
  let dragTarget = null; // { chIdx, band } or { linked: true }
  let handleHitboxes = [];

  function dbToY(db, h) {
    const plotH = h - PAD.top - PAD.bottom;
    const clamped = Math.max(DB_MIN, Math.min(DB_MAX, db));
    const norm = (clamped - DB_MIN) / (DB_MAX - DB_MIN);
    return PAD.top + (1 - norm) * plotH;
  }

  function freqToX(hz, w) {
    const plotW = w - PAD.left - PAD.right;
    return PAD.left + freqToNorm(hz) * plotW;
  }

  function xToFreq(x, w) {
    const plotW = w - PAD.left - PAD.right;
    return normToFreq((x - PAD.left) / plotW);
  }

  function drawGraph() {
    if (!appState || !freqCanvas) return;
    const rect = freqCanvas.getBoundingClientRect();
    if (rect.width === 0 || rect.height === 0) return;

    const dpr = window.devicePixelRatio || 1;
    const w = rect.width;
    const h = rect.height;
    if (freqCanvas.width !== Math.round(w * dpr) || freqCanvas.height !== Math.round(h * dpr)) {
      freqCanvas.width = Math.round(w * dpr);
      freqCanvas.height = Math.round(h * dpr);
    }

    const ctx = freqCanvas.getContext('2d');
    ctx.save();
    ctx.scale(dpr, dpr);
    ctx.clearRect(0, 0, w, h);

    // Background grid
    const freqTicks = [20, 30, 50, 80, 100, 200, 500, 1000, 2000, 5000, 10000, 20000];
    const dbTicks = [12, 6, 0, -6, -12, -24, -36];

    ctx.lineWidth = 1;
    ctx.font = '10.5px -apple-system, BlinkMacSystemFont, sans-serif';

    // Horizontal dB lines
    dbTicks.forEach((db) => {
      const y = Math.round(dbToY(db, h)) + 0.5;
      ctx.strokeStyle = db === 0 ? 'rgba(30,41,59,0.22)' : 'rgba(30,41,59,0.075)';
      ctx.beginPath();
      ctx.moveTo(PAD.left, y);
      ctx.lineTo(w - PAD.right, y);
      ctx.stroke();

      ctx.fillStyle = db === 0 ? '#475569' : '#8d99a8';
      ctx.textAlign = 'right';
      ctx.textBaseline = 'middle';
      ctx.fillText((db > 0 ? '+' : '') + db + 'dB', PAD.left - 6, y);
    });

    // Vertical frequency lines
    freqTicks.forEach((f) => {
      const x = Math.round(freqToX(f, w)) + 0.5;
      ctx.strokeStyle = 'rgba(30,41,59,0.07)';
      ctx.beginPath();
      ctx.moveTo(x, PAD.top);
      ctx.lineTo(x, h - PAD.bottom);
      ctx.stroke();

      ctx.fillStyle = '#8d99a8';
      ctx.textAlign = 'center';
      ctx.textBaseline = 'top';
      ctx.fillText(f >= 1000 ? f / 1000 + 'k' : String(f), x, h - PAD.bottom + 6);
    });

    const sr = telemetry.sampleRate || 48000;
    const cfg = appState.config;
    const anySolo = cfg.channels[0].solo || cfg.channels[1].solo;
    const samples = 240;
    const plotW = w - PAD.left - PAD.right;
    const baseY = dbToY(DB_MIN, h);

    const pointsA = [];
    const pointsB = [];
    const pointsSum = [];

    for (let i = 0; i <= samples; i++) {
      const norm = i / samples;
      const f = normToFreq(norm);
      const x = PAD.left + norm * plotW;

      const hA = channelComplexResponse(cfg.channels[0], sr, f, anySolo, cfg.bypass, cfg.abSoloMainPure, 0);
      const hB = channelComplexResponse(cfg.channels[1], sr, f, anySolo, cfg.bypass, cfg.abSoloMainPure, 1);
      const hSum = { re: hA.re + hB.re, im: hA.im + hB.im };

      const dbA = 20 * Math.log10(Math.hypot(hA.re, hA.im) + 1e-6);
      const dbB = 20 * Math.log10(Math.hypot(hB.re, hB.im) + 1e-6);
      const dbSum = 20 * Math.log10(Math.hypot(hSum.re, hSum.im) + 1e-6);

      pointsA.push({ x, y: dbToY(dbA, h) });
      pointsB.push({ x, y: dbToY(dbB, h) });
      pointsSum.push({ x, y: dbToY(dbSum, h) });
    }

    const drawCurve = (pts, strokeColor, fillColor) => {
      ctx.beginPath();
      ctx.moveTo(pts[0].x, baseY);
      pts.forEach((p) => ctx.lineTo(p.x, p.y));
      ctx.lineTo(pts[pts.length - 1].x, baseY);
      ctx.closePath();
      ctx.fillStyle = fillColor;
      ctx.fill();

      ctx.beginPath();
      pts.forEach((p, i) => (i === 0 ? ctx.moveTo(p.x, p.y) : ctx.lineTo(p.x, p.y)));
      ctx.strokeStyle = strokeColor;
      ctx.lineWidth = 2.2;
      ctx.stroke();
    };

    const colA = resolveChannelColor(cfg.channels[0], 0);
    const colB = resolveChannelColor(cfg.channels[1], 1);
    drawCurve(pointsA, colA, 'rgba(130, 168, 198, 0.22)');
    drawCurve(pointsB, colB, 'rgba(198, 134, 105, 0.20)');

    // Combined sum dashed curve
    ctx.save();
    ctx.setLineDash([5, 4]);
    ctx.beginPath();
    pointsSum.forEach((p, i) => (i === 0 ? ctx.moveTo(p.x, p.y) : ctx.lineTo(p.x, p.y)));
    ctx.strokeStyle = 'rgba(30, 36, 48, 0.55)';
    ctx.lineWidth = 1.5;
    ctx.stroke();
    ctx.restore();

    // Draggable crossover handles
    handleHitboxes = [];
    if (cfg.abSoloMainPure) {
      ctx.save();
      ctx.fillStyle = 'rgba(90, 130, 166, 0.10)';
      ctx.fillRect(PAD.left, PAD.top, plotW, h - PAD.top - PAD.bottom);
      ctx.fillStyle = '#365978';
      ctx.font = 'bold 12.5px -apple-system, BlinkMacSystemFont, "PingFang SC", sans-serif';
      ctx.textAlign = 'center';
      ctx.textBaseline = 'middle';
      ctx.fillText('🎧 等响度 AB 对比中：仅通道 A 主音箱原声发声（通道 B 已静音）— 再点顶部按钮切回 2.1', PAD.left + plotW / 2, PAD.top + 22);
      ctx.restore();
    } else if (cfg.bypass) {
      ctx.save();
      ctx.fillStyle = 'rgba(192, 123, 93, 0.10)';
      ctx.fillRect(PAD.left, PAD.top, plotW, h - PAD.top - PAD.bottom);
      ctx.fillStyle = '#9a5a3e';
      ctx.font = 'bold 12.5px -apple-system, BlinkMacSystemFont, "PingFang SC", sans-serif';
      ctx.textAlign = 'center';
      ctx.textBaseline = 'middle';
      ctx.fillText('⚡ 当前处于「直通对比」模式（滤波器已暂停）— 点击右上角关闭直通恢复分频', PAD.left + plotW / 2, PAD.top + 22);
      ctx.restore();
    } else {
      if (cfg.linkCrossover && (cfg.channels[0].hpf.enabled || cfg.channels[1].lpf.enabled)) {
        const x = freqToX(cfg.linkedFreqHz, w);
        const y = dbToY(0, h);
        drawHandle(ctx, x, y, '#232936', `分频 ${formatFreq(cfg.linkedFreqHz)}`, h);
        handleHitboxes.push({ x, y, r: 12, linked: true });
      } else {
        cfg.channels.forEach((ch, idx) => {
          const col = resolveChannelColor(ch, idx);
          ['hpf', 'lpf'].forEach((b) => {
            if (!ch[b].enabled) return;
            const x = freqToX(ch[b].freqHz, w);
            const y = dbToY(ch.gainDb - (ch[b].slope === 12 ? 3 : 6), h);
            const tag = `${idx === 0 ? 'A' : 'B'} ${b.toUpperCase()} ${formatFreq(ch[b].freqHz)}`;
            drawHandle(ctx, x, y, col, tag, h);
            handleHitboxes.push({ x, y, r: 11, chIdx: idx, band: b });
          });
        });
      }
    }

    ctx.restore();
  }

  function drawHandle(ctx, x, y, color, label, canvasH) {
    ctx.save();
    ctx.strokeStyle = color;
    ctx.globalAlpha = 0.28;
    ctx.lineWidth = 1;
    ctx.beginPath();
    ctx.moveTo(x, PAD.top);
    ctx.lineTo(x, canvasH - PAD.bottom);
    ctx.stroke();

    ctx.globalAlpha = 1;
    ctx.beginPath();
    ctx.arc(x, y, 6.5, 0, Math.PI * 2);
    ctx.fillStyle = '#ffffff';
    ctx.fill();
    ctx.lineWidth = 2.4;
    ctx.strokeStyle = color;
    ctx.stroke();

    ctx.font = 'bold 10.5px -apple-system, BlinkMacSystemFont, sans-serif';
    const textW = ctx.measureText(label).width + 12;
    const bx = Math.min(Math.max(x - textW / 2, PAD.left + 2), freqCanvas.getBoundingClientRect().width - PAD.right - textW - 2);
    const by = Math.max(PAD.top + 2, y - 25);
    ctx.fillStyle = 'rgba(255, 255, 255, 0.94)';
    ctx.strokeStyle = color;
    ctx.lineWidth = 1.2;
    ctx.beginPath();
    ctx.roundRect(bx, by, textW, 19, 6);
    ctx.fill();
    ctx.stroke();

    ctx.fillStyle = '#1e2430';
    ctx.textAlign = 'center';
    ctx.textBaseline = 'middle';
    ctx.fillText(label, bx + textW / 2, by + 10);
    ctx.restore();
  }

  // Canvas pointer drag interactions
  freqCanvas.addEventListener('pointerdown', (e) => {
    const rect = freqCanvas.getBoundingClientRect();
    const mx = e.clientX - rect.left;
    const my = e.clientY - rect.top;
    for (const hb of handleHitboxes) {
      if (Math.hypot(mx - hb.x, my - hb.y) <= hb.r + 5) {
        dragTarget = hb;
        freqCanvas.setPointerCapture(e.pointerId);
        return;
      }
    }
  });

  freqCanvas.addEventListener('pointermove', (e) => {
    const rect = freqCanvas.getBoundingClientRect();
    const mx = e.clientX - rect.left;
    const my = e.clientY - rect.top;

    if (!dragTarget) {
      const hovered = handleHitboxes.some((hb) => Math.hypot(mx - hb.x, my - hb.y) <= hb.r + 5);
      freqCanvas.style.cursor = hovered ? 'ew-resize' : 'default';
      return;
    }

    const hz = Math.round(Math.max(20, Math.min(18000, xToFreq(mx, rect.width))));
    if (dragTarget.linked) {
      syncLinkedCrossover(hz);
    } else {
      appState.config.channels[dragTarget.chIdx][dragTarget.band].freqHz = hz;
    }
    updateFilterSliderReadouts();
    pushConfig(false);
  });

  freqCanvas.addEventListener('pointerup', () => {
    if (dragTarget) {
      dragTarget = null;
      pushConfig(true);
    }
  });

  window.addEventListener('resize', drawGraph);

  // Global control events
  engineToggleBtn.addEventListener('click', () => {
    showError('');
    Bridge.send(telemetry.running ? 'stopEngine' : 'startEngine');
  });

  bypassBtn.addEventListener('click', () => {
    if (!appState) return;
    appState.config.bypass = !appState.config.bypass;
    if (appState.config.bypass) appState.config.abSoloMainPure = false;
    renderTopbar();
    pushConfig(true);
  });

  if (abSoloMainBtn) {
    abSoloMainBtn.addEventListener('click', () => {
      if (!appState) return;
      appState.config.abSoloMainPure = !appState.config.abSoloMainPure;
      if (appState.config.abSoloMainPure) appState.config.bypass = false;
      renderTopbar();
      pushConfig(true);
    });
  }

  if (quickDelayBtn) {
    quickDelayBtn.addEventListener('click', () => {
      calBanner.classList.remove('hidden');
      calBannerText.textContent = '正在进行 2 秒极速延迟对齐，请暂停音乐保持安静...';
      calBannerPct.textContent = '0%';
      if (applyCalDelayBtn) applyCalDelayBtn.classList.add('hidden');
      quickDelayBtn.disabled = true;
      if (roomMeasureBtn) roomMeasureBtn.disabled = true;
      Bridge.send('startQuickDelay');
    });
  }

  if (roomMeasureBtn) {
    roomMeasureBtn.addEventListener('click', () => {
      calBanner.classList.remove('hidden');
      calBannerText.textContent = '准备启动完整声学测量，请暂停音乐并保持安静...';
      calBannerPct.textContent = '0%';
      if (applyCalDelayBtn) applyCalDelayBtn.classList.add('hidden');
      roomMeasureBtn.disabled = true;
      if (quickDelayBtn) quickDelayBtn.disabled = true;
      Bridge.send('startRoomMeasure');
    });
  }

  if (applyCalDelayBtn) {
    applyCalDelayBtn.addEventListener('click', () => {
      if (!appState || !lastMeasuredDelay) return;
      appState.config.channels[0].delayMs = Math.round(lastMeasuredDelay.a * 10) / 10;
      appState.config.channels[1].delayMs = Math.round(lastMeasuredDelay.b * 10) / 10;
      renderChannels();
      pushConfig(true);
      calBannerText.textContent = `已精确应用实测延迟：音箱 A ${appState.config.channels[0].delayMs.toFixed(1)} ms / 音箱 B ${appState.config.channels[1].delayMs.toFixed(1)} ms（如需写入当前预设，点一下「覆盖当前预设」即可）`;
    });
  }

  let lastNonZeroMasterDb = 0;
  masterGainSlider.addEventListener('input', () => {
    if (!appState) return;
    const pct = Number(masterGainSlider.value);
    const db = percentToMasterDb(pct);
    appState.config.masterGainDb = db;
    if (db > -59.5) lastNonZeroMasterDb = db;
    updateMasterSliderVisual(pct);
    masterGainVal.textContent = formatMasterGain(db);
    pushConfig(false);
  });

  masterGainVal.addEventListener('click', () => {
    if (!appState) return;
    if (appState.config.masterGainDb > -59.5) {
      lastNonZeroMasterDb = appState.config.masterGainDb;
      appState.config.masterGainDb = -60;
    } else {
      appState.config.masterGainDb = lastNonZeroMasterDb;
    }
    const pct = masterDbToPercent(appState.config.masterGainDb);
    masterGainSlider.value = String(pct);
    updateMasterSliderVisual(pct);
    masterGainVal.textContent = formatMasterGain(appState.config.masterGainDb);
    pushConfig(true);
  });

  testSignalSelect.addEventListener('change', () => {
    if (!appState) return;
    appState.config.testSignal = Number(testSignalSelect.value);
    pushConfig(true);
  });

  linkCrossoverCheck.addEventListener('change', () => {
    if (!appState) return;
    appState.config.linkCrossover = linkCrossoverCheck.checked;
    if (appState.config.linkCrossover) {
      const freq = appState.config.channels[1].lpf.enabled
        ? appState.config.channels[1].lpf.freqHz
        : appState.config.channels[0].hpf.freqHz;
      appState.config.channels[0].hpf.enabled = true;
      appState.config.channels[1].lpf.enabled = true;
      syncLinkedCrossover(freq);
      renderChannels();
    }
    pushConfig(true);
  });

  swapBandsBtn.addEventListener('click', () => {
    if (!appState) return;
    const a = appState.config.channels[0];
    const b = appState.config.channels[1];
    const keys = ['hpf', 'lpf', 'eq', 'gainDb', 'phaseInvert', 'delayMs', 'channelMode'];
    keys.forEach((k) => {
      const tmp = JSON.parse(JSON.stringify(a[k]));
      a[k] = JSON.parse(JSON.stringify(b[k]));
      b[k] = tmp;
    });
    appState.config.linkCrossover = false;
    renderTopbar();
    renderChannels();
    pushConfig(true);
  });

  refreshDevicesBtn.addEventListener('click', () => Bridge.send('refreshDevices'));

  // Preset actions
  document.getElementById('saveNewPresetBtn').addEventListener('click', () => {
    openModal(
      '另存为新预设',
      `<div class="modal-field">
         <label>预设名称</label>
         <input type="text" id="newPresetName" placeholder="例如：深夜轻低音 / 电影震撼低音炮" />
       </div>
       <div class="modal-field">
         <label>备注说明（可选）</label>
         <input type="text" id="newPresetDesc" placeholder="描述两个音箱的频段分工..." />
       </div>`,
      () => {
        const name = document.getElementById('newPresetName').value.trim();
        const desc = document.getElementById('newPresetDesc').value.trim();
        if (!name) return false;
        Bridge.send('savePreset', { name, description: desc, overwriteCurrent: false });
        return true;
      },
      '保存预设'
    );
    setTimeout(() => document.getElementById('newPresetName')?.focus(), 50);
  });

  document.getElementById('updatePresetBtn').addEventListener('click', () => {
    if (!appState) return;
    const cur = appState.presets.find((p) => p.id === appState.activePresetId);
    if (!cur) return;
    Bridge.send('savePreset', { id: cur.id, name: cur.name, description: cur.description, overwriteCurrent: true });
  });

  document.getElementById('deletePresetBtn').addEventListener('click', () => {
    if (!appState) return;
    const cur = appState.presets.find((p) => p.id === appState.activePresetId);
    if (!cur || cur.builtin) return;
    Bridge.send('deletePreset', { id: cur.id });
  });

  document.getElementById('exportPresetsBtn').addEventListener('click', () => {
    if (!appState) return;
    const payload = JSON.stringify({ presets: appState.presets }, null, 2);
    openModal(
      '导出预设 JSON（macOS / Windows 通用）',
      `<div class="modal-field">
         <label>复制下面内容保存为 .json 文件，移植到 Windows 后可直接导入：</label>
         <textarea id="exportJsonArea" readonly>${escapeHtml(payload)}</textarea>
       </div>`,
      () => {
        const ta = document.getElementById('exportJsonArea');
        ta.select();
        document.execCommand('copy');
        return true;
      },
      '一键复制'
    );
  });

  document.getElementById('importPresetsBtn').addEventListener('click', () => {
    openModal(
      '导入预设 JSON',
      `<div class="modal-field">
         <label>粘贴之前导出的预设 JSON（或单个预设对象）：</label>
         <textarea id="importJsonArea" placeholder='{"presets": [...]}'></textarea>
       </div>`,
      () => {
        const raw = document.getElementById('importJsonArea').value.trim();
        if (!raw) return false;
        try {
          const parsed = JSON.parse(raw);
          const list = Array.isArray(parsed.presets) ? parsed.presets : [parsed];
          list.forEach((p) => {
            if (p && p.name && Array.isArray(p.channels)) {
              Bridge.send('importPreset', p);
            }
          });
          return true;
        } catch (err) {
          showError('JSON 格式解析失败：' + err.message);
          return false;
        }
      },
      '导入'
    );
  });

  // Live meters updater (called at ~20fps from native)
  function fmtDb(db) {
    if (db <= -65) return '-∞';
    return Math.round(db) + 'dB';
  }

  function updateMeters(t) {
    const inL = document.getElementById('inMeterL');
    const inR = document.getElementById('inMeterR');
    const inDb = document.getElementById('inMeterDb');
    if (inL) inL.style.width = dbToPercent(t.inputMeter.rmsDbL) + '%';
    if (inR) inR.style.width = dbToPercent(t.inputMeter.rmsDbR) + '%';
    if (inDb) inDb.textContent = fmtDb(Math.max(t.inputMeter.rmsDbL, t.inputMeter.rmsDbR));

    for (let i = 0; i < 2; i++) {
      const m = t.outputMeters[i];
      if (!m) continue;
      const elL = document.getElementById(`outMeter${i}L`);
      const elR = document.getElementById(`outMeter${i}R`);
      const elDb = document.getElementById(`outMeter${i}Db`);
      if (elL) elL.style.width = dbToPercent(m.rmsDbL) + '%';
      if (elR) elR.style.width = dbToPercent(m.rmsDbR) + '%';
      if (elDb) elDb.textContent = fmtDb(Math.max(m.rmsDbL, m.rmsDbR));
    }
  }

  function escapeHtml(s) {
    return String(s ?? '')
      .replace(/&/g, '&amp;')
      .replace(/</g, '&lt;')
      .replace(/>/g, '&gt;');
  }

  function escapeAttr(s) {
    return escapeHtml(s).replace(/"/g, '&quot;');
  }

  // Native -> Web entrypoints
  window.__onAudioSplitSnapshot = (snapshot) => {
    appState = snapshot.state;
    if (appState.config.masterGainDb > -59.5) lastNonZeroMasterDb = appState.config.masterGainDb;
    devices = snapshot.devices || [];
    telemetry = snapshot.telemetry || telemetry;
    renderTopbar();
    renderPresets();
    renderChannels();
    drawGraph();
    updateMeters(telemetry);
  };

  // Don't rebuild the channel controls while the volume keys are held.
  window.__onAudioSplitVolume = (db) => {
    if (!appState || !Number.isFinite(db)) return;
    appState.config.masterGainDb = db;
    if (db > -59.5) lastNonZeroMasterDb = db;
    const pct = masterDbToPercent(db);
    masterGainSlider.value = String(pct);
    updateMasterSliderVisual(pct);
    masterGainVal.textContent = formatMasterGain(db);
  };

  window.__onAudioSplitTelemetry = (t) => {
    const runningChanged = telemetry.running !== t.running || telemetry.errorMessage !== t.errorMessage ||
      telemetry.statusMessage !== t.statusMessage;
    telemetry = t;
    updateMeters(t);
    if (runningChanged) {
      renderTopbar();
    }
  };

  window.__onAudioSplitCalibration = (status) => {
    if (!calBanner) return;
    calBanner.classList.remove('hidden');
    calBannerText.textContent = status.message || '';
    calBannerPct.textContent = (status.percent ?? 0) + '%';
    if (quickDelayBtn) {
      quickDelayBtn.disabled = !!status.running;
      quickDelayBtn.textContent = status.running ? '⚡ 对齐中...' : '⚡ 2秒对延迟';
    }
    if (roomMeasureBtn) {
      roomMeasureBtn.disabled = !!status.running;
      roomMeasureBtn.textContent = status.running ? '🎙 测量中...' : '🎙 完整测麦';
    }
    calBanner.classList.remove('cal-info', 'cal-ok', 'cal-err');
    if (status.done && !status.ok) {
      calBanner.classList.add('cal-err');
      if (applyCalDelayBtn) applyCalDelayBtn.classList.add('hidden');
    } else if (status.done && status.ok) {
      calBanner.classList.add('cal-ok');
      if (typeof status.recommendedDelayA === 'number' && typeof status.recommendedDelayB === 'number') {
        lastMeasuredDelay = { a: status.recommendedDelayA, b: status.recommendedDelayB };
        if (status.autoApply && appState) {
          appState.config.channels[0].delayMs = Math.round(status.recommendedDelayA * 10) / 10;
          appState.config.channels[1].delayMs = Math.round(status.recommendedDelayB * 10) / 10;
          renderChannels();
          pushConfig(true);
          if (applyCalDelayBtn) applyCalDelayBtn.classList.add('hidden');
        } else if (applyCalDelayBtn) {
          applyCalDelayBtn.textContent = `一键应用 (${status.recommendedDelayB > 0 ? '通道 B ' + status.recommendedDelayB.toFixed(1) : '通道 A ' + status.recommendedDelayA.toFixed(1)} ms)`;
          applyCalDelayBtn.classList.remove('hidden');
        }
      }
    } else {
      calBanner.classList.add('cal-info');
      if (applyCalDelayBtn) applyCalDelayBtn.classList.add('hidden');
    }
  };

  // Boot handshake
  if (!Bridge.send('ready')) {
    // Standalone browser fallback preview
    statusText.textContent = '浏览器预览模式（未连接原生音频引擎）';
  }
})();
