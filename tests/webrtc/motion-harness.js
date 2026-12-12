// Stands in for the camera in check-browser.py: answers the motion and
// recording commands that the shared camera_ui elements dispatch, as the
// firmware would over the data channel. No board or WebRTC connection is used.
(() => {
  const fields = [
    { name: 'enabled', label: 'Detect motion', group: 'detection', type: 'boolean', help: 'Analyse the camera continuously.' },
    { name: 'method', label: 'Method', group: 'detection', type: 'select', help: 'Detection algorithm.', options: [{ value: 'optical_flow', label: 'Optical flow' }] },
    { name: 'speed', label: 'Minimum speed', group: 'detection', type: 'number', unit: '%/s', min: 0.5, max: 50, step: 0.5, help: 'Share of the picture width per second that marks a cell as moving.' },
    { name: 'grid', label: 'Grid', group: 'detection', type: 'select', unit: 'columns', help: 'Cells across the picture.', options: [4, 8, 16, 32].map(value => ({ value, label: `${value} columns` })) },
    { name: 'smoothing', label: 'Smoothing', group: 'detection', type: 'select', help: 'Blur in proportion to the cell size.', options: [{ value: 0, label: 'Off' }, { value: 1, label: 'Light' }, { value: 2, label: 'Strong' }] },
    { name: 'trigger_seconds', label: 'Motion duration', group: 'detection', type: 'number', unit: 's', min: 0.1, max: 10.9, step: 0.1, help: 'Motion must last this long.' },
    { name: 'notify_telegram', label: 'Notify Telegram on motion', group: 'detection', type: 'boolean', disabled: true },
    { name: 'record', label: 'Record to SD card', group: 'recording', type: 'boolean', help: 'Store clips.' },
    { name: 'post_seconds', label: 'Keep recording', group: 'recording', type: 'number', unit: 's', min: 1, max: 300, step: 1, help: 'After motion stops.' },
  ];
  const defaults = { enabled: false, method: 'optical_flow', speed: 5, grid: 8, smoothing: 1, trigger_seconds: 1, notify_telegram: false, record: true, post_seconds: 5 };
  const state = { values: { ...defaults, enabled: true }, commands: [], clip: null, files: [], chunkDelay: 120 };
  const sd = { state: 'mounted', total_mb: 30436, free_mb: 29001 };
  const views = () => [...document.querySelectorAll('sensorfan-motion-settings, sensorfan-recordings, sensorfan-motion-overlay')];
  const deliver = message => setTimeout(() => views().forEach(view => view.handle(message)), 20);
  const list = () => ({ type: 'recordings', files: state.files, total: state.files.length, offset: 0, page: 25, thumbnails: true, sd });

  async function jpeg(shade, width = 320, height = 240) {
    const canvas = document.createElement('canvas'); canvas.width = width; canvas.height = height;
    const context = canvas.getContext('2d');
    context.fillStyle = `rgb(${shade},${120 + shade / 3},90)`; context.fillRect(0, 0, 320, 240);
    context.fillStyle = '#fff'; context.fillRect(40 + shade / 2, 90, 60, 60);
    return new Uint8Array(await (await new Promise(resolve => canvas.toBlob(resolve, 'image/jpeg', 0.8))).arrayBuffer());
  }
  // Same layout as the firmware's AviWriter.
  function avi(frames, micro) {
    const parts = [];
    const ascii = text => [...text].map(c => c.charCodeAt(0));
    const u32 = value => { const bytes = new Uint8Array(4); new DataView(bytes.buffer).setUint32(0, value, true); return bytes; };
    const avih = new Uint8Array(56); const view = new DataView(avih.buffer);
    view.setUint32(0, micro, true); view.setUint32(16, frames.length, true); view.setUint32(32, 320, true); view.setUint32(36, 240, true);
    const movi = frames.reduce((sum, frame) => sum + 8 + frame.length + (frame.length & 1), 4);
    parts.push(new Uint8Array([...ascii('RIFF'), 0, 0, 0, 0, ...ascii('AVI ')]));
    parts.push(new Uint8Array([...ascii('LIST'), ...u32(68), ...ascii('hdrl'), ...ascii('avih'), ...u32(56)]), avih);
    parts.push(new Uint8Array([...ascii('LIST'), ...u32(movi), ...ascii('movi')]));
    for (const frame of frames) { parts.push(new Uint8Array([...ascii('00dc'), ...u32(frame.length)]), frame); if (frame.length & 1) parts.push(new Uint8Array(1)); }
    const out = new Uint8Array(parts.reduce((sum, part) => sum + part.length, 0));
    let offset = 0; for (const part of parts) { out.set(part, offset); offset += part.length; }
    return out;
  }

  function answer(detail) {
    state.commands.push(detail);
    if (detail.op === 'motion_get') deliver({ type: 'motion', fields, values: state.values, defaults });
    else if (detail.op === 'motion_set') { state.values = { ...state.values, ...detail.settings }; deliver({ type: 'motion', fields, values: state.values, defaults, live: true }); }
    else if (detail.op === 'motion_apply') { state.values = { ...state.values, ...detail.settings }; deliver({ type: 'motion', fields, values: state.values, defaults, saved: true }); }
    else if (detail.op === 'motion_reset') { state.values = { ...defaults }; deliver({ type: 'motion', fields, values: state.values, defaults, live: true }); }
    else if (detail.op === 'recordings') deliver(list());
    // Newest first, like the firmware; details only for the names asked for.
    else if (detail.op === 'recording_index') deliver({ type: 'recording_index', names: state.files.map(file => file.name).slice(detail.offset, detail.offset + 200), total: state.files.length, offset: detail.offset, page: 200 });
    else if (detail.op === 'recording_info') deliver({ type: 'recording_info', files: state.files.filter(file => detail.names.includes(file.name)) });
    else if (detail.op === 'recording_thumbnail') deliver({
      type: 'recording_thumbnail', name: detail.name, id: detail.id, jpeg: state.thumbnail
    });
    else if (detail.op === 'sd_format') {
      deliver(list());
      const base = { type: 'motion_status', enabled: true, method: 'optical_flow', motion: false, area: 0, speed: 0, fps: 5, recording: false, clock: true };
      setTimeout(() => deliver({ ...base, sd: { state: 'formatting' } }), 100);
      setTimeout(() => { state.files = []; deliver({ ...base, sd, format_result: 'SD card formatted' }); }, 400);
    }
    else if (detail.op === 'recording_delete') { state.files = state.files.filter(file => file.name !== detail.name); deliver(list()); }
    else if (detail.op === 'recording_download') {
      const id = state.commands.length, bytes = state.clip, recordings = document.querySelector('sensorfan-recordings');
      deliver({ type: 'download', name: detail.name, id, size: bytes.length });
      // Chunks arrive spaced out, like a real link, so playback can start early.
      for (let offset = 0, step = 0; offset < bytes.length; offset += 2048, step++) {
        setTimeout(() => {
          const chunk = bytes.subarray(offset, offset + 2048), packet = new Uint8Array(16 + chunk.length);
          new Uint32Array(packet.buffer, 0, 4).set([0x454c4946, id, bytes.length, offset]);
          packet.set(chunk, 16);
          recordings.binary(packet.buffer);
        }, 60 + step * state.chunkDelay);
      }
    }
  }

  window.motionHarness = {
    state,
    async install() {
      const frames = [];
      for (let shade = 0; shade < 120; shade += 12) frames.push(await jpeg(shade));
      state.clip = avi(frames, 250000);
      state.thumbnail = btoa(String.fromCharCode(...await jpeg(24, 80, 60)));
      state.files = [
        { name: '20261115/142301.AVI', size: 18500000, frames: 300, duration: 30, width: 1280, height: 720, complete: true },
        { name: '20261115/101503.AVI', size: state.clip.length, frames: frames.length, duration: 2.5, width: 320, height: 240, complete: true },
        { name: '20261115/101500.AVI', size: state.clip.length, frames: frames.length, duration: 2.5, width: 320, height: 240, complete: true },
        { name: '20261114/203000.AVI', size: state.clip.length, frames: frames.length, duration: 2.5, width: 320, height: 240, complete: true },
      ];
      document.addEventListener('camera-command', event => answer(event.detail), true);
      for (const view of views()) view.reset?.();
      const preview = document.querySelector('[data-testid=remote-image], #preview');
      preview.src = URL.createObjectURL(new Blob([frames[3]], { type: 'image/jpeg' }));
      await new Promise(resolve => { preview.onload = resolve; });
      this.capture(640, 480);
      answer({ op: 'motion_get' });
      answer({ op: 'recordings' });
    },
    capture(width, height) {
      deliver({ type: 'settings', resolution: 1, capture_resolution: 2,
        resolutions: [{ value: 1, width: 160, height: 120 }, { value: 2, width, height }] });
    },
    status(extra = {}) {
      // 20 x 15 cells; a 4 x 3 block near the centre moves.
      // The default 8-column grid at 640 x 480 (80 x 60 analysis): 8 x 6 cells.
      const bits = Array(48).fill(0);
      for (let row = 2; row < 4; row++) for (let col = 3; col < 5; col++) bits[row * 8 + col] = 1;
      let grid = '';
      for (let i = 0; i < 48; i += 4) grid += ((bits[i] << 3) | (bits[i + 1] << 2) | (bits[i + 2] << 1) | bits[i + 3]).toString(16);
      deliver({ type: 'motion_status', enabled: true, method: 'optical_flow', motion: true, area: 4, speed: 6, fps: 5, analysis_width: 80, analysis_height: 60, grid_cols: 8, grid_rows: 6, cols: 8, rows: 6, grid, recording: true, clip: '20261115/142301.AVI', clip_seconds: 12, clip_frames: 120, sd, clock: true, ...extra });
    },
  };
})();
