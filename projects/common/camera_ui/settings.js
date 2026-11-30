// The one camera settings panel: the board's local viewer embeds this file and
// the React website imports it. The camera describes its own controls (from
// config/frame_grabber/sensors/<sensor>.yaml): "switch" controls are On/Off
// switches, "list" controls offer their labelled values, and only "range"
// controls with many values use a 10-step slider with an exact number beside it.
// What a settings message says about the camera, without its saved/reset flags.
const settingsKey = value => JSON.stringify([value.resolution, value.stream_images, value.timing_profile,
  (value.controls || []).map(control => [control.name, control.value])]);

class CameraSettings extends HTMLElement {
  constructor() { super(); this.attachShadow({ mode: 'open' }); }
  set settings(value) {
    const before = this.value;
    this.value = value;
    if (this.dirty && !value.saved && !value.reset) { this.sync(value); return; }
    this.dirty = false; this.pending = false;
    // Viewers refresh settings periodically; a refresh that reports the same
    // settings must not erase the notice of the save or reset just made.
    const unchanged = this.notice && before && !value.saved && !value.reset && settingsKey(before) === settingsKey(value);
    const message = value.reset ? 'Defaults applied. Select Save to keep them after reboot.' :
      value.saved ? 'Settings saved on camera.' : unchanged ? this.notice :
      'Changes take effect immediately. Select Save to keep them after reboot.';
    this.notice = value.saved || value.reset || unchanged ? message : null;
    this.render(message);
  }
  // Show what the camera applied during live edits: a driver may clamp a
  // value (the OV3660 limits AEC to the current frame length). The field
  // being edited keeps the user's text.
  sync(value) {
    const active = this.shadowRoot.activeElement;
    const stream = this.shadowRoot.querySelector('[name=stream_images]');
    if (stream && stream !== active) stream.checked = value.stream_images === 1;
    for (const c of value.controls || []) {
      const input = this.shadowRoot.querySelector(`[name="${c.name}"]`);
      if (!input || input === active) continue;
      if (input.type === 'checkbox') input.checked = c.value === 1;
      else if (input.value !== String(c.value)) { input.value = c.value; input.dispatchEvent(new Event('sync')); }
    }
  }
  set error(message) {
    this.shadowRoot.querySelectorAll('button').forEach(button => { button.disabled = false; });
    if (this.pending) this.shadowRoot.querySelectorAll('input,select').forEach(input => { input.disabled = input.dataset.wasDisabled === 'true'; });
    this.pending = false;
    const status = this.shadowRoot.querySelector('[role=status]');
    if (status) status.textContent = message;
  }
  render(message) {
    this.shadowRoot.innerHTML = `<style>
      :host{display:block;color:#e4eadd;font:14px system-ui,sans-serif}:host([hidden]){display:none}*{box-sizing:border-box}
      section{background:#17201a;border:1px solid #2a352c;border-radius:8px;padding:24px;min-width:0}
      h2{font-size:20px;font-weight:500;margin:0 0 20px}.fields{display:grid;grid-template-columns:repeat(auto-fit,minmax(min(100%,240px),1fr));gap:16px}
      label{display:flex;flex-direction:column;gap:7px;min-width:0}label.counter{flex-direction:row;align-items:center;justify-content:space-between;gap:12px;align-self:end}label.counter span{min-width:0;overflow-wrap:anywhere}label.counter input{width:88px;flex:none;text-align:right;font-variant-numeric:tabular-nums}input,select,button{font:inherit;min-height:44px;border-radius:6px;padding:10px;border:1px solid #415335}
      label.select-row{display:grid;grid-template-columns:auto minmax(0,1fr);align-items:center;gap:12px}
      label.slider-row .slider{display:flex;align-items:center;gap:12px;min-width:0}label.slider-row .slider input[type=number]{width:88px;flex:none;text-align:right;font-variant-numeric:tabular-nums}
      input[type=range]{flex:1;min-width:0;padding:0;border:none;background:transparent;accent-color:#00d4cb;cursor:pointer}
      label.switch-row{flex-direction:row;align-items:center;justify-content:space-between;gap:12px;min-height:44px;cursor:pointer;align-self:end}label.switch-row span{min-width:0;overflow-wrap:anywhere}
      input[type=checkbox]{appearance:none;-webkit-appearance:none;flex:none;width:52px;min-width:52px;height:30px;min-height:30px;padding:0;margin:0;border-radius:15px;background:#2a352c;position:relative;cursor:pointer;transition:background .15s}
      input[type=checkbox]::before{content:"";position:absolute;top:3px;left:3px;width:22px;height:22px;border-radius:50%;background:#d8e8cb;transition:transform .15s}
      input[type=checkbox]:checked{background:#00d4cb;border-color:#00d4cb}input[type=checkbox]:checked::before{transform:translateX(22px);background:#07302c}
      input,select{background:#0d180e;color:#d8e8cb;width:100%;min-width:0}input:disabled{opacity:.45}
      .actions{display:flex;flex-wrap:wrap;gap:12px;margin-bottom:12px}button{cursor:pointer;background:#00d4cb;color:#07302c;font-weight:600}.actions button[type=button]{background:transparent;color:#d8e8cb}button:disabled{opacity:.5;cursor:wait}
      [role=status]{margin:0 0 20px;line-height:1.6;color:#b7c9ab}input:focus-visible,select:focus-visible,button:focus-visible{outline:2px solid #00d4cb;outline-offset:3px}
      @media(max-width:600px){section{padding:18px}input,select{font-size:16px}.actions button{flex:1}}
      button.icon{width:44px;min-width:44px;height:44px;padding:0;flex:none;display:inline-flex;align-items:center;justify-content:center;font-size:20px;line-height:1}.actions button.icon{flex:none}.sr-only{position:absolute;width:1px;height:1px;padding:0;margin:-1px;overflow:hidden;clip:rect(0 0 0 0);white-space:nowrap;border:0}.actions{align-items:center}.sensor{margin-left:auto;color:#9fb293;font-size:13px;letter-spacing:.04em}
    </style><section><h2 class="sr-only">Camera settings</h2><form><div class="actions"><button type="submit" class="icon" aria-label="Save" title="Save">\u{1F4BE}</button><button type="button" class="icon" aria-label="Reset to Default" title="Reset to Default">\u21BA</button><span class="sensor"></span></div><p role="status"></p><div class="fields"></div></form></section>`;
    // The Camera settings tab already names this panel; the heading stays for screen readers.
    this.shadowRoot.querySelector('h2').textContent = `Camera settings · ${this.value.sensor}`;
    this.shadowRoot.querySelector('.sensor').textContent = this.value.sensor.toUpperCase();
    const fields = this.shadowRoot.querySelector('.fields');
    const valueOf = control => control.type === 'checkbox' ? Number(control.checked) :
      control.name === 'timing_profile' ? control.value : Number(control.value);
    // Range sliders move in 10 steps: 11 evenly spaced values from min to max.
    const positions = c => Array.from({ length: 11 }, (_, i) => Math.round(c.min + i * (c.max - c.min) / 10));
    const nearest = (stops, value) => stops.reduce((best, stop, i) => Math.abs(stop - value) < Math.abs(stops[best] - value) ? i : best, 0);
    const add = (name, title, control, slider) => {
      const label = document.createElement('label');
      const text = document.createElement('span'); text.textContent = title;
      // Number fields hold one to four digits: keep them on the label's line.
      if (control.type === 'number') label.className = 'counter';
      if (control.type === 'checkbox') label.className = 'switch-row';
      if (control.tagName === 'SELECT') label.className = 'select-row';
      control.name = name; control.setAttribute('aria-label', title);
      if (slider) {
        // The slider picks one of the stops; the number field takes any exact value.
        label.className = 'slider-row';
        const row = document.createElement('div'); row.className = 'slider';
        const stops = positions({ min: Number(control.min), max: Number(control.max) });
        const show = () => { slider.setAttribute('aria-valuetext', control.value); };
        slider.addEventListener('input', () => { control.value = stops[slider.value]; show(); control.dispatchEvent(new Event('input')); });
        const follow = () => { if (control.value !== '') slider.value = nearest(stops, Number(control.value)); show(); };
        control.addEventListener('input', follow); control.addEventListener('sync', follow);
        slider.value = nearest(stops, Number(control.value)); show();
        row.append(slider, control); label.append(text, row);
      } else label.append(text, control);
      fields.append(label);
      control.addEventListener('input', () => {
        this.dirty = true;
        if (!control.checkValidity() || control.value === '') return;
        this.shadowRoot.querySelector('[role=status]').textContent = 'Live changes. Select Save to keep them after reboot.';
        this.dispatchEvent(new CustomEvent('camera-command', {
          detail: { op: 'set', name, value: valueOf(control) },
          bubbles: true, composed: true,
        }));
      });
    };
    const select = (name, title, options, value) => {
      const control = document.createElement('select');
      for (const [id, text] of options) { const option = document.createElement('option'); option.value = id; option.textContent = text; control.append(option); }
      control.value = value; add(name, title, control);
    };
    if (this.value.stream_images !== undefined) {
      const stream = document.createElement('input');
      stream.type = 'checkbox';
      stream.checked = this.value.stream_images === 1;
      add('stream_images', 'Stream camera images', stream);
    }
    select('resolution', 'Resolution', this.value.resolutions.map(size => [size.value, `${size.width} × ${size.height}`]), this.value.resolution);
    if (this.value.timing_profiles.length) select('timing_profile', 'Light timing', this.value.timing_profiles.map(name => [name, ({high_light:'High light',mid_light:'Mid light',low_light:'Low light'})[name]]), this.value.timing_profile);
    for (const c of this.value.controls) {
      if (c.supported === false) continue;
      const title = c.name.replaceAll('_', ' ');
      if (c.kind === 'switch') {
        const input = document.createElement('input'); input.type = 'checkbox'; input.setAttribute('role', 'switch'); input.checked = c.value === 1;
        add(c.name, title, input);
      } else if (c.kind === 'list') {
        select(c.name, title, c.options, c.value);
      } else {
        const input = document.createElement('input'); input.type = 'number'; input.min = c.min; input.max = c.max; input.step = 1; input.value = c.value; input.required = true;
        const slider = document.createElement('input'); slider.type = 'range'; slider.min = 0; slider.max = 10; slider.step = 1;
        slider.setAttribute('aria-label', title);
        add(c.name, title, input, slider);
      }
    }
    this.shadowRoot.querySelector('[role=status]').textContent = message;
    const send = detail => {
      if (this.pending) return;
      this.pending = true; this.dirty = true;
      this.shadowRoot.querySelectorAll('button').forEach(button => { button.disabled = true; });
      this.shadowRoot.querySelectorAll('input,select').forEach(input => { input.dataset.wasDisabled = String(input.disabled); input.disabled = true; });
      this.shadowRoot.querySelector('[role=status]').textContent = detail.op === 'reset_defaults' ? 'Applying defaults…' : 'Saving on camera…';
      this.dispatchEvent(new CustomEvent('camera-command', { detail, bubbles: true, composed: true }));
    };
    this.shadowRoot.querySelector('form').onsubmit = event => {
      event.preventDefault();
      const settings = {};
      for (const input of this.shadowRoot.querySelectorAll('input[name]:not(:disabled),select')) settings[input.name] = valueOf(input);
      send({ op: 'apply', settings });
    };
    this.shadowRoot.querySelector('button[type=button]').onclick = () => send({ op: 'reset_defaults' });
  }
}
customElements.define('sensorfan-camera-settings', CameraSettings);

