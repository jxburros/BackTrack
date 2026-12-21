// The page the BackTrack binaries serve. The server sets data-app and data-theme on <html>;
// the look and its rules are in design/AGENT-SPEC.md.
(() => {
  const html = document.documentElement;
  const app = html.dataset.app || '';
  const $ = (id) => document.getElementById(id);
  const NAMES = ['C', 'C#', 'D', 'Eb', 'E', 'F', 'F#', 'G', 'Ab', 'A', 'Bb', 'B'];
  const noteName = (p) => NAMES[p % 12] + (Math.floor(p / 12) - 1);
  const DRUMS = { 35: 'kick', 36: 'kick', 38: 'snare', 40: 'snare', 41: 'tom', 43: 'tom', 45: 'tom', 47: 'tom', 48: 'tom', 50: 'tom',
                  42: 'hi-hat', 44: 'hi-hat', 46: 'open hi-hat', 49: 'crash', 57: 'crash', 51: 'ride', 59: 'ride' };
  const MONO = ['bass', 'vocals', 'melody'];
  const pad = (n, w = 2) => String(Math.floor(n)).padStart(w, '0');

  // Decorative motion (the CAM timecode running) stops when the system asks for less motion.
  const reduceMotion = () => !!(window.matchMedia && window.matchMedia('(prefers-reduced-motion: reduce)').matches);

  // A position slider's keys (the waveforms): the new time, or null for other keys.
  function seekKey(key, t, dur) {
    if (!(dur > 0)) return null;
    const step = { ArrowLeft: -5, ArrowDown: -5, ArrowRight: 5, ArrowUp: 5, PageDown: -30, PageUp: 30 }[key];
    if (step != null) return Math.max(0, Math.min(dur, t + step));
    if (key === 'Home') return 0;
    if (key === 'End') return dur;
    return null;
  }

  // Starts a job's request so Cancel can stop it at any point: a POST /cancel for the job the
  // server already knows, and the request itself aborted (the server then cancels a job whose
  // client went away, and one still uploading never starts).
  function startJob() {
    const job = { id: Math.random().toString(36).slice(2, 12), abort: new AbortController() };
    job.cancel = () => {
      api('/cancel', { method: 'POST', body: JSON.stringify({ job_id: job.id }), headers: { 'Content-Type': 'application/json' } }).catch(() => {});
      job.abort.abort();
    };
    return job;
  }

  const session = {
    get(k) { try { return sessionStorage.getItem(k) || ''; } catch { return ''; } },
    set(k, v) { try { sessionStorage.setItem(k, v); } catch {} },
  };

  // ---- theme: the app's own theme, or xerox-riot as its light mode ----
  const toggle = $('theme-toggle');
  const appTheme = html.dataset.appTheme || 'xerox-riot';
  toggle.hidden = appTheme === 'xerox-riot';
  const syncToggle = () => toggle.setAttribute('aria-pressed', String(html.dataset.theme === 'xerox-riot'));
  syncToggle();
  toggle.addEventListener('click', () => {
    const light = html.dataset.theme !== 'xerox-riot';
    html.dataset.theme = light ? 'xerox-riot' : appTheme;
    try { localStorage.setItem('bt-theme', light ? 'xerox-riot' : appTheme); } catch {}
    syncToggle();
    window.dispatchEvent(new Event('bt-theme'));
  });

  // ---- toasts ----
  let toastTimer = 0;
  function toast(text) {
    const t = $('toast');
    t.textContent = text;
    t.hidden = false;
    clearTimeout(toastTimer);
    toastTimer = setTimeout(() => { t.hidden = true; }, 5000);
  }

  // ---- server ----
  function headers(extra) {
    const h = Object.assign({}, extra);
    const t = $('token').value.trim();
    if (t) h.Authorization = 'Bearer ' + t;
    return h;
  }

  // opts.signal (an AbortController's) cancels the request: e.aborted is then set. A job's
  // server cancels the job when its client goes away, so that also stops a job still uploading,
  // which the server doesn't know by its id yet.
  async function api(path, opts = {}) {
    let res, body = null;
    try {
      res = await fetch(path, Object.assign({}, opts, { headers: headers(opts.headers) }));
    } catch (err) {
      const e = new Error('the server did not answer');
      e.status = 0;
      e.aborted = !!(opts.signal && opts.signal.aborted);
      throw e;
    }
    let unreadable = false;
    try { body = await res.json(); } catch (err) {
      unreadable = res.ok && res.status !== 204;
      if (opts.signal && opts.signal.aborted) throw Object.assign(new Error('cancelled'), { status: 0, aborted: true });
    }
    if (!res.ok) {
      const e = new Error((body && body.error) || res.status + ' ' + res.statusText);
      e.status = res.status;
      throw e;
    }
    if (unreadable) {
      // The answer came but the browser couldn't read it, usually because it is too big to hold
      // as one string (long tracks' stems).
      const e = new Error('the answer was too big for this browser to read');
      e.status = -2;
      throw e;
    }
    return body;
  }

  const cap = (msg) => (msg ? msg[0].toUpperCase() + msg.slice(1) : '');

  let info = null;
  let onHealth = () => {};

  function setHealth(text, state) {
    const h = $('health');
    if (h.textContent !== text) h.textContent = text;
    h.dataset.state = state;
  }

  async function refreshHealth() {
    try {
      const h = await (await fetch('/health')).json();
      if (h.status === 'ok') setHealth('READY', 'ok');
      else if (h.status === 'loading') setHealth('LOADING MODEL', 'wait');
      else setHealth(String(h.status).toUpperCase(), 'error');
      $('auth').hidden = !h.auth_required;
      onHealth(h);
      return h;
    } catch {
      setHealth('OFFLINE', 'error');
      return null;
    }
  }

  async function loadInfo() {
    try {
      info = await api('/info');
    } catch (e) {
      if (e.status === 401) toast('KEY REJECTED. Enter the key the server was started with.');
      return;
    }
    document.title = info.name || 'BackTrack';
    $('meta').textContent = [info.name, info.version && 'v' + info.version, info.device && 'on ' + info.device].filter(Boolean).join(' / ');
    if (views[app] && views[app].info) views[app].info(info);
  }

  // ---- views ----
  const views = { surveil: { mount: mountSurveil }, explode: { mount: mountExplode } };

  function mount() {
    const view = views[app];
    const tpl = $(view ? 'view-' + app : 'view-none');
    $('view').replaceChildren(tpl.content.cloneNode(true));
    if (view) view.mount(view);
  }

  // ---------------------------------------------------------------- Surveil
  function mountSurveil(view) {
    let file = null, result = null, busy = null, job = null, startedAt = 0, peaks = null, selected = -1;
    let baseName = 'transcription', camTimer = 0, poll = 0;
    let hub = null;  // the BackTrack desktop hub holding this page in a frame, once it says so

    // CAM line: real date, elapsed time of the current (or last) run as HH:MM:SS:FF at 25 fps.
    function cam(elapsedMs) {
      const d = new Date();
      const date = d.getFullYear() + '-' + pad(d.getMonth() + 1) + '-' + pad(d.getDate());
      const s = elapsedMs / 1000;
      $('cam').textContent = 'CAM 02  ' + date + '  ' + pad(s / 3600) + ':' + pad((s / 60) % 60) + ':' + pad(s % 60) + ':' + pad((s * 25) % 25);
    }
    cam(0);

    view.info = (i) => {
      const src = $('source');
      const keep = src.value;
      src.replaceChildren(...(i.sources || ['mix']).map((s) => new Option(s, s)));
      src.value = (i.sources || []).includes(keep) ? keep : 'mix';
      const models = $('model');
      models.length = 1;
      for (const m of i.models || []) {
        models.add(new Option(m.name + (m.placeholder ? ' (placeholder)' : '') + ' / ' + (m.stems || []).join(', '), m.id));
      }
    };

    onHealth = (h) => {
      if (!busy) return;
      const job = (h.active_jobs || []).find((j) => j.id === busy);
      if (!job) return;
      if (job.state === 'queued') return setProgress(0, 'QUEUED • waiting for the job ahead');
      const p = job.progress || 0;
      setProgress(p, (job.stage || 'working').toUpperCase() + ' • ' + Math.round(p * 100) + '% • ' + (job.seconds || 0).toFixed(1) + ' S');
    };

    function setProgress(fraction, meta) {
      const pct = Math.round(Math.max(0, Math.min(1, fraction)) * 100);
      $('progress').setAttribute('aria-valuenow', String(pct));
      $('progress-bar').style.width = pct + '%';
      $('progress-meta').textContent = meta;
    }

    function stamp(word, kind) {
      const s = document.createElement('span');
      s.className = 'bt-stamp bt-stamp--' + kind;
      s.setAttribute('aria-hidden', 'true');
      s.textContent = word;
      return s;
    }

    function showDone(text) {
      const p = document.createElement('p');
      p.textContent = text;
      $('status').replaceChildren(stamp('Done', 'ok'), p);
    }

    function showError(text) {
      const p = document.createElement('p');
      p.className = 'bt-error';
      p.textContent = text;
      $('status').replaceChildren(stamp('Failed', 'fail'), p);
    }

    function explain(e, name) {
      const msg = (e.message || '').replace(/\.$/, '');
      if (e.status === 0) return "COULDN'T REACH THE SERVER. Check that backtrack-surveil serve is still running, then try again.";
      if (e.status === 401) { $('auth').hidden = false; return 'KEY REJECTED. Enter the key the server was started with.'; }
      if (/unreadable|unrecognised audio|empty|no samples|sample rate|channel count/i.test(msg)) return "COULDN'T READ " + name + '. Use WAV, FLAC or MP3.';
      if (/longer than/i.test(msg)) return "COULDN'T READ " + name + '. ' + cap(msg) + '; trim it and try again.';
      if (e.status === 409 && /busy/i.test(msg)) return 'SERVER BUSY. ' + msg + '. Try again when the current job ends.';
      if (e.status === 413) return name + ' IS TOO BIG for this server. Start it with a larger --max-body-mb.';
      if (e.status === 503) return 'NOT READY. ' + cap(msg) + '; try again in a few seconds.';
      return "COULDN'T TRANSCRIBE " + name + '.' + (msg ? ' ' + cap(msg) + '.' : '');
    }

    // ---- file in ----
    function pickFile(f) {
      if (!f) return;
      if (!/\.(wav|flac|mp3)$/i.test(f.name)) {
        showError("COULDN'T READ " + f.name + '. Use WAV, FLAC or MP3.');
        return;
      }
      file = f;
      baseName = f.name.replace(/\.[^.]+$/, '') || 'transcription';
      $('drop-text').textContent = f.name + ' / ' + (f.size / 1048576).toFixed(1) + ' MB — click to pick another';
      $('status').replaceChildren();
      const player = $('player');
      if (player.src) URL.revokeObjectURL(player.src);
      player.src = URL.createObjectURL(f);
      $('source-row').hidden = false;
      $('go').disabled = !!busy;
      const guess = ['bass', 'drums', 'vocals', 'piano', 'guitar', 'melody'].find((s) => f.name.toLowerCase().includes(s));
      if (guess && [...$('source').options].some((o) => o.value === guess)) $('source').value = guess;
      peaks = null;
      drawWave();
      readPeaks(f).then((p) => { if (file === f) { peaks = p; drawWave(); } });
    }

    async function readPeaks(f) {
      const Ctx = window.AudioContext || window.webkitAudioContext;
      if (!Ctx) return null;
      const ctx = new Ctx();
      try {
        const audio = await ctx.decodeAudioData(await f.arrayBuffer());
        const n = 2000, len = audio.length, out = new Float32Array(n);
        for (let c = 0; c < audio.numberOfChannels; c++) {
          const d = audio.getChannelData(c);
          for (let i = 0; i < n; i++) {
            let m = out[i];
            for (let j = Math.floor(len * i / n), e = Math.floor(len * (i + 1) / n); j < e; j++) { const v = Math.abs(d[j]); if (v > m) m = v; }
            out[i] = m;
          }
        }
        const top = Math.max(1e-6, ...out);
        return Array.from(out, (v) => v / top);
      } catch {
        return null;
      } finally {
        ctx.close && ctx.close();
      }
    }

    function drawWave() {
      const c = $('wave');
      if ($('source-row').hidden) return;
      c.parentElement.hidden = !peaks;
      if (peaks) drawBars(c, peaks);
    }

    const readClock = (t) => pad(t / 60) + ':' + pad(t % 60) + '.' + Math.floor((t * 10) % 10);
    let ariaSecond = -1;
    function updateClock() {
      const p = $('player'), dur = isFinite(p.duration) ? p.duration : 0;
      $('clock').textContent = readClock(p.currentTime) + ' / ' + readClock(dur);
      $('wave-head').style.left = (dur ? (p.currentTime / dur) * 100 : 0) + '%';
      // The slider's value follows once a second (every frame would be noise to a screen reader).
      const sec = Math.floor(p.currentTime) + dur * 1e-9;
      if (sec === ariaSecond) return;
      ariaSecond = sec;
      const w = $('wave-wrap');
      w.setAttribute('aria-valuemax', String(Math.round(dur)));
      w.setAttribute('aria-valuenow', String(Math.floor(p.currentTime)));
      w.setAttribute('aria-valuetext', readClock(p.currentTime) + ' of ' + readClock(dur));
    }

    // ---- transcription ----
    function readBase64(f) {
      return new Promise((resolve, reject) => {
        const r = new FileReader();
        r.onload = () => resolve(String(r.result).replace(/^data:[^,]*,/, ''));
        r.onerror = () => reject(Object.assign(new Error('the browser could not read the file'), { status: -1 }));
        r.readAsDataURL(f);
      });
    }

    async function transcribe() {
      if (!file || busy) return;
      const f = file;
      const body = { source: $('source').value, include_midi: true };
      if ($('model').value) body.model = $('model').value;
      if ($('bends').checked) body.pitch_bends = true;
      const context = {};
      if ($('key').value.trim()) context.key = $('key').value.trim();
      if ($('tempo').value) context.tempo = Number($('tempo').value);
      if (Object.keys(context).length) body.context = context;

      const base = baseName; // the file this job is for, whatever is picked while it runs
      job = startJob();
      const mine = job;
      busy = job.id;
      startedAt = performance.now();
      $('go').disabled = true;
      $('cancel').hidden = false;
      $('progress-row').hidden = false;
      $('rec').hidden = false;
      $('status').replaceChildren();
      setProgress(0, 'READING ' + f.name);
      cam(0);
      // The timecode runs at 25 fps, unless the system asks for less motion (then it shows the
      // time when the job ends).
      if (!reduceMotion()) camTimer = setInterval(() => cam(performance.now() - startedAt), 40);
      poll = setInterval(refreshHealth, 400);
      try {
        body.audio_base64 = await readBase64(f);
        if (mine.abort.signal.aborted) throw Object.assign(new Error('cancelled'), { aborted: true });
        setProgress(0, 'UPLOADING ' + (f.size / 1048576).toFixed(1) + ' MB');
        const answer = await api('/transcribe', { method: 'POST', body: JSON.stringify(body), signal: mine.abort.signal,
                                                  headers: { 'Content-Type': 'application/json', 'X-Job-Id': mine.id } });
        result = answer;
        result.source = body.source;
        result.pitch_bends = !!body.pitch_bends;
        result.file = f.name;
        result.base = base;
        selected = -1;
        showResult();
        const n = (result.notes || []).length;
        showDone(n + (n === 1 ? ' note' : ' notes') + ' from ' + f.name + '. Export when ready.');
      } catch (e) {
        if (e.aborted || /cancelled/i.test(e.message)) {
          toast('Cancelled. Nothing was written.');
        } else {
          showError(explain(e, f.name));
        }
      } finally {
        clearInterval(poll);
        clearInterval(camTimer);
        cam(performance.now() - startedAt);
        busy = null;
        job = null;
        $('go').disabled = !file;
        $('cancel').hidden = true;
        $('progress-row').hidden = true;
        $('rec').hidden = true;
      }
    }

    function showResult() {
      const notes = result.notes || [];
      const model = ((info && info.models) || []).find((m) => m.id === result.model);
      $('case-empty').hidden = true;
      $('case-file').hidden = false;
      $('placeholder-note').hidden = !(model && model.placeholder);
      $('case-title').textContent = 'CASE FILE: ' + result.base + '.' + result.source + '.mid';

      const sub = $('case-subject');
      sub.replaceChildren();
      const field = (label, value) => {
        const s = document.createElement('span');
        s.append(label + ' ');
        if (value == null || value === '') {
          const r = document.createElement('span');
          r.className = 'bt-redact';
          r.title = 'unknown';
          r.setAttribute('role', 'img');
          r.setAttribute('aria-label', 'unknown');
          s.append(r);
        } else {
          s.append(String(value));
        }
        sub.append(s);
      };
      const kind = result.source === 'drums' ? 'hits' : MONO.includes(result.source) ? 'mono' : 'poly';
      field('SUBJECT', result.source + ' (' + kind + ')');
      field('KEY', result.key);
      field('TEMPO', result.tempo != null ? Math.round(result.tempo * 10) / 10 : null);
      field('SOURCE', result.file);
      field('MODEL', result.model);

      const conf = notes.length ? notes.reduce((a, n) => a + (n.confidence ?? 0), 0) / notes.length : null;
      $('summary').textContent = 'NOTES ' + notes.length + '   CONF ' + (conf == null ? '-' : conf.toFixed(2)) + '   BENDS ' + (result.pitch_bends ? 'ON' : 'OFF');
      $('roll').setAttribute('aria-label', 'Piano roll: ' + notes.length + ' notes' + (conf == null ? '' : ', mean confidence ' + conf.toFixed(2)));
      $('tip').textContent = '';
      $('roll-wrap').scrollLeft = 0;
      drawRoll();
      const wrap = $('roll-wrap');
      if (geom && notes.length) {
        const mid = notes.reduce((a, n) => a + geom.rowOf(n.pitch), 0) / notes.length;
        wrap.scrollTop = Math.max(0, mid * geom.rowH - wrap.clientHeight / 2);
      }
    }

    // ---- piano roll ----
    // The roll can be far wider than a canvas may be (Chrome's limit is 32767 px, a few minutes
    // of music), so only the part in view is drawn: #roll-size gives the scroll area the roll's
    // full size, the canvas is the size of the view and stays in it, and scrolling redraws it.
    // The playhead is an element moved over it, so playback redraws nothing.
    const roll = $('roll'), rollWrap = $('roll-wrap'), rollSize = $('roll-size'), rollView = $('roll-view'), rollHead = $('roll-head');
    let geom = null;

    // The roll's layout for the result (and the sizes of the scroll area and the canvas).
    function layoutRoll() {
      const notes = result.notes || [];
      const drums = result.source === 'drums';
      const player = $('player');
      const end = Math.max(1, ...notes.map((n) => n.end), isFinite(player.duration) ? player.duration : 0);
      const lo = Math.min(...notes.map((n) => n.pitch), 60) - 2, hi = Math.max(...notes.map((n) => n.pitch), 72) + 2;
      const lanes = drums ? [...new Set(notes.map((n) => n.pitch))].sort((a, b) => a - b) : null;
      const rows = drums ? Math.max(1, lanes.length) : hi - lo + 1;
      const rowH = 25;
      const gutter = drums ? 110 : 56;
      const pxPerSec = Math.max(((rollWrap.clientWidth || 600) - gutter) / end, 40);
      const width = Math.ceil(gutter + end * pxPerSec);
      const height = rows * rowH;
      if (rollSize.style.width !== width + 'px') rollSize.style.width = width + 'px';
      if (rollSize.style.height !== height + 'px') rollSize.style.height = height + 'px';
      const viewW = Math.max(1, Math.min(width, rollWrap.clientWidth || width));
      const viewH = Math.max(1, Math.min(height, rollWrap.clientHeight || height));
      rollView.style.width = roll.style.width = viewW + 'px';
      rollView.style.height = roll.style.height = viewH + 'px';
      const dpr = window.devicePixelRatio || 1;
      const bw = Math.round(viewW * dpr), bh = Math.round(viewH * dpr);
      if (roll.width !== bw) roll.width = bw;   // only when the size changes: setting it
      if (roll.height !== bh) roll.height = bh; // reallocates (and clears) the bitmap
      const rowOf = (p) => drums ? lanes.indexOf(p) : hi - p;
      geom = { gutter, pxPerSec, rowH, rowOf, notes, drums, lanes, hi, rows, end, viewW, viewH, dpr };
    }

    // Draws the part of the roll in view.
    function paintRoll() {
      if (!geom) return;
      const { gutter, pxPerSec, rowH, rowOf, notes, drums, lanes, hi, rows, end, viewW, viewH, dpr } = geom;
      const sx = rollWrap.scrollLeft, sy = rollWrap.scrollTop;
      const css = getComputedStyle(rollWrap);
      const col = (n, fb) => (css.getPropertyValue(n).trim() || css.getPropertyValue(fb).trim());
      const g = roll.getContext('2d');
      g.setTransform(dpr, 0, 0, dpr, 0, 0);
      const bg = col('--bt-roll-bg', '--bt-surface-2');
      g.fillStyle = bg; g.fillRect(0, 0, viewW, viewH);
      const grid = col('--bt-grid', '--bt-track'), strong = col('--bt-grid-strong', '--bt-ink-muted');
      const xOf = (t) => gutter + t * pxPerSec - sx; // in the view; the gutter stays put on the left
      const t0 = Math.max(0, sx / pxPerSec), t1 = Math.min(end, (sx + viewW - gutter) / pxPerSec);
      const r0 = Math.max(0, Math.floor(sy / rowH)), r1 = Math.min(rows - 1, Math.floor((sy + viewH) / rowH));

      // Beat lines from the tempo, stronger every 4 beats; seconds when the tempo is unknown.
      const beat = result.tempo ? 60 / result.tempo : 1;
      for (let i = Math.max(0, Math.floor(t0 / beat)), t = i * beat; t <= t1 + beat && t <= end; i++, t = i * beat) {
        g.fillStyle = i % 4 === 0 ? strong : grid;
        g.fillRect(Math.round(xOf(t)), 0, i % 4 === 0 ? 2 : 1, viewH);
      }
      g.fillStyle = grid;
      for (let r = r0; r <= r1; r++) g.fillRect(0, r * rowH + rowH - 1 - sy, viewW, 1);

      const ink = col('--bt-ink', '--bt-ink'), dim = col('--bt-note-dim', '--bt-track');
      notes.forEach((n, i) => {
        if (n.end < t0 - 0.1 || n.start > t1 + 0.1) return;
        const row = rowOf(n.pitch);
        if (row < r0 - 1 || row > r1 + 1) return;
        const x = Math.round(xOf(n.start)), w = Math.max(4, Math.round((n.end - n.start) * pxPerSec));
        const y = row * rowH + 3 - sy, h = rowH - 6;
        if ((n.confidence ?? 1) >= 0.7) {
          g.fillStyle = ink; g.fillRect(x, y, w, h);
        } else {
          g.fillStyle = dim; g.fillRect(x, y, w, h);
          g.strokeStyle = ink; g.lineWidth = 1; g.strokeRect(x + 0.5, y + 0.5, w - 1, h - 1);
        }
        if (i === selected) {
          g.strokeStyle = col('--bt-focus', '--bt-ink'); g.lineWidth = 3;
          g.strokeRect(x - 3.5, y - 3.5, w + 7, h + 7);
        }
      });

      // The note names, over what scrolled under them.
      g.fillStyle = bg; g.fillRect(0, 0, gutter, viewH);
      g.font = css.font;
      g.textBaseline = 'middle';
      for (let r = r0; r <= r1; r++) {
        const p = drums ? lanes[r] : hi - r;
        g.fillStyle = grid;
        g.fillRect(0, r * rowH + rowH - 1 - sy, gutter, 1);
        g.fillStyle = col('--bt-ink-muted', '--bt-ink');
        g.fillText(drums ? (DRUMS[p] || String(p)) : noteName(p), 6, r * rowH + rowH / 2 + 1 - sy);
      }
      g.fillStyle = strong;
      g.fillRect(gutter - 2, 0, 2, viewH);
      moveHead(false);
    }

    // The playhead over the roll; while playing, the roll turns the page when it reaches the edge.
    function moveHead(follow) {
      if (!geom) return;
      const player = $('player');
      const on = !player.paused || player.currentTime > 0;
      let x = geom.gutter + player.currentTime * geom.pxPerSec - rollWrap.scrollLeft;
      if (on && follow && !player.paused && (x > geom.viewW - 24 || x < geom.gutter)) {
        rollWrap.scrollLeft = Math.max(0, geom.gutter + player.currentTime * geom.pxPerSec - geom.gutter - 24);
        x = geom.gutter + player.currentTime * geom.pxPerSec - rollWrap.scrollLeft;
      }
      const show = on && x >= geom.gutter && x <= geom.viewW - 2;
      rollHead.hidden = !show;
      if (show) rollHead.style.transform = 'translateX(' + Math.round(x) + 'px)';
    }

    function drawRoll() {
      if (!result) return;
      layoutRoll();
      paintRoll();
    }

    let painting = 0;
    rollWrap.addEventListener('scroll', () => {
      if (!painting) painting = requestAnimationFrame(() => { painting = 0; paintRoll(); });
    });

    function describe(n) {
      const name = geom.drums ? (DRUMS[n.pitch] || n.pitch) : noteName(n.pitch);
      return name + '  ' + n.start.toFixed(2) + '-' + n.end.toFixed(2) + ' S  VEL ' + n.velocity + '  CONF ' + (n.confidence ?? 0).toFixed(2);
    }

    // A point on the canvas as (time, row) of the roll.
    function rollAt(e) {
      const rect = roll.getBoundingClientRect();
      return {
        t: (e.clientX - rect.left - geom.gutter + rollWrap.scrollLeft) / geom.pxPerSec,
        row: Math.floor((e.clientY - rect.top + rollWrap.scrollTop) / geom.rowH),
        inGutter: e.clientX - rect.left < geom.gutter,
      };
    }
    roll.addEventListener('mousemove', (e) => {
      if (!geom) return;
      const { t, row, inGutter } = rollAt(e);
      const n = inGutter ? null : geom.notes.find((n) => geom.rowOf(n.pitch) === row && t >= n.start && t <= Math.max(n.end, n.start + 0.05));
      $('tip').textContent = n ? describe(n) : (selected >= 0 ? describe(geom.notes[selected]) : '');
    });
    roll.addEventListener('click', (e) => {
      if (!geom || !file) return;
      $('player').currentTime = Math.max(0, rollAt(e).t);
    });
    // Keyboard: arrows step through the notes in time order and show each one's numbers.
    roll.addEventListener('keydown', (e) => {
      if (!geom || !geom.notes.length) return;
      const order = geom.notes.map((n, i) => i).sort((a, b) => geom.notes[a].start - geom.notes[b].start || geom.notes[b].pitch - geom.notes[a].pitch);
      let k = order.indexOf(selected);
      if (e.key === 'ArrowRight' || e.key === 'ArrowDown') k = Math.min(order.length - 1, k + 1);
      else if (e.key === 'ArrowLeft' || e.key === 'ArrowUp') k = Math.max(0, k < 0 ? 0 : k - 1);
      else if (e.key === 'Home') k = 0;
      else if (e.key === 'End') k = order.length - 1;
      else return;
      e.preventDefault();
      selected = order[k];
      const n = geom.notes[selected];
      $('tip').textContent = describe(n);
      const x = geom.gutter + n.start * geom.pxPerSec, y = geom.rowOf(n.pitch) * geom.rowH;
      if (x < rollWrap.scrollLeft + geom.gutter || x > rollWrap.scrollLeft + geom.viewW - 40) rollWrap.scrollLeft = x - geom.viewW / 3;
      if (y < rollWrap.scrollTop || y > rollWrap.scrollTop + geom.viewH - geom.rowH) rollWrap.scrollTop = y - geom.viewH / 2;
      paintRoll();
    });

    // ---- playback ----
    const player = $('player');
    let raf = 0;
    const tick = () => { updateClock(); moveHead(true); raf = player.paused ? 0 : requestAnimationFrame(tick); };
    player.addEventListener('play', () => { $('play').textContent = '[ Pause ]'; if (!raf) raf = requestAnimationFrame(tick); });
    player.addEventListener('pause', () => { $('play').textContent = '[ Play ]'; updateClock(); });
    player.addEventListener('ended', () => { $('play').textContent = '[ Play ]'; });
    player.addEventListener('seeked', () => { updateClock(); moveHead(true); });
    player.addEventListener('loadedmetadata', () => { updateClock(); drawRoll(); });
    $('play').addEventListener('click', () => { if (player.paused) player.play().catch(() => {}); else player.pause(); });
    $('wave-wrap').addEventListener('click', (e) => {
      const rect = e.currentTarget.getBoundingClientRect();
      if (isFinite(player.duration)) player.currentTime = Math.max(0, Math.min(1, (e.clientX - rect.left) / rect.width)) * player.duration;
    });
    // The waveform is also the keyboard's position slider: arrows, Page Up/Down, Home, End.
    $('wave-wrap').addEventListener('keydown', (e) => {
      const t = seekKey(e.key, player.currentTime, isFinite(player.duration) ? player.duration : 0);
      if (t == null) return;
      e.preventDefault();
      player.currentTime = t;
      updateClock();
    });

    // ---- downloads ----
    function download(name, bytes, type) {
      if (hub) { hub.source.postMessage({ type: 'backtrack-download', name, mime: type, bytes }, hub.origin); return; }
      const url = URL.createObjectURL(new Blob([bytes], { type }));
      const a = document.createElement('a');
      a.href = url; a.download = name;
      document.body.append(a); a.click(); a.remove();
      setTimeout(() => URL.revokeObjectURL(url), 1000);
    }
    $('dl-midi').addEventListener('click', () => {
      if (!result || !result.midi_base64) return;
      const bin = atob(result.midi_base64), bytes = new Uint8Array(bin.length);
      for (let i = 0; i < bin.length; i++) bytes[i] = bin.charCodeAt(i);
      const name = result.base + '.' + result.source + '.mid';
      download(name, bytes, 'audio/midi');
      toast('Saved ' + name + '.');
    });
    $('dl-json').addEventListener('click', () => {
      if (!result) return;
      const { midi_base64, base, file: _f, ...rest } = result;
      const name = result.base + '.' + result.source + '.json';
      download(name, JSON.stringify(rest, null, 2), 'application/json');
      toast('Saved ' + name + '.');
    });

    // ---- wiring ----
    const drop = $('drop');
    // Emptied once read, so picking the same file again still counts as a pick.
    $('file').addEventListener('change', () => { pickFile($('file').files[0]); $('file').value = ''; });
    drop.addEventListener('dragover', (e) => { e.preventDefault(); drop.dataset.over = 'true'; });
    drop.addEventListener('dragleave', () => { delete drop.dataset.over; });
    drop.addEventListener('drop', (e) => { e.preventDefault(); delete drop.dataset.over; pickFile(e.dataTransfer.files[0]); });
    $('go').addEventListener('click', transcribe);
    $('cancel').addEventListener('click', () => { if (job) job.cancel(); });
    let resizeTimer = 0;
    const redraw = () => { clearTimeout(resizeTimer); resizeTimer = setTimeout(() => { drawWave(); drawRoll(); }, 60); };
    window.addEventListener('resize', redraw);
    window.addEventListener('bt-theme', redraw);
    document.fonts && document.fonts.ready.then(() => drawRoll());

    // ---- a track handed over by the BackTrack desktop hub, which holds this page in a frame ----
    if (window.parent !== window) {
      const HUB_ORIGINS = ['tauri://localhost', 'http://tauri.localhost', 'https://tauri.localhost'];
      window.addEventListener('message', (e) => {
        if (e.source !== window.parent || !HUB_ORIGINS.includes(e.origin) || !e.data) return;
        if (e.data.type === 'backtrack-hub') hub = { source: e.source, origin: e.origin };  // downloads go through the hub
        if (e.data.type === 'backtrack-file') pickFile(e.data.file);
      });
      window.parent.postMessage({ type: 'backtrack-ready', app }, '*');
    }
  }

  // ---------------------------------------------------------------- Explode
  function mountExplode(view) {
    // Stems in the design's order (AGENT-SPEC 5.5); anything else after them.
    const ORDER = ['vocals', 'drums', 'bass', 'guitar', 'piano', 'other', 'instrumental'];
    let file = null, busy = null, job = null, result = null, hub = null, poll = 0, startedAt = 0;
    let ctx = null, buffers = {}, gains = {}, sources = [], playing = false, playFrom = 0, playStart = 0, raf = 0;
    const muted = new Set(), soloed = new Set();
    let baseName = 'song';

    view.info = (i) => {
      const models = $('model');
      const keep = models.value;
      models.replaceChildren(...(i.models || []).map((m) => new Option(m.name + (m.placeholder ? ' (placeholder)' : ''), m.id)));
      if ([...models.options].some((o) => o.value === keep)) models.value = keep;
      else if (i.model) models.value = i.model;
      syncModel();
    };

    function modelInfo() {
      return ((info && info.models) || []).find((m) => m.id === $('model').value) || null;
    }

    function syncModel() {
      const m = modelInfo();
      $('placeholder-note').hidden = !(m && m.placeholder);
      const picks = $('stem-picks');
      const was = new Set([...picks.querySelectorAll('input:checked')].map((c) => c.value));
      const defaults = (m && m.stems) || [];
      const all = defaults.concat((m && m.on_request_stems) || []);
      picks.replaceChildren(...all.map((s) => {
        const label = document.createElement('label');
        label.className = 'bt-check';
        const c = document.createElement('input');
        c.type = 'checkbox';
        c.value = s;
        c.checked = was.size ? was.has(s) : defaults.includes(s);
        const t = document.createElement('span');
        t.className = 'bt-label';
        t.textContent = s;
        label.append(c, t);
        return label;
      }));
    }

    function setProgress(fraction, meta) {
      const pct = Math.round(Math.max(0, Math.min(1, fraction)) * 100);
      $('progress').setAttribute('aria-valuenow', String(pct));
      $('progress-bar').style.width = pct + '%';
      $('progress-meta').textContent = meta;
    }

    onHealth = (h) => {
      if (!busy) return;
      const job = (h.active_jobs || []).find((j) => j.id === busy);
      if (!job) return;
      if (job.state === 'queued') return setProgress(0, 'QUEUED • waiting for the job ahead');
      const p = job.progress || 0;
      // "chunk 3/12, pass 1/2" from the server becomes CHUNK 3/12 • PASS 1/2.
      const stage = String(job.stage || 'working').toUpperCase().replace(', ', ' • ');
      const passes = $('augment').checked ? ' (flip + swap)' : '';
      setProgress(p, stage + (/PASS 2\//.test(stage) ? passes : '') + ' • ' + Math.round(p * 100) + '% • ' + (job.seconds || 0).toFixed(1) + ' S');
    };

    function stamp(word, kind) {
      const s = document.createElement('span');
      s.className = 'bt-stamp bt-stamp--' + kind;
      s.setAttribute('aria-hidden', 'true');
      s.textContent = word;
      return s;
    }
    function showDone(text) {
      const p = document.createElement('p');
      p.textContent = text;
      $('status').replaceChildren(stamp('Done', 'ok'), p);
    }
    function showError(text) {
      const p = document.createElement('p');
      p.className = 'bt-error';
      p.textContent = text;
      $('status').replaceChildren(stamp('Failed', 'fail'), p);
    }
    function explain(e, name) {
      const msg = (e.message || '').replace(/\.$/, '');
      if (e.status === 0) return "COULDN'T REACH THE SERVER. Check that backtrack-explode serve is still running, then try again.";
      if (e.status === 401) { $('auth').hidden = false; return 'KEY REJECTED. Enter the key the server was started with.'; }
      if (/unreadable|unrecognised audio|empty|no samples|sample rate|channel count/i.test(msg)) return "COULDN'T READ " + name + '. Use WAV, FLAC or MP3.';
      if (/longer than/i.test(msg)) return "COULDN'T READ " + name + '. ' + cap(msg) + '; trim it and try again.';
      if (e.status === 409 && /busy/i.test(msg)) return 'SERVER BUSY. ' + msg + '. Try again when the current job ends.';
      if (e.status === 413) return name + ' IS TOO BIG for this server. Start it with a larger --max-body-mb.';
      if (e.status === -2) return "COULDN'T SHOW THE STEMS OF " + name + '. ' + cap(msg) + ': separate fewer stems, or a shorter part of the track (or use backtrack-explode on the command line).';
      if (e.status === 503) return 'NOT READY. ' + cap(msg) + '; try again in a few seconds.';
      return "COULDN'T SEPARATE " + name + '.' + (msg ? ' ' + cap(msg) + '.' : '');
    }

    const clock = (t) => pad(t / 60) + ':' + pad(t % 60) + '.' + Math.floor((t * 10) % 10);

    // A new track replaces the stems on show (they were another track's), unless a job is
    // running: then the header and stems stay with that job, and the new track waits for DETONATE.
    function pickFile(f) {
      if (!f) return;
      if (!/\.(wav|flac|mp3)$/i.test(f.name)) return showError("COULDN'T READ " + f.name + '. Use WAV, FLAC or MP3.');
      file = f;
      baseName = f.name.replace(/\.[^.]+$/, '') || 'song';
      $('drop-text').textContent = f.name + ' / ' + (f.size / 1048576).toFixed(1) + ' MB — click to pick another';
      $('go').disabled = !!busy;
      if (busy) return;
      clearStems();
      $('ex-file-line').textContent = f.name;
      $('ex-file-sub').textContent = 'stems sum back to the mix.';
      $('status').replaceChildren();
    }

    function clearStems() {
      stop();
      playFrom = 0;
      result = null;
      buffers = {};
      gains = {};
      muted.clear(); soloed.clear();
      $('stems').replaceChildren();
      $('stems').hidden = true;
      $('transport').hidden = true;
      updateClock();
    }

    // ---- how long a track is, before it is sent ----
    // Every stem comes back as base64 WAV inside one JSON answer, which the browser must hold as
    // one string: a long track with several stems doesn't fit (Chrome stops near 2^29 characters).
    const SAFE_CHARS = 400e6;
    function maxSeconds(stems) {
      const rate = (info && info.sample_rate) || 44100;
      const perSecond = Math.max(1, stems) * rate * 2 /* channels */ * 2 /* pcm16 */ * 4 / 3;
      let max = SAFE_CHARS / perSecond;
      const hint = info && info.max_response_seconds_hint;
      if (typeof hint === 'number' && hint > 0) max = Math.min(max, hint);
      return max;
    }

    // Seconds of audio in f, or null when it can't tell: the WAV or FLAC header when there is
    // one, else what the browser's audio element reads (MP3).
    async function audioSeconds(f) {
      try {
        const b = new Uint8Array(await f.slice(0, 1 << 16).arrayBuffer());
        const tag = (o) => String.fromCharCode(b[o], b[o + 1], b[o + 2], b[o + 3]);
        const u16 = (o) => b[o] | (b[o + 1] << 8), u32 = (o) => (b[o] | (b[o + 1] << 8) | (b[o + 2] << 16) | (b[o + 3] << 24)) >>> 0;
        if (b.length >= 12 && tag(0) === 'RIFF' && tag(8) === 'WAVE') {
          let byteRate = 0;
          for (let o = 12; o + 8 <= b.length;) {
            const id = tag(o), size = u32(o + 4);
            if (id === 'fmt ' && o + 16 <= b.length) byteRate = u32(o + 16);
            if (id === 'data' && byteRate) {
              const bytes = Math.min(size === 0 || size === 0xffffffff ? Infinity : size, f.size - o - 8);
              return bytes / byteRate;
            }
            o += 8 + size + (size & 1);
          }
        }
        if (b.length >= 26 && tag(0) === 'fLaC' && (b[4] & 0x7f) === 0) {
          const rate = (b[18] << 12) | (b[19] << 4) | (b[20] >> 4);
          const total = (b[21] & 0x0f) * 2 ** 32 + (((b[22] << 24) | (b[23] << 16) | (b[24] << 8) | b[25]) >>> 0);
          if (rate && total) return total / rate;
        }
      } catch { /* not readable here: ask the audio element */ }
      return new Promise((resolve) => {
        const a = new Audio(), url = URL.createObjectURL(f);
        let done = false;
        const end = (v) => {
          if (done) return;
          done = true;
          URL.revokeObjectURL(url);
          a.removeAttribute('src');
          resolve(v);
        };
        a.preload = 'metadata';
        a.onloadedmetadata = () => end(isFinite(a.duration) ? a.duration : null);
        a.onerror = () => end(null);
        setTimeout(() => end(null), 5000);
        a.src = url;
      });
    }
    const minutes = (t) => Math.floor(t / 60) + ':' + pad(t % 60);

    function readBase64(f) {
      return new Promise((resolve, reject) => {
        const r = new FileReader();
        r.onload = () => resolve(String(r.result).replace(/^data:[^,]*,/, ''));
        r.onerror = () => reject(Object.assign(new Error('the browser could not read the file'), { status: -1 }));
        r.readAsDataURL(f);
      });
    }

    async function detonate() {
      if (!file || busy) return;
      const f = file;
      const stems = [...$('stem-picks').querySelectorAll('input:checked')].map((c) => c.value);
      if (stems.includes('other') && stems.includes('instrumental'))
        return showError("PICK ONE OF OTHER AND INSTRUMENTAL. Either one holds everything the other stems don't.");
      const body = { stems, augment: $('augment').checked };
      if ($('model').value) body.model = $('model').value;
      const base = baseName; // the file this job is for, whatever is picked while it runs
      job = startJob();
      const mine = job;
      busy = job.id;
      $('go').disabled = true;
      $('cancel').hidden = false;
      $('status').replaceChildren();
      // Too long for the answer to fit in the browser: say so now, not after the work.
      const count = stems.length || ((modelInfo() || {}).stems || []).length || 2;
      const seconds = await audioSeconds(f);
      const max = maxSeconds(count);
      if (seconds != null && seconds > max) {
        busy = null; job = null;
        $('go').disabled = !file;
        $('cancel').hidden = true;
        return showError(f.name + ' IS TOO LONG FOR THIS PAGE: ' + minutes(seconds) + ', and ' + count + ' stems of more than ' +
                         minutes(max) + " don't fit in what the browser can hold. Tick fewer stems, trim the track, or use backtrack-explode on the command line.");
      }
      if (mine.abort.signal.aborted) {
        busy = null; job = null;
        $('go').disabled = !file;
        $('cancel').hidden = true;
        return toast('Cancelled. Nothing was written.');
      }
      stop();
      startedAt = performance.now();
      $('progress-row').hidden = false;
      setProgress(0, 'READING ' + f.name);
      poll = setInterval(refreshHealth, 400);
      try {
        body.audio_base64 = await readBase64(f);
        if (mine.abort.signal.aborted) throw Object.assign(new Error('cancelled'), { aborted: true });
        setProgress(0, 'UPLOADING ' + (f.size / 1048576).toFixed(1) + ' MB');
        const r = await api('/separate', { method: 'POST', body: JSON.stringify(body), signal: mine.abort.signal,
                                           headers: { 'Content-Type': 'application/json', 'X-Job-Id': mine.id } });
        if (!r || typeof r.stems !== 'object') throw Object.assign(new Error('the answer had no stems'), { status: -1 });
        setProgress(1, 'DECODING STEMS');
        await showStems(r, base);
        const names = Array.isArray(r.names) ? r.names : Object.keys(r.stems || {});
        const len = r.seconds || 0;
        // "instrumental" without "vocals", or "other" alone, leaves the vocals (or more) out.
        const sums = !(names.includes('instrumental') && !names.includes('vocals')) &&
                     !(names.length === 1 && names[0] === 'other');
        $('ex-file-line').textContent = f.name + ' / ' + Math.floor(len / 60) + ':' + pad(len % 60) + ' / 44.1k stereo';
        $('ex-file-sub').textContent = names.length + (names.length === 1 ? ' stem. ' : ' stems. ') +
                                       (sums ? 'sums back to the mix.' : 'the rest of the mix is left out.');
        showDone(names.length + ' stems from ' + f.name + ' in ' + ((performance.now() - startedAt) / 1000).toFixed(1) + ' s' +
                 (r.passes > 1 ? ', ' + r.passes + ' passes averaged' : '') + '. Play them, mute or solo, and save.');
      } catch (e) {
        if (e.aborted || /cancelled/i.test(e.message)) toast('Cancelled. Nothing was written.');
        else showError(explain(e, f.name));
      } finally {
        clearInterval(poll);
        busy = null;
        job = null;
        $('go').disabled = !file;
        $('cancel').hidden = true;
        $('progress-row').hidden = true;
      }
    }

    function bytesOf(b64) {
      const bin = atob(b64), out = new Uint8Array(bin.length);
      for (let i = 0; i < bin.length; i++) out[i] = bin.charCodeAt(i);
      return out;
    }

    async function showStems(r, base) {
      result = { names: Object.keys(r.stems || {}).sort((a, b) => (ORDER.indexOf(a) + 1 || 99) - (ORDER.indexOf(b) + 1 || 99)), wav: {}, base };
      for (const n of result.names) result.wav[n] = bytesOf(r.stems[n]);
      muted.clear(); soloed.clear();
      buffers = {};
      const Ctx = window.AudioContext || window.webkitAudioContext;
      if (Ctx) {
        ctx = ctx || new Ctx();
        for (const n of result.names) {
          try { buffers[n] = await ctx.decodeAudioData(result.wav[n].slice().buffer); } catch { /* shown without a waveform */ }
        }
      }
      const rows = result.names.map((n) => {
        const row = document.createElement('div');
        row.className = 'bt-stem ex-stem';
        row.dataset.stem = n;
        const name = document.createElement('span');
        name.className = 'bt-stem__name';
        name.textContent = n;
        const wave = document.createElement('canvas');
        wave.className = 'bt-stem__wave';
        wave.title = 'Click to jump';
        wave.addEventListener('click', (e) => {
          const rect = wave.getBoundingClientRect();
          seek(Math.max(0, Math.min(1, (e.clientX - rect.left) / rect.width)) * duration());
        });
        // The keyboard's way to jump: each waveform is a position slider (arrows, Page Up/Down, Home, End).
        wave.tabIndex = 0;
        wave.setAttribute('role', 'slider');
        wave.setAttribute('aria-label', 'Position, ' + n);
        wave.setAttribute('aria-valuemin', '0');
        wave.addEventListener('keydown', (e) => {
          const t = seekKey(e.key, position(), duration());
          if (t == null) return;
          e.preventDefault();
          seek(t);
        });
        const actions = document.createElement('div');
        actions.className = 'ex-stem-actions';
        const ms = document.createElement('div');
        ms.className = 'bt-ms';
        const mk = (label, set, aria) => {
          const b = document.createElement('button');
          b.type = 'button';
          b.textContent = label;
          b.setAttribute('aria-pressed', 'false');
          b.setAttribute('aria-label', aria + ' ' + n);
          b.addEventListener('click', () => {
            if (set.has(n)) set.delete(n); else set.add(n);
            b.setAttribute('aria-pressed', String(set.has(n)));
            applyGains();
          });
          return b;
        };
        ms.append(mk('M', muted, 'Mute'), mk('S', soloed, 'Solo'));
        const save = document.createElement('button');
        save.type = 'button';
        save.className = 'bt-btn bt-btn--ghost bt-btn--small';
        save.textContent = '[ Save ]';
        save.setAttribute('aria-label', 'Save ' + n);
        save.addEventListener('click', () => saveStem(n));
        actions.append(ms, save);
        row.append(name, wave, actions);
        return row;
      });
      $('stems').replaceChildren(...rows);
      $('stems').hidden = false;
      $('transport').hidden = !Object.keys(buffers).length;
      playFrom = 0;
      drawWaves();
      updateClock();
    }

    function peaksOf(buf) {
      const n = 600, len = buf.length, out = new Float32Array(n);
      for (let c = 0; c < buf.numberOfChannels; c++) {
        const d = buf.getChannelData(c);
        for (let i = 0; i < n; i++) {
          let m = out[i];
          for (let j = Math.floor(len * i / n), e = Math.floor(len * (i + 1) / n); j < e; j++) { const v = Math.abs(d[j]); if (v > m) m = v; }
          out[i] = m;
        }
      }
      return out;
    }

    function drawWaves() {
      if (!result) return;
      // One scale for every stem, so a quiet stem looks quiet.
      const all = {};
      let top = 1e-6;
      for (const n of result.names) if (buffers[n]) { all[n] = peaksOf(buffers[n]); top = Math.max(top, ...all[n]); }
      for (const row of $('stems').children) {
        const p = all[row.dataset.stem];
        const c = row.querySelector('canvas');
        if (p) drawBars(c, Array.from(p, (v) => v / top));
        row.dataset.muted = String(!audible(row.dataset.stem));
      }
    }

    const audible = (n) => !muted.has(n) && (!soloed.size || soloed.has(n));
    function applyGains() {
      for (const n of Object.keys(gains)) gains[n].gain.value = audible(n) ? 1 : 0;
      for (const row of $('stems').children) row.dataset.muted = String(!audible(row.dataset.stem));
    }

    const duration = () => Math.max(0, ...Object.values(buffers).map((b) => b.duration));
    const position = () => (playing ? Math.min(duration(), playFrom + ctx.currentTime - playStart) : playFrom);

    function play() {
      if (!ctx || playing || !Object.keys(buffers).length) return;
      ctx.resume && ctx.resume();
      if (playFrom >= duration()) playFrom = 0;
      const at = ctx.currentTime + 0.05;
      gains = {};
      sources = Object.entries(buffers).map(([n, b]) => {
        const src = ctx.createBufferSource();
        src.buffer = b;
        const g = ctx.createGain();
        g.gain.value = audible(n) ? 1 : 0;
        src.connect(g).connect(ctx.destination);
        gains[n] = g;
        src.start(at, playFrom);
        return src;
      });
      sources[0].onended = () => { if (playing && position() >= duration() - 0.05) { stop(); playFrom = 0; updateClock(); } };
      playStart = at;
      playing = true;
      $('play').textContent = '[ Pause ]';
      const tick = () => { updateClock(); raf = playing ? requestAnimationFrame(tick) : 0; };
      raf = requestAnimationFrame(tick);
    }
    function stop() {
      if (!playing) return;
      playFrom = position();
      for (const s of sources) { try { s.onended = null; s.stop(); } catch {} }
      sources = [];
      playing = false;
      $('play').textContent = '[ Play ]';
    }
    function seek(t) {
      const was = playing;
      stop();
      playFrom = t;
      updateClock();
      if (was) play();
    }
    let ariaSecond = -1;
    function updateClock() {
      const t = position(), d = duration();
      $('clock').textContent = clock(t) + ' / ' + clock(d);
      // The sliders' values follow once a second (every frame would be noise to a screen reader).
      if (Math.floor(t) === ariaSecond) return;
      ariaSecond = Math.floor(t);
      for (const c of $('stems').querySelectorAll('canvas[role="slider"]')) {
        c.setAttribute('aria-valuemax', String(Math.round(d)));
        c.setAttribute('aria-valuenow', String(Math.floor(t)));
        c.setAttribute('aria-valuetext', clock(t) + ' of ' + clock(d));
      }
    }

    // ---- saving ----
    function download(name, bytes, type) {
      if (hub) { hub.source.postMessage({ type: 'backtrack-download', name, mime: type, bytes }, hub.origin); return; }
      const url = URL.createObjectURL(new Blob([bytes], { type }));
      const a = document.createElement('a');
      a.href = url; a.download = name;
      document.body.append(a); a.click(); a.remove();
      setTimeout(() => URL.revokeObjectURL(url), 1000);
    }
    function saveStem(n) {
      if (!result || !result.wav[n]) return;
      const name = result.base + '.' + n + '.wav';
      download(name, result.wav[n], 'audio/wav');
      toast('Saved ' + name + '.');
    }

    // ---- wiring ----
    const drop = $('drop');
    // Emptied once read, so picking the same file again still counts as a pick.
    $('file').addEventListener('change', () => { pickFile($('file').files[0]); $('file').value = ''; });
    drop.addEventListener('dragover', (e) => { e.preventDefault(); drop.dataset.over = 'true'; });
    drop.addEventListener('dragleave', () => { delete drop.dataset.over; });
    drop.addEventListener('drop', (e) => { e.preventDefault(); delete drop.dataset.over; pickFile(e.dataTransfer.files[0]); });
    $('model').addEventListener('change', syncModel);
    $('go').addEventListener('click', detonate);
    $('cancel').addEventListener('click', () => { if (job) job.cancel(); });
    $('play').addEventListener('click', () => (playing ? stop() : play()));
    $('save-all').addEventListener('click', () => {
      if (!result) return;
      const { names, wav, base } = result;
      names.forEach((n, i) => setTimeout(() => download(base + '.' + n + '.wav', wav[n], 'audio/wav'), i * 300));
      toast('Saved ' + names.length + ' stems.');
    });
    let resizeTimer = 0;
    const redraw = () => { clearTimeout(resizeTimer); resizeTimer = setTimeout(drawWaves, 60); };
    window.addEventListener('resize', redraw);
    window.addEventListener('bt-theme', redraw);

    if (window.parent !== window) {
      const HUB_ORIGINS = ['tauri://localhost', 'http://tauri.localhost', 'https://tauri.localhost'];
      window.addEventListener('message', (e) => {
        if (e.source !== window.parent || !HUB_ORIGINS.includes(e.origin) || !e.data) return;
        if (e.data.type === 'backtrack-hub') hub = { source: e.source, origin: e.origin };
        if (e.data.type === 'backtrack-file') pickFile(e.data.file);
      });
      window.parent.postMessage({ type: 'backtrack-ready', app }, '*');
    }
  }

  // ---- the whole page ----
  // A file dropped outside the drop zone must not replace the page with the file.
  document.addEventListener('dragover', (e) => {
    e.preventDefault();
    if (e.dataTransfer && !(e.target instanceof Element && e.target.closest('.bt-dropzone'))) e.dataTransfer.dropEffect = 'none';
  });
  document.addEventListener('drop', (e) => e.preventDefault());
  // The drop zone's file input (visually hidden, the zone's keyboard stop) opens on Enter as on Space.
  document.addEventListener('keydown', (e) => {
    if (e.key === 'Enter' && e.target instanceof HTMLInputElement && e.target.type === 'file') { e.preventDefault(); e.target.click(); }
  });

  // ---- start ----
  mount();
  $('token').value = session.get('backtrack-token');
  $('token').addEventListener('change', () => { session.set('backtrack-token', $('token').value.trim()); loadInfo(); });
  refreshHealth().then(loadInfo);
  setInterval(refreshHealth, 5000);
})();
