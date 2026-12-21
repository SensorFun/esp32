// Motion detection, SD recordings, and the preview overlay. Shared by the
// board's local viewer and the React website; both forward data-channel
// messages to each element's handle() and binary chunks to recordings.binary().
// Elements request commands with a bubbling 'camera-command' event.
// Recording controls stay under the selected clip. A bubbling
// 'recording-frame' event gives the viewer its preview URL, or null on close.

export const FILE_MAGIC = 0x454c4946;  // "FILE": recording download chunks.

// Incremental Motion-JPEG AVI parser. Push bytes in file order as they arrive;
// each frame is listed as soon as it is complete, so playback can start
// before the download ends. Scans chunks rather than the index, so clips cut
// short by a power loss still play.
export class AviStream {
  constructor(size) {
    this.bytes = new Uint8Array(size);
    this.view = new DataView(this.bytes.buffer);
    this.received = 0; this.position = 12; this.checked = false; this.ended = false;
    this.frames = []; this.microPerFrame = 0; this.totalFrames = 0; this.width = 0; this.height = 0;
  }
  get complete() { return this.received >= this.bytes.length; }
  get frameMicros() { return this.microPerFrame || 100000; }
  push(chunk) {
    if (this.received + chunk.length > this.bytes.length) throw Error('Recording is larger than announced');
    this.bytes.set(chunk, this.received);
    this.received += chunk.length;
    this.scan();
  }
  text(at) { const b = this.bytes; return String.fromCharCode(b[at], b[at + 1], b[at + 2], b[at + 3]); }
  scan() {
    const available = this.received;
    if (!this.checked) {
      if (available < 12) return;
      if (this.text(0) !== 'RIFF' || this.text(8) !== 'AVI ') throw Error('Not an AVI file');
      this.checked = true;
    }
    while (!this.ended && this.position + 8 <= available) {
      const at = this.position, id = this.text(at), size = this.view.getUint32(at + 4, true);
      if (id === 'LIST') {
        if (at + 12 > available) return;
        const type = this.text(at + 8);
        // Descend into header and movi lists; skip any other list.
        this.position += type === 'hdrl' || type === 'strl' || type === 'movi' ? 12 : 8 + size + (size & 1);
        continue;
      }
      if (id === 'idx1') { this.ended = true; return; }
      if (at + 8 + size > available) return;  // Wait for the whole chunk.
      if (id === 'avih' && size >= 40) {
        this.microPerFrame = this.view.getUint32(at + 8, true);
        this.totalFrames = this.view.getUint32(at + 24, true);
        this.width = this.view.getUint32(at + 40, true);
        this.height = this.view.getUint32(at + 44, true);
      } else if (id === '00dc' && size > 0) this.frames.push({ offset: at + 8, length: size });
      this.position += 8 + size + (size & 1);
    }
  }
}

// Frame positions of a complete (or truncated) Motion-JPEG AVI.
export function aviFrames(bytes) {
  const stream = new AviStream(bytes.length);
  stream.push(bytes);
  return { frames: stream.frames, microPerFrame: stream.frameMicros, width: stream.width, height: stream.height };
}

// Clips are named YYYYMMDD/HHMMSS[A-Z].AVI in UTC. Returns null when the
// camera's clock was not set when it recorded.
export function clipStart(name) {
  const match = /^(\d{4})(\d{2})(\d{2})\/(\d{2})(\d{2})(\d{2})[A-Z]?\.AVI$/i.exec(name || '');
  if (!match) return null;
  const [year, month, day, hour, minute, second] = match.slice(1).map(Number);
  if (year < 2023) return null;
  return new Date(Date.UTC(year, month - 1, day, hour, minute, second));
}

export function downloadName(name) {
  const start = clipStart(name);
  if (!start) return `camera-${name.replace(/[^0-9A-Za-z]+/g, '-').replace(/-AVI$/i, '')}.avi`;
  const pad = value => String(value).padStart(2, '0');
  return `camera-${start.getFullYear()}-${pad(start.getMonth() + 1)}-${pad(start.getDate())}_${pad(start.getHours())}-${pad(start.getMinutes())}-${pad(start.getSeconds())}.avi`;
}

export function formatBytes(bytes) {
  if (!Number.isFinite(bytes)) return '';
  if (bytes < 1024 * 1024) return `${Math.max(1, Math.round(bytes / 1024))} KB`;
  if (bytes < 1024 ** 3) return `${(bytes / 1024 ** 2).toFixed(1)} MB`;
  return `${(bytes / 1024 ** 3).toFixed(2)} GB`;
}

export function formatDuration(seconds) {
  const total = Math.max(0, Math.round(seconds || 0));
  return `${Math.floor(total / 60)}:${String(total % 60).padStart(2, '0')}`;
}

function cardText(sd) {
  if (!sd) return '';
  if (sd.state === 'mounted') return sd.free_mb !== undefined ? `SD card · ${formatBytes(sd.free_mb * 1024 * 1024)} free of ${formatBytes(sd.total_mb * 1024 * 1024)}` : 'SD card ready';
  return ({ unsupported: 'This board has no SD card slot', absent: 'No SD card inserted', error: 'SD card unreadable · format it here or use a FAT32 card', formatting: 'Formatting SD card… recording is paused' })[sd.state] || 'SD card unavailable';
}

// Unicode symbols keep the buttons small without an icon font. U+FE0E asks for
// the text form where a symbol also has an emoji form.
const ICONS = { play: '\u25B6\uFE0E', pause: '\u275A\u275A', download: '\u21E9', delete: '\u{1F5D1}\uFE0E', close: '\u2715', save: '\u{1F4BE}', reset: '\u21BA' };

const STYLE = `
  :host{display:block;color:#e4eadd;font:14px system-ui,sans-serif}:host([hidden]){display:none}*{box-sizing:border-box}[hidden]{display:none!important}
  section{background:#17201a;border:1px solid #2a352c;border-radius:8px;padding:24px;min-width:0}
  h2{font-size:20px;font-weight:500;margin:0}h3{font-size:15px;font-weight:600;margin:0 0 14px;color:#c5ed9f}
  header{display:flex;flex-wrap:wrap;align-items:center;justify-content:space-between;gap:12px;margin-bottom:18px}
  button,input,select{font:inherit;min-height:44px;border-radius:6px;padding:10px;border:1px solid #415335}
  input,select{background:#0d180e;color:#d8e8cb;width:100%;min-width:0}
  button{cursor:pointer;background:#00d4cb;color:#07302c;font-weight:600}button.secondary{background:transparent;color:#d8e8cb}
  button.danger{background:transparent;color:#f0b4a4;border-color:#6a3d33}button:disabled{opacity:.5;cursor:wait}
  input:focus-visible,select:focus-visible,button:focus-visible{outline:2px solid #00d4cb;outline-offset:3px}
  [role=status]{margin:16px 0 0;line-height:1.6;color:#b7c9ab}.muted{color:#9fb293;font-size:13px;line-height:1.5}
  .pills{display:flex;flex-wrap:wrap;gap:8px}.pill{display:inline-flex;align-items:center;gap:6px;border:1px solid #34402f;border-radius:999px;padding:6px 11px;font-size:13px;color:#b7c9ab}
  .pill.on{background:#3a2a12;border-color:#8a6421;color:#ffd58a}.pill.rec{background:#3b1717;border-color:#8c2f2f;color:#ffb1a6}.pill.rec::before{content:'';width:8px;height:8px;border-radius:50%;background:#ff5b4d}
  .actions{display:flex;flex-wrap:wrap;gap:12px}
  @media(max-width:600px){section{padding:18px}input,select{font-size:16px}.actions button{flex:1}}
  button.icon{width:44px;min-width:44px;height:44px;padding:0;flex:none;display:inline-flex;align-items:center;justify-content:center;font-size:20px;line-height:1}.actions button.icon{flex:none}.sr-only{position:absolute;width:1px;height:1px;padding:0;margin:-1px;overflow:hidden;clip:rect(0 0 0 0);white-space:nowrap;border:0}
`;

// Number fields follow the camera settings rule: up to 11 values are a list;
// more get a 10-step slider (11 evenly spaced stops on the field's step grid)
// beside an exact number field.
function decimals(step) { const text = String(step); return text.includes('.') ? text.length - text.indexOf('.') - 1 : 0; }
function onGrid(value, min, step) { return Number((min + Math.round((value - min) / step) * step).toFixed(Math.max(decimals(min), decimals(step)))); }
function numberChoices(field) {
  const count = Math.round((field.max - field.min) / field.step) + 1;
  if (field.max_reason || count > 11) return null;  // A camera-computed maximum keeps the number field.
  return Array.from({ length: count }, (_, i) => onGrid(field.min + i * field.step, field.min, field.step));
}
// A small positive minimum (0.25 of 40) is the first stop; the rest are spaced
// from zero, so they land on round values (4, 8, … rather than 4.25, 8.25, …).
function sliderStops(min, max, step) {
  const base = min > 0 && min <= max / 10 ? 0 : min;
  return Array.from({ length: 11 }, (_, i) => i ? Math.min(max, Math.max(min, onGrid(base + i * (max - base) / 10, min, step))) : min);
}
function nearest(stops, value) { return stops.reduce((best, stop, i) => Math.abs(stop - value) < Math.abs(stops[best] - value) ? i : best, 0); }

function command(element, detail) {
  element.dispatchEvent(new CustomEvent('camera-command', { detail, bubbles: true, composed: true }));
}