// Shared tab navigation for the site and the board's local camera viewer.
let cameraTabsId = 0;
class CameraTabs extends HTMLElement {
  constructor() { super(); this.attachShadow({ mode: 'open' }); }
  connectedCallback() {
    queueMicrotask(() => {
      if (!this.isConnected) return;
      const panels = [...this.children], prefix = `camera-tabs-${++cameraTabsId}`;
      this.shadowRoot.innerHTML = `<style>
        :host{display:block;min-width:0;color:inherit;font:14px system-ui,sans-serif}
        nav{display:flex;flex-wrap:wrap;gap:6px;margin-bottom:16px;border-bottom:1px solid #415335;padding-bottom:10px}
        button{flex:1 1 150px;min-width:0;min-height:48px;padding:12px 14px;border:1px solid #415335;border-radius:7px;background:#172418;color:#bdcbb3;font:inherit;font-size:16px;cursor:pointer}
        button[aria-selected=true]{background:#c5ed9f;color:#203316;border-color:#c5ed9f}
        button:focus-visible{outline:3px solid #91cbea;outline-offset:2px}
        :host([data-layout=horizontal]) nav{display:grid;grid-auto-flow:column;grid-auto-columns:minmax(0,1fr)}
        :host([data-layout=horizontal]) button{padding:8px 4px;text-wrap:balance}
        ::slotted([hidden]){display:none!important}
      </style><nav role="tablist" aria-label="Camera controls"></nav><slot></slot>`;
      const nav = this.shadowRoot.querySelector('nav');
      if (this.dataset.label) nav.setAttribute('aria-label', this.dataset.label);
      const select = index => {
        panels.forEach((panel, i) => {
          panel.hidden = i !== index;
          nav.children[i].setAttribute('aria-selected', String(i === index));
          nav.children[i].tabIndex = i === index ? 0 : -1;
        });
        // Panels' contents listen for this to close what a hidden tab left open.
        this.dispatchEvent(new CustomEvent('camera-tab-change', { detail: { index } }));
      };
      panels.forEach((panel, index) => {
        const button = document.createElement('button');
        button.type = 'button'; button.textContent = panel.dataset.label;
        button.id = `${prefix}-tab-${index}`; button.setAttribute('role', 'tab');
        panel.id = `${prefix}-panel-${index}`; panel.setAttribute('role', 'tabpanel');
        panel.setAttribute('aria-label', button.textContent); button.setAttribute('aria-controls', panel.id);
        button.onclick = () => select(index);
        button.onkeydown = event => {
          let next;
          if (event.key === 'ArrowRight') next = (index + 1) % panels.length;
          else if (event.key === 'ArrowLeft') next = (index + panels.length - 1) % panels.length;
          else if (event.key === 'Home') next = 0;
          else if (event.key === 'End') next = panels.length - 1;
          else return;
          event.preventDefault(); select(next); nav.children[next].focus();
        };
        nav.append(button);
      });
      select(0);
    });
  }
}
customElements.define('sensorfan-camera-tabs', CameraTabs);