function defineElements() {
  // group="detection" or group="recording" shows one group of the camera's
  // motion settings (the SD card tab holds the recording group); without it,
  // all groups. Each panel saves and resets only its own fields.
  const PANELS = {
    detection: { title: 'Motion detection', saved: 'Motion settings saved on camera.' },
    recording: { title: 'Recording settings', saved: 'Recording settings saved on camera.' },
  };
  class MotionSettings extends HTMLElement {
    constructor() { super(); this.attachShadow({ mode: 'open' }); this.dirty = false; this.pending = false; }
    get panel() { return PANELS[this.getAttribute('group')] || PANELS.detection; }
    fields() { const group = this.getAttribute('group'); return (this.description?.fields || []).filter(field => !group || field.group === group); }
    shows(group) { const own = this.getAttribute('group'); return !own || own === group; }
    renderSpeedEquivalent() {
      const note = this.shadowRoot.querySelector('#speed-equivalent');
      if (!note) return;
      const speed = note.closest('form').elements.namedItem('speed');
      note.hidden = !this.captureWidth || !speed.value || !speed.validity.valid;
      note.textContent = note.hidden ? '' : `(${Number((Number(speed.value) * this.captureWidth / 100).toFixed(3))} px/s)`;
    }
    setCaptureWidth(width) {
      if (!Number.isFinite(width) || width <= 0 || width === this.captureWidth) return false;
      this.captureWidth = width;
      this.renderSpeedEquivalent();
      return true;
    }
    // Every valid field's current value; invalid ones keep the camera's value.
    collect() {
      const form = this.shadowRoot.querySelector('form'), settings = {};
      for (const field of this.fields()) {
        const control = form.elements[field.name];
        if (!control || control.disabled || (field.type === 'number' && (!control.checkValidity() || control.value === ''))) continue;
        settings[field.name] = field.type === 'boolean' ? control.checked : field.type === 'select' ? field.options[Number(control.value)].value : Number(control.value);
      }
      return settings;
    }
    reset() { this.description = null; this.status = null; this.analysisSize = null; this.captureWidth = 0; this.hasCaptureSize = false; this.dirty = false; this.pending = false; this.resetting = false; this.hidden = true; this.shadowRoot.innerHTML = ''; }
    handle(message) {
      if (message.type === 'settings') {
        const size = message.resolutions?.find(item => item.value === (message.capture_resolution ?? message.resolution));
        if (size) {
          this.hasCaptureSize = true;
          if (this.setCaptureWidth(size.width)) this.renderStatus();
        }
      } else if (message.type === 'motion') {
        this.description = message;
        this.hidden = false;
        const idle = 'Changes apply right away. Select Save to keep them after reboot.';
        if (message.live && this.resetting) {
          // Reset applies the defaults live; they stay unsaved until Save.
          this.pending = this.resetting = false;
          if (message.error) { this.setBusy(false); this.say(message.error); return; }
          this.dirty = true;
          this.render('Defaults applied. Select Save to keep them after reboot.');
          return;
        }
        if (message.live) { if (this.dirty) this.say(message.error || 'Live changes. Select Save to keep them after reboot.'); return; }
        // Replies to another panel's save: keep unsaved edits, otherwise show the camera's values.
        // After a resolution change the choices themselves change (the grids
        // offered), so redraw anyway: live edits are already applied on the
        // camera and come back in its values; they stay marked unsaved.
        if (!this.pending) {
          const refreshed = this.choicesStale;
          this.choicesStale = false;
          if (!this.dirty) this.render(idle);
          else if (refreshed) this.render('Live changes. Select Save to keep them after reboot.');
          return;
        }
        this.pending = false;
        if (message.error) { this.setBusy(false); this.say(message.error); return; }
        this.dirty = false;
        this.render(message.saved ? this.panel.saved : idle);
      } else if (message.type === 'motion_status') {
        this.status = message;
        // The normalized-speed firmware analyzes at one eighth of capture size.
        if (!this.hasCaptureSize && message.grid_cols && message.analysis_width)
          this.setCaptureWidth(message.analysis_width * 8);
        // The camera offers only the grids its resolution can give: fetch the
        // choices again when the analysis size changes.
        const size = message.analysis_width ? `${message.analysis_width}x${message.analysis_height}` : null;
        if (size && this.analysisSize && size !== this.analysisSize && this.shows('detection') && this.description && !this.pending) {
          this.choicesStale = true;
          command(this, { op: 'motion_get' });
        }
        if (size) this.analysisSize = size;
        this.renderStatus();
      }
    }
    say(text) { const status = this.shadowRoot.querySelector('form > .save-status'); if (status) status.textContent = text; }
    setBusy(busy) {
      this.shadowRoot.querySelectorAll('form button,form input,form select').forEach(control => {
        if (busy) { control.dataset.wasDisabled = String(control.disabled); control.disabled = true; } else control.disabled = control.dataset.wasDisabled === 'true';
      });
    }
    showLimit(control, max) {
      control.max = max;
      const note = control.closest('label')?.querySelector('.limit');
      const unit = this.description?.fields.find(field => field.name === control.name)?.unit || '';
      if (note) note.textContent = max > 0 ? `Up to ${max} ${unit} now, limited by ${note.dataset.reason}.` : `Not available now: ${note.dataset.reason} leave no room. Lower the resolution.`;
      // Keep an untouched field valid when the limit drops, e.g. after a resolution change.
      if (!this.dirty && Number(control.value) > max) control.value = max;
      control.dispatchEvent(new Event('sync'));
    }
    renderRecordingWarning() {
      const warning = this.shadowRoot.querySelector('#recording-warning');
      if (!warning) return;
      const record = this.shadowRoot.querySelector('input[name=record]');
      const sd = this.status?.sd;
      const message = record?.checked && sd && sd.state !== 'mounted'
        ? `${cardText(sd)}. The camera can't record clips right now.`
        : '';
      if (warning.textContent !== message) warning.textContent = message;
    }
    renderStatus() {
      this.renderRecordingWarning();
      const box = this.shadowRoot.querySelector('.live');
      if (!box || !this.status) return;
      const s = this.status;
      const telegram = this.shadowRoot.querySelector('input[name=notify_telegram]');
      if (telegram && !this.pending && typeof s.telegram_configured === 'boolean') {
        telegram.disabled = !s.telegram_configured;
      }
      for (const [name, max] of Object.entries(s.limits || {})) {
        const control = this.shadowRoot.querySelector(`form [name="${CSS.escape(name)}"]`);
        if (control && Number(control.max) !== max) this.showLimit(control, max);
      }
      const pills = [], notes = [];
      const recording = this.description?.values?.record;
      if (this.shows('detection')) {
        if (s.analysis_suspended) pills.push(['Motion analysis paused during manual recording', '']);
        else if (!s.enabled) pills.push(['Detection off', '']);
        else {
          pills.push([s.motion ? 'Motion detected' : 'No motion', s.motion ? 'on' : ''], [`Moving area ${(s.area ?? 0).toFixed(1)}%`, '']);
          // Older firmware already reports speed in analysis pixels per second.
          if (!s.grid_cols || this.captureWidth) {
            const speed = (s.speed ?? 0) * (s.grid_cols ? this.captureWidth / 100 : 1);
            pills.push([`Speed ${speed.toFixed(1)} px/s`, '']);
          }
          pills.push([`${(s.fps ?? 0).toFixed(1)} analyses/s`, '']);
        }
        if (s.analysis_width && s.analysis_height) pills.push([`Analysis ${s.analysis_width} × ${s.analysis_height} px`, '']);
        if (s.grid_cols && s.grid_rows) pills.push([`Grid ${s.grid_cols} × ${s.grid_rows}`, '']);
        if (s.grid_capped) notes.push(`Your saved grid needs a higher camera resolution; using ${s.grid_cols} × ${s.grid_rows} until then`);
      }
      if (this.shows('recording')) {
        if (s.recording) pills.push([`Recording ${formatDuration(s.clip_seconds)}`, 'rec']);
        // The recordings list below shows the card itself; the full panel says it here.
        if (!this.getAttribute('group')) notes.push(cardText(s.sd));
        if (!s.enabled && recording && this.getAttribute('group')) notes.push('Automatic recording requires motion detection (Motion detection tab)');
        if (s.recorder_error) notes.push(s.recorder_error);
        if (s.clock === false) notes.push('Camera clock not set yet; clips are named by uptime until it syncs.');
      }
      box.hidden = !pills.length;
      box.replaceChildren(...pills.map(([text, kind]) => { const pill = document.createElement('span'); pill.className = `pill ${kind}`; pill.textContent = text; return pill; }));
      const card = this.shadowRoot.querySelector('.card');
      card.textContent = notes.filter(Boolean).join(' · ');
      card.hidden = !card.textContent;
    }
    render(message) {
      const description = this.description;
      this.shadowRoot.innerHTML = `<style>${STYLE}
        fieldset{border:1px solid #2a352c;border-radius:8px;padding:18px;margin:0 0 18px;min-width:0}legend{padding:0 6px;color:#c5ed9f;font-weight:600}
        .fields{display:grid;grid-template-columns:repeat(auto-fit,minmax(min(100%,20rem),1fr));gap:16px}
        label{min-width:0}label small{color:#8fa585;font-size:12px;line-height:1.4}label small.limit{color:#c9b47c}
        .with-unit{display:flex;align-items:center;gap:8px}.with-unit span{color:#9fb293;white-space:nowrap}
        label.field-row{display:grid;grid-template-columns:minmax(0,1fr) auto;column-gap:12px;row-gap:4px;align-items:center;align-content:start}
        label.field-row>small{grid-column:1/-1}label.field-row .title{overflow-wrap:anywhere}
        #speed-equivalent{margin-inline-start:.5em;color:#9fb293;white-space:nowrap}
        label.select-row{grid-template-columns:auto minmax(0,1fr)}
        label.slider-row{grid-template-columns:minmax(0,1fr)}label.slider-row .slider{display:flex;align-items:center;gap:12px;min-width:0}
        label.slider-row input[type=number]{width:88px;flex:none;text-align:right;font-variant-numeric:tabular-nums}label.slider-row .unit{color:#9fb293;white-space:nowrap;min-width:4.5ch}
        input[type=range]{flex:1;width:auto;min-width:0;padding:0;border:none;background:transparent;accent-color:#00d4cb;cursor:pointer}
        label.toggle{display:flex;flex-wrap:wrap;align-items:center;gap:10px;min-height:44px}label.toggle input{width:24px;height:24px;min-height:0;margin:0;accent-color:#00d4cb;flex:none}
        label.toggle small{flex-basis:100%;padding-left:34px}.live{margin-bottom:6px}.card{margin:0 0 18px}
        :host([group=recording]){margin-bottom:18px}.save-status{margin:12px 0 18px}
        #recording-warning{color:#ffd58a;margin:0}#recording-warning:not(:empty){background:#3a2a12;border:1px solid #8a6421;border-radius:6px;padding:10px 12px;margin-bottom:12px}
      </style><section><header><h2></h2></header><div class="live pills" aria-live="polite"></div><p class="card muted"></p>
      <form><div class="actions"><button type="submit" class="icon" aria-label="Save" title="Save">${ICONS.save}</button><button type="button" class="secondary icon" aria-label="Reset to Default" title="Reset to Default">${ICONS.reset}</button></div><p class="save-status" role="status"></p>${this.shows('recording') ? '<p id="recording-warning" role="status"></p>' : ''}<div class="groups"></div></form></section>`;
      this.shadowRoot.querySelector('h2').textContent = this.panel.title;
      // The Motion detection tab already names this panel; keep the heading for screen readers.
      this.shadowRoot.querySelector('header').classList.toggle('sr-only', this.getAttribute('group') === 'detection');
      const groups = this.shadowRoot.querySelector('.groups');
      const titles = { detection: 'Detection', recording: 'SD card recording' };
      const sets = {};
      const single = Boolean(this.getAttribute('group'));
      if (single) groups.classList.add('fields');
      for (const field of this.fields()) {
        if (single && !sets[field.group]) sets[field.group] = groups;
        if (!sets[field.group]) {
          const set = document.createElement('fieldset');
          const legend = document.createElement('legend'); legend.textContent = titles[field.group] || field.group;
          const fields = document.createElement('div'); fields.className = 'fields';
          set.append(legend, fields); groups.append(set); sets[field.group] = fields;
        }
        const value = description.values[field.name];
        const label = document.createElement('label');
        const isPercentSpeed = field.name === 'speed' && field.unit === '%/s' && field.type === 'number';
        let control;
        if (field.type === 'boolean') {
          label.className = 'toggle';
          control = document.createElement('input'); control.type = 'checkbox'; control.checked = Boolean(value);
          label.append(control, document.createTextNode(field.label));
        } else {
          const text = document.createElement('span'); text.className = 'title'; text.textContent = field.label;
          if (isPercentSpeed) {
            const equivalent = document.createElement('span'); equivalent.id = 'speed-equivalent'; equivalent.hidden = true;
            text.append(equivalent);
          }
          label.append(text);
          if (field.type === 'select') {
            label.className = 'field-row select-row';
            control = document.createElement('select');
            field.options.forEach((option, index) => { const item = document.createElement('option'); item.value = String(index); item.textContent = field.name === 'method' && option.value === 'optical_flow' ? 'Optical flow' : option.label; control.append(item); });
            control.value = String(Math.max(0, field.options.findIndex(option => option.value === value)));
          } else if (numberChoices(field)) {
            // Few values: a list of them, as camera settings do.
            label.className = 'field-row select-row';
            control = document.createElement('select');
            for (const choice of numberChoices(field)) {
              const option = document.createElement('option');
              option.value = String(choice);
              option.textContent = field.unit ? `${choice} ${field.unit}` : String(choice);
              control.append(option);
            }
            control.value = String(value);
          } else {
            // Many values: a 10-step slider beside the exact number, as camera settings do.
            label.className = 'field-row slider-row';
            control = document.createElement('input'); control.type = 'number'; control.inputMode = 'decimal';
            control.min = field.min; control.max = field.max; control.step = field.step; control.value = value; control.required = true;
          }
          if (control.type === 'number') {
            const row = document.createElement('span'); row.className = 'slider';
            const slider = document.createElement('input'); slider.type = 'range'; slider.min = 0; slider.max = 10; slider.step = 1;
            slider.setAttribute('aria-label', field.label);
            // Stops follow the current maximum, which the camera may lower.
            const stops = () => sliderStops(Number(control.min), Number(control.max), field.step);
            const show = () => slider.setAttribute('aria-valuetext', field.unit ? `${control.value} ${field.unit}` : control.value);
            const follow = () => { if (control.value !== '') slider.value = nearest(stops(), Number(control.value)); show(); };
            slider.addEventListener('input', () => { control.value = String(stops()[slider.value]); show(); control.dispatchEvent(new Event('input')); });
            control.addEventListener('input', follow); control.addEventListener('sync', follow);
            follow();
            row.append(slider, control);
            if (field.unit) { const unit = document.createElement('span'); unit.className = 'unit'; unit.textContent = field.unit; row.append(unit); }
            label.append(row);
          } else label.append(control);
        }
        control.name = field.name;
        control.disabled = field.disabled === true;
        control.setAttribute('aria-label', field.label);
        if (isPercentSpeed) control.setAttribute('aria-describedby', 'speed-equivalent');
        if (field.name === 'record') control.setAttribute('aria-describedby', 'recording-warning');
        if (field.help) { const help = document.createElement('small'); help.className = 'help'; help.textContent = field.help; label.append(help); }
        if (field.max_reason) {
          // The camera computes this maximum; it follows resolution and memory.
          const limit = document.createElement('small'); limit.className = 'limit'; limit.dataset.reason = field.max_reason;
          label.append(limit);
          this.showLimit(control, field.max);
        }
        control.addEventListener('input', () => {
          this.dirty = true;
          if (isPercentSpeed) this.renderSpeedEquivalent();
          if (field.name === 'record') this.renderRecordingWarning();
          // Apply live, as camera settings do; Save also stores them.
          if (this.pending || !control.checkValidity() || control.value === '') return;
          command(this, { op: 'motion_set', settings: this.collect() });
        });
        sets[field.group].append(label);
      }
      this.renderSpeedEquivalent();
      this.say(message);
      this.renderStatus();
      const form = this.shadowRoot.querySelector('form');
      const send = detail => {
        if (this.pending) return;
        this.pending = true; this.dirty = true; this.setBusy(true); this.say('Saving on camera…');
        command(this, detail);
      };
      form.onsubmit = event => {
        event.preventDefault();
        if (!form.reportValidity()) return;
        send({ op: 'motion_apply', settings: this.collect() });
      };
      form.querySelector('button[type=button]').onclick = () => {
        // Applies the panel's own fields' defaults live, without saving, as
        // the camera settings' Reset does; Save keeps them after reboot.
        const defaults = description.defaults;
        if (this.pending || !defaults) return;
        this.pending = this.resetting = true; this.setBusy(true); this.say('Applying defaults…');
        command(this, { op: 'motion_set', settings: Object.fromEntries(this.fields().filter(field => field.name in defaults).map(field => [field.name, defaults[field.name]])) });
      };
    }
  }

  // Recordings by local calendar day: date tabs, and for the chosen day a
  // timeline of its clips. Clicking the timeline plays the clip there, from
  // that moment, on the host's camera preview; playback continues with the
  // day's next clip.
  const dayKey = date => `${date.getFullYear()}-${String(date.getMonth() + 1).padStart(2, '0')}-${String(date.getDate()).padStart(2, '0')}`;
  function dayLabel(key) {
    if (!key) return 'Clock not set';
    const [year, month, day] = key.split('-').map(Number);
    const date = new Date(year, month - 1, day), today = new Date();
    if (key === dayKey(today)) return 'Today';
    if (key === dayKey(new Date(today.getFullYear(), today.getMonth(), today.getDate() - 1))) return 'Yesterday';
    return date.toLocaleDateString(undefined, { weekday: 'short', month: 'short', day: 'numeric', ...(year === today.getFullYear() ? {} : { year: 'numeric' }) });
  }
  const HOUR = 3600000;
  const FOLLOW_PAUSE = 10000;  // ms the playhead leaves a scrolled timeline alone.

  class Recordings extends HTMLElement {
    constructor() {
      super(); this.attachShadow({ mode: 'open' });
      this.list = null; this.transfer = null; this.cache = null; this.player = null; this.selected = null;
      // Where the selected clip's controls show: under the timeline when the
      // clip was picked there, otherwise in its row of the list.
      this.barAt = 'row';
      // When the person last scrolled the timeline: the playhead stops
      // pulling it back for a while so they can look around.
      this.userScrolledAt = 0;
      this.playMode = false;
      // The clip index and details are loaded only while the SD card tab is
      // visible: on a card with thousands of clips each request holds up the
      // camera's video. Changes while hidden mark the list stale instead.
      this.stale = false;
      this.recording = false; this.formatting = false; this.manual = null; this.manualPending = false; this.manualError = '';
      this.thumbnails = new Map();
      this.thumbnailRows = new Map();
      this.thumbnailVisible = new Set();
      this.thumbnailId = 0;
      this.thumbnailObserver = new IntersectionObserver(entries => {
        for (const entry of entries) {
          const name = entry.target.dataset.thumbnail;
          if (entry.target !== this.thumbnailRows.get(name)?.parentElement) continue;
          if (entry.isIntersecting) this.thumbnailVisible.add(name);
          else this.thumbnailVisible.delete(name);
        }
        this.requestThumbnail();
      });
      this.clearIndex();
    }
    clearIndex() {
      // names: every clip, newest first (null until loaded); details: the camera's
      // size, length and picture size per clip, fetched for the open day.
      this.names = null; this.indexLoad = null; this.details = new Map();
      this.infoPending = []; this.infoUnavailable = new Set();
      this.day = null; this.active = ''; this.live = null; this.view = null; this.zoom = 1; this.center = null;
    }
    onVisibilityChange = () => { void this.keepScreenAwake(); };
    // Play mode stops the camera's capture (live images, motion detection and
    // recording) while a clip is open here. Only the visible SD card tab can
    // hold it: leaving the tab, disconnecting or closing the page ends it.
    // The camera also ends it when the viewer disconnects or goes silent.
    setPlayMode(active) {
      if (active && this.closest('[role=tabpanel]')?.hidden) return;
      if (active === this.playMode) return;
      this.playMode = active;
      command(this, { op: 'play_mode', active });
    }
    onPageHide = () => { if (this.playMode) this.closeClip(); };
    // Leaving the SD card tab closes the open clip, so the live stream resumes.
    // Downloads being saved continue.
    visible() { return !this.closest('[role=tabpanel]')?.hidden; }
    // Reloads the list now if the tab is visible, otherwise when it is shown.
    refresh() { if (this.visible()) { this.stale = false; this.request(); } else this.stale = true; }
    onTabChange = () => {
      if (this.visible()) {
        if (this.stale && this.list) this.refresh();
        else this.requestThumbnail();
        return;
      }
      if (!this.selected && !this.player) return;
      this.closeClip();
      if (this.list && !this.dialogOpen()) this.render();
    };
    connectedCallback() {
      document.addEventListener('visibilitychange', this.onVisibilityChange);
      window.addEventListener('pagehide', this.onPageHide);
      this.tabs = this.closest('sensorfan-camera-tabs');
      this.tabs?.addEventListener('camera-tab-change', this.onTabChange);
    }
    disconnectedCallback() {
      document.removeEventListener('visibilitychange', this.onVisibilityChange);
      window.removeEventListener('pagehide', this.onPageHide);
      this.tabs?.removeEventListener('camera-tab-change', this.onTabChange);
      if (this.transfer) command(this, { op: 'recording_cancel' });
      this.finishTransfer();
      this.stopPlayer();
      this.clearThumbnails();
      this.thumbnailObserver.disconnect();
    }
    async keepScreenAwake() {
      const transfer = this.transfer;
      if (!transfer || (transfer.purpose !== 'save' && !transfer.saveWhenDone) ||
          transfer.wakeLockPending || (transfer.wakeLock && !transfer.wakeLock.released) ||
          document.visibilityState !== 'visible' || !navigator.wakeLock) return;
      transfer.wakeLockPending = true;
      try {
        const lock = await navigator.wakeLock.request('screen');
        if (this.transfer === transfer && document.visibilityState === 'visible') transfer.wakeLock = lock;
        else await lock.release();
      } catch { /* The browser can deny a wake lock while the download continues. */ }
      finally { transfer.wakeLockPending = false; }
    }
    finishTransfer() {
      const transfer = this.transfer;
      this.transfer = null;
      if (transfer?.wakeLock) void transfer.wakeLock.release().catch(() => {});
      return transfer;
    }
    reset() {
      this.stopPlayer();
      this.finishTransfer();
      this.playMode = false;  // The camera ends play mode when the viewer disconnects.
      this.stale = false;
      this.list = null; this.cache = null; this.selected = null; this.recording = false; this.formatting = false;
      this.manual = null; this.manualPending = false; this.manualError = '';
      this.clearThumbnails();
      this.thumbnailObserver.disconnect();
      this.clearIndex();
      this.hidden = true; this.shadowRoot.innerHTML = '';
    }
    dialogOpen() { return Boolean(this.shadowRoot.querySelector('dialog[open]')); }
    handle(message) {
      if (message.type === 'recordings') {
        // Card state, manual recording and the newest clips; every change of
        // the files (delete, format, a finished clip) also reloads the index.
        this.list = message; this.hidden = false;
        this.manual = message.manual_recording ?? this.manual;
        for (const file of message.files || []) this.details.set(file.name, file);
        if (message.error && this.formatting) this.formatting = false;  // The camera refused to format.
        if (this.visible()) this.loadIndex(); else this.stale = true;
        // Keep an open confirmation dialog; render once it closes.
        if (this.dialogOpen()) return;
        this.render(); if (message.error) this.say(message.error);
      }
      else if (message.type === 'recording_index') this.indexArrived(message);
      else if (message.type === 'recording_info') {
        for (const file of message.files || []) this.details.set(file.name, file);
        for (const name of this.infoPending) if (!this.details.has(name)) this.infoUnavailable.add(name);
        this.infoPending = [];
        if (this.list && !this.dialogOpen()) this.render();
      }
      else if (message.type === 'download') this.downloadStarted(message);
      else if (message.type === 'recording_thumbnail') this.thumbnailArrived(message);
      else if (message.type === 'motion_status' || message.type === 'manual_recording') {
        const wasManual = this.manual && this.manual !== 'idle';
        this.manual = message.manual_recording ?? this.manual;
        if (message.type === 'manual_recording') {
          this.manualPending = false;
          this.manualError = message.error || '';
        }
        const finishedManual = wasManual && this.manual === 'idle';
        if (finishedManual && message.recorder_error) this.manualError = message.recorder_error;
        if (message.type === 'motion_status') this.live = message.recording && message.clip ? { name: message.clip, seconds: message.clip_seconds || 0 } : null;
        if (this.formatting && message.sd?.state !== 'formatting' && message.format_result) {
          // The camera clears format_result when a format starts, so its return marks the end.
          this.formatting = false;
          this.refresh();
          setTimeout(() => this.say(message.format_result), 300);
        } else if (this.list && message.sd && message.sd.state !== this.list.sd?.state) {
          this.clearThumbnails();
          this.list.sd = message.sd;
          const card = this.shadowRoot.querySelector('.card');
          if (card) card.textContent = cardText(message.sd);
          // A card inserted, removed or remounted while connected changes the
          // files too; the list was fetched for the previous card state.
          if (message.sd.state !== 'formatting') this.refresh();
        }
        // Refresh once a clip finishes so it appears with its final length.
        if (((this.recording && !message.recording) || finishedManual) && this.list) this.refresh();
        this.recording = Boolean(message.recording);
        this.updateRecordingActions();
      }
    }
    request() { command(this, { op: 'recordings', offset: 0 }); }
    loadIndex() {
      this.indexLoad = { names: [], next: 0 };
      command(this, { op: 'recording_index', offset: 0 });
    }
    indexArrived(message) {
      const load = this.indexLoad, names = message.names || [];
      if (!load || message.offset !== load.next) return;  // A reply to an older request.
      load.names.push(...names);
      load.next += names.length;
      if (names.length && load.next < message.total) { command(this, { op: 'recording_index', offset: load.next }); return; }
      this.indexLoad = null;
      this.names = load.names;
      this.active = message.active || '';
      // Forget details of clips that are gone or were still recording.
      const known = new Set(this.names);
      for (const [name, file] of this.details) if (!known.has(name) || file.recording || name === this.active) this.details.delete(name);
      for (const name of this.thumbnails.keys()) if (!known.has(name)) this.dropThumbnail(name);
      this.infoUnavailable.clear();
      if (this.selected && !known.has(this.selected)) this.closeClip();
      const days = this.days();
      if (!days.some(day => day.key === this.day)) this.day = days[0]?.key ?? null;
      if (this.list && !this.dialogOpen()) this.render();
    }
    // Days newest first; each day's clips oldest first.
    days() {
      const groups = new Map();
      // Until the index arrives (older firmware never sends it), the newest clips
      // from the recordings list stand in.
      for (const name of this.names ?? (this.list?.files || []).map(file => file.name)) {
        const start = clipStart(name), key = start ? dayKey(start) : '';
        if (!groups.has(key)) groups.set(key, []);
        groups.get(key).push(name);
      }
      // Names sort chronologically: YYYYMMDD/HHMMSS[A-Z].AVI.
      return [...groups].map(([key, names]) => ({ key, names: names.sort() }))
        .sort((a, b) => (a.key === '') - (b.key === '') || b.key.localeCompare(a.key));
    }
    requestDetails(names) {
      // One batch in flight keeps a busy day's clip list from filling the
      // camera's command queue and blocking controls such as Stop recording.
      if (this.infoPending.length || !this.visible()) return;
      // Small batches: the camera reads each new clip's header from the card
      // while the video waits; it remembers them afterwards.
      this.infoPending = names.filter(name => !this.details.has(name) && !this.infoUnavailable.has(name)).slice(0, 10);
      if (this.infoPending.length) command(this, { op: 'recording_info', names: this.infoPending });
    }
    dropThumbnail(name) {
      const url = this.thumbnails.get(name);
      if (url) URL.revokeObjectURL(url);
      this.thumbnails.delete(name);
    }
    clearThumbnails() {
      clearTimeout(this.thumbnailPending?.timer);
      this.thumbnailPending = null;
      for (const name of this.thumbnails.keys()) this.dropThumbnail(name);
      for (const image of this.thumbnailRows.values()) {
        image.hidden = true;
        image.removeAttribute('src');
      }
      this.thumbnailVisible.clear();
    }
    requestThumbnail() {
      if (!this.list?.thumbnails || !this.visible() || this.thumbnailPending || this.formatting ||
          this.transfer || this.playMode) return;
      const name = [...this.thumbnailVisible].find(name => !this.thumbnails.has(name) && !this.stillRecording(name));
      if (!name) return;
      const id = ++this.thumbnailId;
      this.thumbnailPending = { id, name, timer: setTimeout(() => this.thumbnailArrived({ id, name }), 8000) };
      command(this, { op: 'recording_thumbnail', id, name });
    }
    thumbnailArrived({ id, name, jpeg }) {
      const pending = this.thumbnailPending;
      if (pending?.id !== id || pending.name !== name) return;
      clearTimeout(pending.timer);
      this.thumbnailPending = null;
      let url = null;
      if (typeof jpeg === 'string' && jpeg.length <= 5464) {
        try {
          const bytes = Uint8Array.from(atob(jpeg), char => char.charCodeAt(0));
          if (bytes.length <= 4096 && bytes[0] === 0xff && bytes[1] === 0xd8)
            url = URL.createObjectURL(new Blob([bytes], { type: 'image/jpeg' }));
        } catch { /* The clip remains playable if the preview couldn't be decoded. */ }
      }
      const known = this.names ?? (this.list?.files || []).map(file => file.name);
      if (known.includes(name)) {
        if (this.thumbnails.size >= 64) this.dropThumbnail(this.thumbnails.keys().next().value);
        this.thumbnails.set(name, url);
        const image = this.thumbnailRows.get(name);
        if (image && url) { image.src = url; image.hidden = false; }
      } else if (url) URL.revokeObjectURL(url);
      this.requestThumbnail();
    }
    stillRecording(name) { return name === this.active || name === this.live?.name || Boolean(this.details.get(name)?.recording); }
    updateRecordingActions() {
      const record = this.shadowRoot.querySelector('.record');
      if (!record) return;
      const active = this.manual === 'active', stopping = this.manual === 'stopping';
      const card = this.list.sd?.state;
      record.hidden = this.manual === null;
      record.disabled = Boolean(this.transfer || this.player) || this.manualPending || stopping || this.formatting || (!active && card !== 'mounted');
      record.textContent = active ? 'Stop recording' : 'Start recording';
      this.shadowRoot.querySelector('.manual-status').textContent = this.manualError ||
        (stopping ? 'Finalizing recording…' : active ? 'Manual recording · motion analysis paused' : '');
      this.shadowRoot.querySelector('.format').disabled = active || stopping || this.manualPending || this.formatting ||
        Boolean(this.transfer) || !['mounted', 'error'].includes(card);
    }
    confirmFormat() {
      const dialog = this.shadowRoot.querySelector('dialog');
      dialog.returnValue = '';
      dialog.onclose = () => {
        if (dialog.returnValue === 'format') {
          this.formatting = true;
          this.clearThumbnails();
          this.closeClip(); this.cache = null;
          command(this, { op: 'sd_format' });
          this.render();
          this.say('Formatting SD card… this can take a minute.');
        } else this.render();
      };
      dialog.showModal();
      dialog.querySelector('.keep').focus();
    }
    say(text) { const status = this.shadowRoot.querySelector('section > [role=status]'); if (status) status.textContent = text; }
    // Returns true when the chunk belongs to a recording download.
    binary(buffer) {
      if (!(buffer instanceof ArrayBuffer) || buffer.byteLength < 16) return false;
      const view = new DataView(buffer);
      if (view.getUint32(0, true) !== FILE_MAGIC) return false;
      const transfer = this.transfer;
      const id = view.getUint32(4, true), total = view.getUint32(8, true), offset = view.getUint32(12, true);
      if (!transfer?.stream || transfer.id !== id || total !== transfer.size || offset !== transfer.received) return true;
      try { transfer.stream.push(new Uint8Array(buffer, 16)); }
      catch (error) { this.cancel(); this.say(error.message); return true; }
      transfer.received = transfer.stream.received;
      this.progress();
      if (this.player?.stream === transfer.stream) this.framesArrived();
      if (transfer.stream.complete) this.downloadFinished();
      return true;
    }
    downloadStarted(message) {
      const transfer = this.transfer;
      if (!transfer || (message.name !== transfer.name && (message.id === undefined || message.id !== transfer.id))) return;
      if (message.error) {
        this.finishTransfer();
        this.stopPlayer();
        if (transfer.purpose === 'play') this.setPlayMode(false);
        this.render(); this.say(message.error); return;
      }
      if (message.id === undefined) return;
      Object.assign(transfer, { id: message.id, size: message.size, received: 0, stream: new AviStream(message.size) });
      if (transfer.purpose === 'play') this.play(transfer.name, transfer.stream, transfer.seek);  // Starts with the first frames.
      else this.progress();
    }
    downloadFinished() {
      const transfer = this.finishTransfer();
      const blob = new Blob([transfer.stream.bytes], { type: 'video/x-msvideo' });
      this.cache = { name: transfer.name, blob, stream: transfer.stream };
      this.render();
      if (transfer.purpose === 'save' || transfer.saveWhenDone) this.save(transfer.name, blob);
      if (this.player?.stream === transfer.stream) this.framesArrived();
    }
    save(name, blob) {
      const url = URL.createObjectURL(blob);
      const link = document.createElement('a');
      link.href = url; link.download = downloadName(name);
      this.shadowRoot.append(link); link.click(); link.remove();
      setTimeout(() => URL.revokeObjectURL(url), 60000);
      this.say(`Saved ${link.download}`);
    }
    fetch(name, purpose, seek = 0) {
      if (this.cache?.name === name) { if (purpose === 'save') this.save(name, this.cache.blob); else this.play(name, this.cache.stream, seek); return; }
      if (this.transfer) {
        if (this.transfer.name === name && purpose === 'play') this.transfer.seek = seek;
        // Saving the clip that is still streaming into the player: save it when it completes.
        if (purpose === 'save' && this.transfer.name === name) {
          this.transfer.saveWhenDone = true;
          void this.keepScreenAwake();
          this.say('The download starts when the clip has finished loading.');
          this.render();
        }
        return;
      }
      if (purpose === 'play') this.setPlayMode(true);
      this.transfer = { name, purpose, seek, id: undefined, size: 0, received: 0, stream: null };
      void this.keepScreenAwake();
      this.render();
      command(this, { op: 'recording_download', name });
    }
    cancel() {
      if (!this.transfer) return;
      const { stream, purpose } = this.finishTransfer();
      command(this, { op: 'recording_cancel' });
      if (purpose === 'play' && !this.player) this.setPlayMode(false);
      if (stream && this.player?.stream === stream) this.stopPlayer();
      this.render();
      this.say('Download cancelled.');
    }
    progress() {
      const text = this.shadowRoot.querySelector('.transfer-text');
      const transfer = this.transfer;
      if (!text || !transfer) return;
      const what = transfer.purpose === 'play' ? 'Loading clip' : 'Downloading';
      text.textContent = transfer.size ? `${what} · ${formatBytes(transfer.received)} of ${formatBytes(transfer.size)} · capture and recording paused` : 'Starting…';
      this.updateSlider();
    }
    stopPlayer(releasePause = true) {
      if (!this.player) return;
      clearTimeout(this.player.timer);
      const url = this.player.url;
      this.player = null;
      this.showClipFrame(null);
      if (url) URL.revokeObjectURL(url);
      if (releasePause) this.setPlayMode(false);
    }
    showClipFrame(url) {
      this.dispatchEvent(new CustomEvent('recording-frame', { detail: { url }, bubbles: true, composed: true }));
    }
    select(name) {
      if (name === this.selected) return;
      this.closeClip();
      this.selected = name;
      this.render();
    }
    // Stops the selected clip's playback, and its loading unless it is being saved.
    closeClip(releasePause = true) {
      const transfer = this.transfer;
      if (transfer?.purpose === 'play' && !transfer.saveWhenDone && transfer.name === this.selected) {
        this.finishTransfer();
        command(this, { op: 'recording_cancel' });
        if (!this.player && releasePause) this.setPlayMode(false);
      }
      this.stopPlayer(releasePause);
      this.selected = null;
    }
    // Plays a clip from `seconds` in: what clicking the timeline does.
    playAt(name, seconds = 0, releasePause = true) {
      if (this.stillRecording(name)) { this.say('This clip is still recording.'); return; }
      const player = this.player;
      if (player?.name === name) {
        clearTimeout(player.timer);
        Object.assign(player, { seek: seconds, shown: -1, playing: true, waiting: false });
        this.updatePlayButton();
        this.framesArrived();
        return;
      }
      const transfer = this.transfer;
      if (transfer && transfer.name !== name && (transfer.purpose === 'save' || transfer.saveWhenDone)) { this.say('Wait until the download finishes.'); return; }
      if (this.selected !== name) this.closeClip(releasePause);
      this.selected = name;
      this.fetch(name, 'play', seconds);
    }
    // Plays a stream that may still be downloading.
    play(name, stream, seek = 0) {
      this.stopPlayer(false);
      if (stream.complete && !stream.frames.length) { this.setPlayMode(false); this.say('This clip has no frames.'); return; }
      this.setPlayMode(true);
      this.player = { name, stream, seek, index: 0, shown: -1, playing: true, waiting: false, timer: 0, url: '' };
      this.selected = name;
      this.render();
      this.framesArrived();
    }
    loading() { return Boolean(this.player && this.transfer?.stream === this.player.stream); }
    updateSlider() {
      const range = this.shadowRoot.querySelector('.clip-bar input[type=range]');
      if (!range) return;
      const player = this.player, stream = player?.stream;
      const transfer = this.transfer?.name === this.selected ? this.transfer : null;
      const total = stream?.totalFrames || (stream?.complete ? stream.frames.length : 0);
      const loaded = transfer ? (transfer.size ? transfer.received / transfer.size : 0) : player ? 1 : 0;
      range.style.setProperty('--loaded', `${loaded * 100}%`);
      range.max = Math.max(0, total - 1);
      range.value = player ? player.shown < 0 && total ? Math.round(player.seek * 1e6 / stream.frameMicros) : player.index : 0;
      range.disabled = !total || !stream?.frames.length;
      range.hidden = !player && !transfer;
    }
    framesArrived() {
      const player = this.player;
      if (!player) return;
      const stream = player.stream, frames = stream.frames.length;
      this.updateSlider();
      if (player.shown < 0) {
        // Start at the clicked moment once its frame has arrived.
        let target = Math.round(player.seek * 1e6 / stream.frameMicros);
        if (stream.totalFrames) target = Math.min(target, stream.totalFrames - 1);
        if (frames > target || (stream.complete && frames)) { this.showFrame(target); this.schedule(); }
        else this.updateTime();
      }
      else if (player.waiting && player.index + 1 < frames) { player.waiting = false; this.schedule(); }
      else if (player.waiting) this.updateTime();
      if (stream.complete && !frames) { this.stopPlayer(); this.render(); this.say('This clip has no frames.'); }
    }
    updateTime() {
      const player = this.player, time = this.shadowRoot.querySelector('.clip-bar .time');
      const head = this.shadowRoot.querySelector('.playhead');
      if (!player) { if (head) head.hidden = true; return; }
      const micros = player.stream.frameMicros, frames = player.stream.totalFrames || player.stream.frames.length;
      const seconds = (player.shown < 0 ? player.seek : player.index * micros / 1e6), length = frames * micros / 1e6;
      const start = clipStart(player.name);
      if (time) {
        time.textContent = player.shown < 0 ? 'Loading clip…' :
          `${formatDuration(seconds)} / ${formatDuration(length)}${start ? ' · ' + new Date(start.getTime() + seconds * 1000).toLocaleTimeString() : ''}${player.waiting ? ' · Buffering…' : ''}`;
      }
      // The playhead follows the clip on the open day's timeline.
      const view = this.view;
      if (head) {
        const at = start ? start.getTime() + seconds * 1000 : NaN;
        head.hidden = !view || !(at >= view.from && at <= view.to);
        if (!head.hidden) {
          head.style.left = `${(at - view.from) / (view.to - view.from) * 100}%`;
          const scroller = head.closest('.scroller'), x = (at - view.from) / (view.to - view.from) * scroller.scrollWidth;
          const right = scroller.scrollLeft + scroller.clientWidth;
          if ((x < scroller.scrollLeft || x > right) && Date.now() - this.userScrolledAt > FOLLOW_PAUSE) {
            const margin = scroller.clientWidth / 8;
            const left = x < scroller.scrollLeft ? x - margin : x - scroller.clientWidth + margin;
            scroller.scrollTo({ left, behavior: matchMedia('(prefers-reduced-motion: reduce)').matches ? 'instant' : 'smooth' });
          }
        }
      }
    }
    showFrame(index) {
      const player = this.player;
      if (!player || !player.stream.frames.length) return;
      const frames = player.stream.frames;
      player.index = Math.min(Math.max(0, index), frames.length - 1);
      player.shown = player.index;
      const frame = frames[player.index];
      const url = URL.createObjectURL(new Blob([player.stream.bytes.subarray(frame.offset, frame.offset + frame.length)], { type: 'image/jpeg' }));
      const previous = player.url;
      player.url = url;
      this.showClipFrame(url);
      if (previous) URL.revokeObjectURL(previous);
      this.updateSlider();
      this.updateTime();
    }
    // The clip after `name` on its day that can be played, if any.
    nextClip(name) {
      const start = clipStart(name);
      if (!start) return null;
      const day = this.days().find(entry => entry.key === dayKey(start));
      return day?.names.slice(day.names.indexOf(name) + 1).find(next => !this.stillRecording(next)) || null;
    }
    schedule() {
      const player = this.player;
      if (!player || !player.playing || player.shown < 0) return;
      clearTimeout(player.timer);
      player.timer = setTimeout(() => {
        if (this.player !== player) return;
        if (player.index + 1 < player.stream.frames.length) { this.showFrame(player.index + 1); this.schedule(); return; }
        if (this.loading()) { player.waiting = true; this.updateTime(); return; }  // Resumes in framesArrived().
        // Like a timeline: continue with the day's next clip.
        const next = this.nextClip(player.name);
        if (next) { this.playAt(next, 0, false); return; }
        player.playing = false; this.updatePlayButton();
      }, player.stream.frameMicros / 1000);
    }
    updatePlayButton() {
      const button = this.shadowRoot.querySelector('.clip-bar .play');
      if (!button) return;
      const playing = Boolean(this.player?.playing), label = playing ? 'Pause' : 'Play';
      button.textContent = playing ? ICONS.pause : ICONS.play;
      button.setAttribute('aria-label', label); button.title = label;
    }
    clipTitle(name) { const start = clipStart(name); return start ? start.toLocaleTimeString() : `${name} (clock not set)`; }
    clipDetails(name) {
      const file = this.details.get(name);
      if (this.stillRecording(name)) return 'Recording now';
      if (!file) return 'Loading details…';
      return [file.duration ? formatDuration(file.duration) : file.complete === false ? 'Incomplete clip' : '', file.width ? `${file.width} × ${file.height}` : '', formatBytes(file.size)].filter(Boolean).join(' · ');
    }
    // The open day's timeline: one bar per clip, placed by start time and
    // length, over the hours the day's clips span. Zoom widens it inside a
    // scrolling box, down to about a minute across, so back-to-back clips
    // separate; a click plays the clip at the clicked time, or the nearest.
    timeline(day) {
      const box = document.createElement('div'); box.className = 'timeline';
      const clips = day.names.map(name => {
        const file = this.details.get(name);
        const seconds = this.live?.name === name ? this.live.seconds : file?.duration || 0;
        return { name, start: clipStart(name).getTime(), seconds };
      });
      const from = Math.floor(Math.min(...clips.map(clip => clip.start)) / HOUR) * HOUR;
      let to = Math.ceil(Math.max(...clips.map(clip => clip.start + clip.seconds * 1000 + 1)) / HOUR) * HOUR;
      if (to - from < HOUR) to = from + HOUR;
      const maxZoom = 2 ** Math.max(0, Math.floor(Math.log2((to - from) / 60000)));
      this.zoom = Math.min(Math.max(1, this.zoom), maxZoom);
      this.view = { from, to };
      const at = time => `${(time - from) / (to - from) * 100}%`;
      const tools = document.createElement('div'); tools.className = 'timeline-tools';
      const span = document.createElement('span'); span.className = 'muted';
      const clock = time => new Date(time).toLocaleTimeString([], { hour: 'numeric', minute: '2-digit' });
      span.textContent = `${clock(from)} – ${clock(to)}${this.zoom > 1 ? ` · ${this.zoom}×` : ''}`;
      const zoomButton = (text, label, factor, disabled) => {
        const button = document.createElement('button'); button.type = 'button'; button.className = 'secondary';
        button.textContent = text; button.setAttribute('aria-label', label); button.disabled = disabled; button.dataset.focus = `zoom:${label}`;
        button.onclick = () => { this.center = this.visibleCenter(); this.zoom *= factor; this.render(); };
        return button;
      };
      tools.append(span, zoomButton('−', 'Zoom out', 1 / 2, this.zoom <= 1), zoomButton('+', 'Zoom in', 2, this.zoom >= maxZoom));
      const scroller = document.createElement('div'); scroller.className = 'scroller';
      const scrolled = () => { this.userScrolledAt = Date.now(); };
      for (const type of ['pointerdown', 'wheel', 'touchstart', 'keydown']) scroller.addEventListener(type, scrolled, { passive: true });
      const canvas = document.createElement('div'); canvas.className = 'canvas'; canvas.style.width = `${this.zoom * 100}%`;
      const track = document.createElement('div'); track.className = 'track';
      track.setAttribute('role', 'group'); track.setAttribute('aria-label', `Timeline of ${dayLabel(day.key)}: select a clip to play it`);
      // Labels about every quarter of the visible width.
      const visibleMinutes = (to - from) / 60000 / this.zoom;
      const step = [1, 2, 5, 10, 15, 30, 60, 120, 180, 240, 360, 720].find(minutes => visibleMinutes / minutes <= 4) || 1440;
      const ticks = document.createElement('div'); ticks.className = 'ticks'; ticks.setAttribute('aria-hidden', 'true');
      for (let time = from; time <= to; time += step * 60000) {
        const line = document.createElement('i'); line.style.left = at(time); track.append(line);
        const label = document.createElement('span'); label.style.left = at(time); label.textContent = clock(time);
        ticks.append(label);
      }
      for (const clip of clips) {
        const segment = document.createElement('button'); segment.type = 'button';
        segment.className = `segment${clip.name === this.selected ? ' selected' : ''}${this.stillRecording(clip.name) ? ' live' : ''}`;
        segment.style.left = at(clip.start);
        segment.style.width = `max(6px, ${clip.seconds * 1000 / (to - from) * 100}%)`;
        segment.dataset.name = clip.name; segment.dataset.focus = `segment:${clip.name}`;
        segment.setAttribute('aria-label', `Play ${this.clipTitle(clip.name)} · ${this.clipDetails(clip.name)}`);
        track.append(segment);
      }
      const head = document.createElement('div'); head.className = 'playhead'; head.hidden = true; track.append(head);
      track.onclick = event => {
        // Picking a clip here keeps its controls next to the timeline, and
        // the playhead may follow it again.
        this.barAt = 'timeline'; this.userScrolledAt = 0;
        const segment = event.target.closest('.segment');
        if (segment && event.detail === 0) { this.playAt(segment.dataset.name, 0); return; }  // Keyboard: from the start.
        const rect = track.getBoundingClientRect();
        const time = from + (event.clientX - rect.left) / rect.width * (to - from);
        // Bars have a minimum width, so pick by time: the clip there, else the nearest.
        const distance = clip => Math.max(clip.start - time, time - clip.start - clip.seconds * 1000, 0);
        const clip = clips.reduce((best, entry) => !best || distance(entry) < distance(best) ? entry : best, null);
        if (!clip) return;
        const offset = time - clip.start;
        this.playAt(clip.name, offset > 0 && offset < clip.seconds * 1000 ? offset / 1000 : 0);
      };
      canvas.append(track, ticks);
      scroller.append(canvas);
      box.append(tools, scroller);
      return box;
    }
    // The time at the middle of the visible part of the timeline.
    visibleCenter() {
      const scroller = this.shadowRoot.querySelector('.timeline .scroller'), view = this.view;
      if (!scroller || !view || !scroller.scrollWidth) return null;
      return view.from + (scroller.scrollLeft + scroller.clientWidth / 2) / scroller.scrollWidth * (view.to - view.from);
    }
    scrollTimelineTo(time) {
      const scroller = this.shadowRoot.querySelector('.timeline .scroller'), view = this.view;
      if (!scroller || !view || time === null) return;
      scroller.scrollLeft = (time - view.from) / (view.to - view.from) * scroller.scrollWidth - scroller.clientWidth / 2;
    }
    // The controls belong to the selected row.
    clipBar(name) {
      const bar = document.createElement('div'); bar.className = 'clip-bar';
      const start = clipStart(name);
      const title = start ? `${dayLabel(dayKey(start))} · ${start.toLocaleTimeString()}` : this.clipTitle(name);
      bar.innerHTML = `<input type="range" min="0" value="0" aria-label="Clip position" hidden><span class="time"></span><div class="actions"><button type="button" class="play icon" data-focus="bar:play" aria-label="Play" title="Play">${ICONS.play}</button><button type="button" class="secondary save-clip icon" data-focus="bar:save" aria-label="Download" title="Download">${ICONS.download}</button><button type="button" class="danger delete icon" data-focus="bar:delete" aria-label="Delete" title="Delete">${ICONS.delete}</button><button type="button" class="secondary close icon" data-focus="bar:close" aria-label="Close" title="Close">${ICONS.close}</button></div>`;
      const player = this.player?.name === name ? this.player : null;
      const transfer = this.transfer, otherTransfer = Boolean(transfer && transfer.name !== name), recording = this.stillRecording(name);
      const play = bar.querySelector('.play'), save = bar.querySelector('.save-clip'), remove = bar.querySelector('.delete'), close = bar.querySelector('.close');
      for (const control of [play, save, remove, close]) control.setAttribute('aria-description', title);
      play.disabled = recording || Boolean(otherTransfer && (transfer.purpose === 'save' || transfer.saveWhenDone));
      save.disabled = recording || otherTransfer || Boolean(transfer && (transfer.purpose === 'save' || transfer.saveWhenDone));
      remove.disabled = recording || Boolean(transfer);
      play.onclick = () => {
        if (!player) { this.playAt(name, 0); return; }
        player.playing = !player.playing;
        player.waiting = false;
        if (player.playing && !this.loading() && player.index + 1 >= player.stream.frames.length) this.showFrame(0);
        this.updatePlayButton();
        if (player.playing) this.schedule(); else clearTimeout(player.timer);
      };
      save.onclick = () => this.fetch(name, 'save');
      remove.onclick = () => {
        if (!confirm(`Delete the clip from ${title}?`)) return;
        if (this.cache?.name === name) this.cache = null;
        this.closeClip();
        command(this, { op: 'recording_delete', name });
        this.render();
      };
      close.onclick = () => {
        const focus = `row:${name}`;
        this.closeClip(); this.render();
        this.shadowRoot.querySelector(`[data-focus="${CSS.escape(focus)}"]`)?.focus({ preventScroll: true });
      };
      if (player) {
        const range = bar.querySelector('input[type=range]');
        range.oninput = () => {
          const index = Number(range.value);
          player.playing = false;
          player.waiting = false;
          clearTimeout(player.timer);
          this.updatePlayButton();
          if (index < player.stream.frames.length) this.showFrame(index);
          else {
            player.seek = index * player.stream.frameMicros / 1e6;
            player.shown = -1;
            this.updateTime();
          }
        };
      }
      return bar;
    }
    render() {
      const list = this.list;
      if (!list) return;
      this.thumbnailObserver.disconnect();
      this.thumbnailRows.clear();
      this.thumbnailVisible.clear();
      const focused = this.shadowRoot.activeElement?.dataset?.focus;
      // Keep the date tabs where the person scrolled them; playback renders often.
      const daysScroll = this.shadowRoot.querySelector('nav.days')?.scrollLeft;
      const center = this.center ?? this.visibleCenter();
      this.center = null;
      this.view = null;
      this.shadowRoot.innerHTML = `<style>${STYLE}
        nav.days{display:flex;gap:8px;overflow-x:auto;margin:0 0 14px;padding:2px 2px 6px;scrollbar-width:thin}
        nav.days button{flex:none;background:transparent;color:#d8e8cb;font-weight:500;white-space:nowrap;padding:10px 14px}
        nav.days button[aria-selected=true]{background:#00d4cb;border-color:#00d4cb;color:#07302c;font-weight:600}
        nav.days small{margin-left:6px;font-size:12px;opacity:.75}
        .timeline{margin:0 0 14px}.timeline-tools{display:flex;align-items:center;gap:8px;margin:0 0 8px}.timeline-tools span{flex:1;min-width:0}
        .timeline-tools button{width:44px;padding:0;font-size:20px;line-height:1}
        .scroller{overflow-x:auto;overflow-y:hidden;border:1px solid #2a352c;border-radius:8px;background:#0a110d;scrollbar-width:thin}
        .canvas{min-width:100%;padding:0 0 4px}
        .track{position:relative;height:60px;cursor:pointer;touch-action:pan-x;overflow:hidden}
        .track i{position:absolute;top:0;bottom:0;width:1px;background:#223026}
        .segment{position:absolute;top:12px;bottom:12px;min-height:0;min-width:0;padding:0;border:none;border-radius:3px;background:#3f9d93}
        .segment:hover{background:#5cc4b9}.segment.selected{background:#00d4cb;box-shadow:0 0 0 2px #e4eadd}.segment.live{background:#c4473a}
        .playhead{position:absolute;top:0;bottom:0;width:2px;margin-left:-1px;background:#ffd58a;pointer-events:none}
        .ticks{position:relative;height:20px;font-size:12px;color:#9fb293}
        .ticks span{position:absolute;transform:translateX(-50%);white-space:nowrap}.ticks span:first-child{transform:none}.ticks span:last-child{transform:translateX(-100%)}
        ul{list-style:none;margin:0;padding:0;display:grid;gap:8px}
        li{border:1px solid #2a352c;border-radius:8px;background:#121a15;overflow:hidden}li.selected{border-color:#00d4cb}li.muted{padding:12px 14px}
        button.clip{display:grid;gap:2px;width:100%;text-align:left;background:transparent;color:inherit;font-weight:400;border:none;border-radius:0;padding:10px 14px}
        button.clip:hover{background:#17221b}li.selected button.clip{background:#10302c}button.clip strong{font-weight:600;overflow-wrap:anywhere}
        button.clip.with-thumbnail{grid-template-columns:76px minmax(0,1fr);column-gap:12px;align-items:center}
        .thumbnail{grid-row:span 2;display:grid;place-items:center;width:76px;height:56px;border-radius:4px;background:#0a110d;overflow:hidden}
        .thumbnail img{width:100%;height:100%;object-fit:contain}
        .badge{display:inline-block;margin-left:8px;font-size:12px;border-radius:999px;padding:2px 8px;border:1px solid #8c2f2f;color:#ffb1a6}
        .transfer{display:grid;gap:8px;margin:0 0 16px}
        .clip-bar{display:grid;gap:10px;padding:12px 14px;border-top:1px solid #2a352c;background:#0a110d;container-type:inline-size}.clip-bar .transfer{margin:0}
        .clip-bar input[type=range]{appearance:none;width:100%;height:44px;padding:0;border:none;background:transparent}
        .clip-bar input[type=range]::-webkit-slider-runnable-track{height:8px;border-radius:4px;background:linear-gradient(to right,#378b75 var(--loaded,0%),#34463b var(--loaded,0%))}
        .clip-bar input[type=range]::-webkit-slider-thumb{appearance:none;width:18px;height:18px;margin-top:-5px;border-radius:50%;background:#00d4cb}
        .clip-bar input[type=range]::-moz-range-track{height:8px;border-radius:4px;background:linear-gradient(to right,#378b75 var(--loaded,0%),#34463b var(--loaded,0%))}
        .clip-bar input[type=range]::-moz-range-thumb{width:18px;height:18px;border:0;border-radius:50%;background:#00d4cb}
        .clip-bar input[type=range]:disabled::-webkit-slider-thumb{opacity:0}
        .clip-bar input[type=range]:disabled::-moz-range-thumb{opacity:0}
        .clip-bar>.actions{display:flex;flex-wrap:nowrap;gap:8px}
        .clip-bar.below-timeline{margin:0 0 14px;border:1px solid #00d4cb;border-radius:8px}
        .time{font-variant-numeric:tabular-nums;color:#b7c9ab}.time:empty{display:none}
        dialog{background:#17201a;color:#e4eadd;border:1px solid #8c4a3d;border-radius:10px;padding:22px;width:min(440px,calc(100vw - 32px))}dialog::backdrop{background:#000b}
        dialog h3{color:#ffb1a6;font-size:18px}dialog p{line-height:1.6;color:#d0dcc6;margin:0 0 18px}button.erase{background:#c4473a;border-color:#c4473a;color:#fff}
        @media(max-width:600px){header .actions{width:100%}}
        .manual-status:empty{display:none}
      </style><section><header><div><h2>Recordings</h2><p class="muted card"></p></div><div class="actions"><button type="button" class="record" hidden></button><button type="button" class="secondary refresh">Refresh</button><button type="button" class="danger format">Format SD card</button></div></header>
      <p class="muted manual-status" aria-live="polite"></p>
      <dialog aria-labelledby="format-title" aria-describedby="format-text"><form method="dialog"><h3 id="format-title">Format the SD card?</h3><p id="format-text">This erases everything on the card, including all recordings and any other files, and creates a new FAT volume. It cannot be undone. Recording pauses until it finishes.</p><div class="actions"><button value="cancel" class="secondary keep">Cancel</button><button value="format" class="erase">Erase and format</button></div></form></dialog>
      <div class="transfer" hidden><div class="actions"><span class="transfer-text muted"></span><button type="button" class="secondary cancel">Cancel</button></div></div>
      <nav class="days" role="tablist" aria-label="Recording dates"></nav><div class="day" role="tabpanel"></div><p role="status"></p></section>`;
      const root = this.shadowRoot;
      root.querySelector('.card').textContent = cardText(list.sd);
      root.querySelector('.refresh').onclick = () => this.request();
      root.querySelector('.format').onclick = () => this.confirmFormat();
      root.querySelector('.record').onclick = () => {
        this.manualPending = true;
        this.manualError = '';
        this.updateRecordingActions();
        command(this, { op: this.manual === 'active' ? 'recording_stop' : 'recording_start' });
      };
      this.updateRecordingActions();
      if (this.transfer) {
        root.querySelector('.transfer').hidden = false;
        root.querySelector('.cancel').onclick = () => this.cancel();
      }
      const days = this.days(), panel = root.querySelector('.day'), tabs = root.querySelector('nav.days');
      if (!days.some(day => day.key === this.day)) this.day = days[0]?.key ?? null;
      tabs.hidden = !days.length;
      for (const day of days) {
        const tab = document.createElement('button'); tab.type = 'button'; tab.setAttribute('role', 'tab');
        tab.setAttribute('aria-selected', String(day.key === this.day)); tab.dataset.focus = `day:${day.key}`;
        tab.textContent = dayLabel(day.key);
        const count = document.createElement('small'); count.textContent = String(day.names.length); count.setAttribute('aria-label', `${day.names.length} clips`);
        tab.append(count);
        tab.onclick = () => { if (this.day !== day.key) { this.closeClip(); this.day = day.key; this.zoom = 1; this.center = null; this.render(); } };
        tabs.append(tab);
      }
      if (daysScroll !== undefined) tabs.scrollLeft = daysScroll;
      const day = days.find(entry => entry.key === this.day);
      if (day) {
        panel.setAttribute('aria-label', dayLabel(day.key));
        this.requestDetails(day.names);
        if (day.key) panel.append(this.timeline(day));
        if (this.selected && this.barAt === 'timeline' && day.names.includes(this.selected)) {
          const bar = this.clipBar(this.selected); bar.classList.add('below-timeline'); panel.append(bar);
        }
      }
      const items = document.createElement('ul');
      for (const name of day?.names.slice().reverse() || []) {
        const item = document.createElement('li');
        const row = document.createElement('button'); row.type = 'button'; row.className = 'clip'; row.dataset.focus = `row:${name}`;
        if (list.thumbnails) {
          row.classList.add('with-thumbnail');
          const box = document.createElement('span'); box.className = 'thumbnail'; box.dataset.thumbnail = name;
          const image = document.createElement('img'); image.alt = ''; image.decoding = 'async';
          const url = this.thumbnails.get(name);
          image.hidden = !url;
          if (url) image.src = url;
          box.append(image); row.append(box);
          this.thumbnailRows.set(name, image);
        }
        const title = document.createElement('strong'); title.textContent = this.clipTitle(name);
        if (this.stillRecording(name)) { const badge = document.createElement('span'); badge.className = 'badge'; badge.textContent = 'Recording'; title.append(badge); }
        const details = document.createElement('span'); details.className = 'muted'; details.textContent = this.clipDetails(name);
        row.append(title, details);
        const selected = name === this.selected;
        row.setAttribute('aria-pressed', String(selected));
        row.onclick = () => {
          // A clip picked on the timeline brings its controls to its row; otherwise the row toggles.
          if (selected && this.barAt === 'timeline') { this.barAt = 'row'; this.render(); return; }
          this.barAt = 'row'; this.select(selected ? null : name);
        };
        item.append(row);
        if (selected) { item.className = 'selected'; if (this.barAt !== 'timeline') item.append(this.clipBar(name)); }
        items.append(item);
      }
      if (!day) {
        const empty = document.createElement('li'); empty.className = 'muted';
        empty.textContent = this.names === null && list.sd?.state === 'mounted' ? 'Loading recordings…' : list.sd?.state === 'mounted' ? 'No recordings yet.' : cardText(list.sd);
        items.append(empty);
      }
      panel.append(items);
      for (const image of this.thumbnailRows.values()) this.thumbnailObserver.observe(image.parentElement);
      // The selected clip's own transfer shows in its bar.
      if (this.transfer?.name === this.selected) root.querySelector('.clip-bar')?.prepend(root.querySelector('.transfer'));
      if (this.transfer) this.progress();
      this.updatePlayButton();
      this.updateSlider();
      if (this.view) this.scrollTimelineTo(center ?? (this.selected ? clipStart(this.selected)?.getTime() ?? null : null));
      this.updateTime();
      if (focused) root.querySelector(`[data-focus="${CSS.escape(focused)}"]`)?.focus({ preventScroll: true });
    }
  }

  // Draws moving cells over the live preview. Place it over the preview image
  // with the same box (position:absolute; inset:0 inside a positioned wrapper).
  class MotionOverlay extends HTMLElement {
    constructor() {
      super();
      this.attachShadow({ mode: 'open' }).innerHTML = `<style>:host{display:block;pointer-events:none}:host([hidden]){display:none}canvas{width:100%;height:100%;display:block}
        span{position:absolute;top:8px;left:8px;font:600 12px system-ui,sans-serif;letter-spacing:.5px;padding:4px 8px;border-radius:4px;background:#000a;color:#ffd58a}span[hidden]{display:none}
        span.rec,span.nosd{left:auto;right:8px;color:#ffb1a6}span.nosd{max-width:calc(100% - 96px);text-align:right}</style><canvas></canvas><span class="motion" hidden>MOTION</span><span class="rec" hidden>● REC</span><span class="nosd" role="status" hidden></span>`;
    }
    reset() { this.status = null; this.draw(); }
    handle(message) { if (message.type === 'motion_status') { this.status = message; this.draw(); } }
    draw() {
      const canvas = this.shadowRoot.querySelector('canvas');
      const s = this.status;
      this.shadowRoot.querySelector('.motion').hidden = !s?.motion;
      this.shadowRoot.querySelector('.rec').hidden = !s?.recording;
      // Motion that should be recorded, but the card cannot take it.
      const card = s?.sd?.state;
      const problem = s?.motion && s.record && !s.recording && card && card !== 'mounted'
        ? ({ absent: 'NO SD CARD', error: 'SD CARD ERROR', formatting: 'SD CARD FORMATTING', unsupported: 'NO SD CARD SLOT' })[card] || 'SD CARD UNAVAILABLE' : '';
      const nosd = this.shadowRoot.querySelector('.nosd');
      nosd.hidden = !problem;
      if (nosd.textContent !== (problem ? `NOT RECORDING · ${problem}` : '')) nosd.textContent = problem ? `NOT RECORDING · ${problem}` : '';
      const width = Math.round(canvas.clientWidth * devicePixelRatio), height = Math.round(canvas.clientHeight * devicePixelRatio);
      if (canvas.width !== width || canvas.height !== height) { canvas.width = width; canvas.height = height; }
      const context = canvas.getContext('2d');
      context.clearRect(0, 0, width, height);
      if (!s?.grid || !s.cols || !s.rows) return;
      const cellWidth = width / s.cols, cellHeight = height / s.rows;
      context.fillStyle = s.motion ? 'rgba(255,170,40,0.35)' : 'rgba(0,212,203,0.25)';
      context.strokeStyle = s.motion ? 'rgba(255,190,80,0.9)' : 'rgba(0,212,203,0.7)';
      context.lineWidth = Math.max(1, devicePixelRatio);
      for (let index = 0; index < s.cols * s.rows; index++) {
        if (!(parseInt(s.grid[index >> 2] || '0', 16) & (8 >> (index & 3)))) continue;
        const x = (index % s.cols) * cellWidth, y = Math.floor(index / s.cols) * cellHeight;
        context.fillRect(x, y, cellWidth, cellHeight);
        context.strokeRect(x + 0.5, y + 0.5, cellWidth - 1, cellHeight - 1);
      }
    }
  }

  if (!customElements.get('sensorfan-motion-settings')) customElements.define('sensorfan-motion-settings', MotionSettings);
  if (!customElements.get('sensorfan-recordings')) customElements.define('sensorfan-recordings', Recordings);
  if (!customElements.get('sensorfan-motion-overlay')) customElements.define('sensorfan-motion-overlay', MotionOverlay);
}

if (globalThis.customElements) defineElements();
