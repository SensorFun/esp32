import { Fragment, useEffect, useRef, useState } from 'react';
import { createProof, deriveCameraAccess, normalizeMac, verifyServer } from './access.mjs';
import { Signaling } from './signaling.mjs';
import { base, currentRoute } from '../../routes.mjs';
import { stunOnlyServers } from './ice.mjs';
import { Icon } from '../../components/Icon';
import '../../../../projects/common/camera_ui/settings.js';
import '../../../../projects/common/camera_ui/logs.js';
import '../../../../projects/common/camera_ui/motion.js';

const cameraCookie = 'esp32_camera_mac';
const savedCamerasKey = 'esp32_saved_cameras';
// How long a refused ("busy") connect keeps retrying: longer than the camera's
// 15-second takeover of a silent session (PEER_TAKEOVER_US in main.cpp).
const BUSY_RETRY_MS = 25000;
const BUSY_RETRY_INTERVAL_MS = 3000;
const formatMac = value => normalizeMac(value).match(/../g).join(':').toUpperCase();
function validCamera(value) {
  try { return formatMac(value); } catch { return ''; }
}
function readSavedCameras(fallback = []) {
  try {
    const values = JSON.parse(localStorage.getItem(savedCamerasKey));
    if (Array.isArray(values)) return [...new Set(values.map(validCamera).filter(Boolean))];
  } catch { /* Storage may be disabled or contain invalid data. */ }
  try {
    const value = document.cookie.split('; ').find(cookie => cookie.startsWith(cameraCookie + '='));
    const legacy = value && validCamera(decodeURIComponent(value.slice(cameraCookie.length + 1)));
    if (legacy) return [legacy];
  } catch { /* Keep the in-memory list if cookies are blocked. */ }
  return fallback;
}
// The camera from a link such as /projects/webrtc/A1B2C3D4E5F6 (shown after Wi-Fi setup).
function linkedCamera() {
  const match = currentRoute().match(/^\/projects\/webrtc\/([^/]+)\/?$/);
  try { return match ? formatMac(decodeURIComponent(match[1])) : ''; } catch { return ''; }
}
function storeSavedCameras(cameras) {
  try {
    localStorage.setItem(savedCamerasKey, JSON.stringify(cameras));
    document.cookie = `${cameraCookie}=; Path=${base}; Max-Age=0; SameSite=Lax`;
  } catch { /* Keep the in-memory list if browser storage is blocked. */ }
}

export function RemoteCamera({ onSessionState }) {
  const [cameras, setCameras] = useState(readSavedCameras);
  const [camera, setCamera] = useState(() => linkedCamera() || cameras[0] || '');
  const [savedOpen, setSavedOpen] = useState(false);
  const usernameInput = useRef(null);
  useEffect(() => {
    if (document.cookie.split('; ').some(cookie => cookie.startsWith(cameraCookie + '='))) {
      storeSavedCameras(readSavedCameras());
    }
    const syncCameras = event => {
      if (event.key === savedCamerasKey || event.key === null) setCameras(readSavedCameras());
    };
    window.addEventListener('storage', syncCameras);
    return () => window.removeEventListener('storage', syncCameras);
  }, []);
  useEffect(() => {
    if (!savedOpen) return;
    const closeOutside = event => {
      if (!usernameInput.current?.parentElement.contains(event.target)) setSavedOpen(false);
    };
    document.addEventListener('pointerdown', closeOutside);
    return () => document.removeEventListener('pointerdown', closeOutside);
  }, [savedOpen]);
  const [status, setStatus] = useState('');
  const [state, setState] = useState('idle');
  const [settings, setSettings] = useState(null);
  const [transport, setTransport] = useState('—');
  const [fps, setFps] = useState(0);
  const image = useRef(null);
  const recordingImage = useRef(null);
  const connection = useRef(null);
  // Keep a non-extractable key for reconnects.
  const savedAccess = useRef(null);
  const settingsPanel = useRef(null);
  const root = useRef(null);
  const motionPanel = useRef(null);
  const recordingPanel = useRef(null);
  const recordings = useRef(null);
  const overlay = useRef(null);
  const logs = useRef(null);
  const motionViews = () => [motionPanel.current, recordingPanel.current, recordings.current, overlay.current, logs.current].filter(Boolean);
  useEffect(() => { if (settings && settingsPanel.current) settingsPanel.current.settings = settings; }, [settings]);
  useEffect(() => {
    // Camera, motion, and recording panels all request commands with this event.
    const element = root.current;
    const send = event => command(event.detail);
    const showRecording = ({ detail: { url } }) => {
      const preview = recordingImage.current;
      if (!preview) return;
      if (url) preview.src = url;
      else preview.removeAttribute('src');
      preview.hidden = !url;
    };
    element.addEventListener('camera-command', send);
    element.addEventListener('recording-frame', showRecording);
    return () => {
      element.removeEventListener('camera-command', send);
      element.removeEventListener('recording-frame', showRecording);
    };
  }, []);
  useEffect(() => { onSessionState(state); }, [state, onSessionState]);
  const generation = useRef(0);
  function stop(message = 'Disconnected') {
    generation.current++;
    const session = connection.current;
    connection.current = null;
    if (session) {
      clearInterval(session.heartbeat); clearTimeout(session.timeout);
      if (session.url) URL.revokeObjectURL(session.url);
      const close = () => { session.socket?.close({ notifyPeer: Boolean(session.peer) }); session.channel?.close(); session.peer?.close(); };
      const channel = session.channel;
      if (session.authenticated && channel?.readyState === 'open') {
        // Tell the camera over the reliable channel and wait until it closes the
        // channel, which confirms it got the message. Closing at once would rely
        // on the browser's own closing packets, which Wi-Fi can lose, leaving
        // the camera busy for the next connection.
        try { channel.send(JSON.stringify({ op: 'disconnect' })); } catch { /* closing anyway */ }
        const started = Date.now();
        const wait = () => {
          if (channel.readyState !== 'open' || Date.now() - started >= 1500) close();
          else setTimeout(wait, 50);
        };
        wait();
      } else close();
    }
    logs.current?.recordBrowser(message);
    setState('idle'); setSettings(null); setTransport('—'); setFps(0); setStatus(message);
    for (const view of motionViews()) view.reset();
    if (image.current) image.current.removeAttribute('src');
  }
  useEffect(() => () => { generation.current++; onSessionState('idle'); const session = connection.current; if (session) { clearInterval(session.heartbeat); clearTimeout(session.timeout); session.socket?.close({ notifyPeer: Boolean(session.peer) }); session.peer?.close(); if (session.url) URL.revokeObjectURL(session.url); } }, []);
  function command(message) { const channel = connection.current?.channel; if (connection.current?.authenticated && channel?.readyState === 'open') channel.send(JSON.stringify(message)); }
  function saveCameras(next) {
    setCameras(next);
    storeSavedCameras(next);
  }
  function rememberCamera(mac) {
    saveCameras([mac, ...readSavedCameras(cameras).filter(item => item !== mac)]);
  }
  function changeCamera(mac, form) {
    form.elements.namedItem('password').value = '';
    savedAccess.current = null;
    setCamera(mac);
    setStatus('');
  }
  function selectCamera(mac, form) {
    if (mac !== validCamera(usernameInput.current.value)) changeCamera(mac, form);
    setSavedOpen(false);
    usernameInput.current.focus();
  }
  function removeCamera(mac, form) {
    const remaining = readSavedCameras(cameras).filter(item => item !== mac);
    if (mac === validCamera(usernameInput.current.value)) changeCamera('', form);
    saveCameras(remaining);
    if (!remaining.length) setSavedOpen(false);
    usernameInput.current.focus();
  }
  function submit(event) {
    event.preventDefault();
    if (state !== 'idle') return;
    setSavedOpen(false);
    const fields = event.currentTarget.elements;
    const mac = validCamera(fields.namedItem('username').value);
    if (!mac) { setStatus('Enter the camera Wi-Fi MAC address (six hexadecimal pairs).'); return; }
    const passwordField = fields.namedItem('password');
    const secret = passwordField.value;
    const access = savedAccess.current;
    if (!secret && access?.id !== normalizeMac(mac).toUpperCase()) {
      setStatus('Enter the camera password.');
      passwordField.focus();
      return;
    }
    let credential = null;
    if (secret && typeof window.PasswordCredential === 'function' && navigator.credentials?.store) {
      try { credential = new window.PasswordCredential({ id: mac, password: secret }); }
      catch { /* Autofill is still available through the form fields. */ }
    }
    passwordField.value = '';
    setCamera(mac);
    connect(mac, secret, credential);
  }
  async function connect(mac, secret = '', credential = null, attempt = 0, busyUntil = null) {
    stop();
    const current = generation.current;
    const alive = () => current === generation.current;
    setState('connecting'); setStatus('Finding private camera room…');
    let access;
    try {
      const pending = secret ? deriveCameraAccess(mac, secret) : savedAccess.current;
      secret = '';
      access = await pending;
      if (!access) throw Error('Enter the camera password.');
    } catch (error) { if (alive()) stop(error.message); return; }
    if (!alive()) return;
    savedAccess.current = access;
    let socket;
    try {
      socket = new Signaling(access.room, 'wss://signalserver.sensorfun.net/viewer');
    } catch (error) { if (alive()) stop(error.message); return; }
    const session = { socket, peer: null, channel: null, frame: null, frameId: -1, received: 0, url: null, candidates: [] };
    connection.current = session;
    session.timeout = setTimeout(() => { if (alive()) { savedAccess.current = null; stop('Camera not found. Check the MAC/password and camera internet connection.'); } }, 15000);
    async function data(event) {
      if (!alive()) return;
      if (typeof event.data === 'string') {
        try {
          const message = JSON.parse(event.data);
          if (message.type === 'auth_challenge') {
            if (session.authStarted) throw Error('Repeated authentication challenge');
            session.authStarted = true;
            const response = await createProof('', access.id, message, session.peer.localDescription.sdp, session.peer.remoteDescription.sdp, access);
            if (!alive()) return;
            session.expectedSignature = response.expected;
            session.channel.send(JSON.stringify({ op: 'authenticate', proof: response.proof }));
          } else if (message.type === 'auth_ok') {
            if (session.authenticated || !verifyServer(message.signature, session.expectedSignature)) throw Error('Camera identity verification failed');
            session.authenticated = true; session.expectedSignature = null;
            rememberCamera(mac);
            if (credential) {
              navigator.credentials.store(credential).catch(() => {});
              credential = null;
            }
            if (logs.current) logs.current.connected = true;
            startAuthenticated();
          } else if (message.type === 'auth_error') { savedAccess.current = null; throw Error(message.error || 'Camera authentication failed'); }
          else if (session.authenticated && message.type === 'settings') {
            const disabled = message.stream_images === 0;
            if (disabled && !session.imagesDisabled) {
              session.frame = null;
              image.current?.removeAttribute('src');
              if (session.url) URL.revokeObjectURL(session.url);
              session.url = null;
            }
            session.imagesDisabled = disabled;
            // The camera reports seconds since boot; show it once as a start time.
            if (!session.upSince && Number.isFinite(message.uptime_s)) {
              session.upSince = new Date(Date.now() - message.uptime_s * 1000);
              setStatus(`Up since ${session.upSince.toLocaleString(undefined, { dateStyle: 'medium', timeStyle: 'short' })} · Encrypted WebRTC`);
            }
            // Straight to the panel: React could batch a save reply with the
            // heartbeat's refresh and drop the reply's "saved" notice.
            if (settingsPanel.current) settingsPanel.current.settings = message;
            motionPanel.current?.handle(message);
            setSettings(message);
          }
          else if (session.authenticated && message.type === 'error') { setStatus(message.error); if (settingsPanel.current) settingsPanel.current.error = message.error; }
          else if (session.authenticated) {
            // The camera's grab rate, whether or not images are streamed.
            if (message.type === 'motion_status') {
              setFps(Number.isFinite(message.capture_fps) ? message.capture_fps : 0);
            }
            for (const view of motionViews()) view.handle(message);
          }
        } catch (error) { if (alive()) stop(error.message); }
        return;
      }
      if (!session.authenticated || !(event.data instanceof ArrayBuffer) || event.data.byteLength < 16) return;
      if (recordings.current?.binary(event.data)) return;
      const view = new DataView(event.data);
      if (session.imagesDisabled || view.getUint32(0, true) !== 0x4745504a) return;
      const id = view.getUint32(4, true), total = view.getUint32(8, true), offset = view.getUint32(12, true), bytes = new Uint8Array(event.data, 16);
      if (!total || total > 2 * 1024 * 1024 || offset + bytes.length > total) return;
      if (!offset) { session.frame = new Uint8Array(total); session.frameId = id; session.received = 0; }
      if (!session.frame || id !== session.frameId || offset !== session.received || total !== session.frame.length) { session.frame = null; return; }
      session.frame.set(bytes, offset); session.received += bytes.length;
      if (session.received === total) {
        const previous = session.url;
        session.url = URL.createObjectURL(new Blob([session.frame], { type: 'image/jpeg' }));
        if (image.current) image.current.src = session.url;
        if (previous) URL.revokeObjectURL(previous);
        session.frame = null;
      }
    }
    function startAuthenticated() {
      if (!alive()) return;
            clearTimeout(session.timeout); setState('connected'); setStatus('Encrypted WebRTC');
            command({ op: 'time', now: Date.now() });
            command({ op: 'get' });
            command({ op: 'motion_get' });
            command({ op: 'recordings' });
            session.heartbeat = setInterval(async () => {
              command({ op: 'ping' });
              command({ op: 'get' });
              const stats = await session.peer.getStats();
              stats.forEach(report => {
                if (report.type === 'transport' && report.selectedCandidatePairId) {
                  const pair = stats.get(report.selectedCandidatePairId), local = stats.get(pair?.localCandidateId), remote = stats.get(pair?.remoteCandidateId);
                  if (local?.candidateType === 'relay' || remote?.candidateType === 'relay') { if (alive()) stop('Unexpected relay candidate: TURN is disabled.'); }
                  else if (alive()) setTransport('Direct · DTLS');
                }
              });
            }, 5000);
    }
    session.socket.onmessage = async event => {
      if (!alive()) return;
      try {
        const message = JSON.parse(event.data);
        if (message.type === 'bye') { stop('Camera ended the session'); return; }
        // An authenticated peer uses its direct data channel for liveness.
        if (session.authenticated) return;
        if (message.type === 'signaling_lost') { stop('Camera signaling connection interrupted'); return; }
        if (message.type === 'error') throw Error(message.error);
        if (message.type === 'ready') {
          if (session.peer) return;
          clearTimeout(session.timeout);
          session.timeout = setTimeout(() => { if (alive()) stop('Direct connection timed out. TURN is disabled.'); }, 45000);
          const iceServers = stunOnlyServers(message.iceServers);
          if (!iceServers.length) throw Error('No STUN configuration; TURN is disabled.');
          const peer = new RTCPeerConnection({ iceServers, iceTransportPolicy: 'all' });
          session.peer = peer;
          const channel = peer.createDataChannel('camera', { ordered: true });
          session.channel = channel; channel.binaryType = 'arraybuffer'; channel.onmessage = data;
          channel.onopen = () => { if (alive()) setStatus('Verifying camera password…'); };
          channel.onclose = () => { if (alive()) stop('Camera disconnected'); };
          peer.onconnectionstatechange = () => {
            if (!alive() || !['failed', 'closed'].includes(peer.connectionState)) return;
            // The camera's connection setup occasionally fails at once; retry
            // once with the derived key before reporting it.
            if (!session.authenticated && attempt === 0 && savedAccess.current) { stop('Connection failed; retrying…'); connect(mac, '', credential, 1); return; }
            stop('WebRTC connection closed');
          };
          let offerSent = false;
          const localCandidates = [];
          peer.onicecandidate = ({ candidate }) => {
            if (!candidate || !alive() || session.authenticated) return;
            const signal = JSON.stringify({ type: 'candidate', candidate: candidate.candidate });
            if (!offerSent) localCandidates.push(signal);
            else {
              try { session.socket.send(signal); }
              catch (error) { if (alive()) stop(error.message); }
            }
          };
          setStatus('Establishing direct camera connection…');
          await peer.setLocalDescription(await peer.createOffer());
          if (!alive()) return;
          session.socket.send(JSON.stringify(peer.localDescription));
          offerSent = true;
          for (const candidate of localCandidates) session.socket.send(candidate);

        } else if (message.type === 'answer') {
          setStatus('Establishing encrypted camera connection…');
          await session.peer.setRemoteDescription({ type: 'answer', sdp: message.sdp });
          for (const candidate of session.candidates.splice(0)) await session.peer.addIceCandidate(candidate);
        } else if (message.type === 'candidate') {
          const candidate = { candidate: message.candidate, sdpMid: '0', sdpMLineIndex: 0 };
          if (session.peer?.remoteDescription) await session.peer.addIceCandidate(candidate);
          else session.candidates.push(candidate);
        }
      } catch (error) { if (alive()) stop(error.message); }
    };
    session.socket.onerror = error => {
      if (!alive() || session.authenticated) return;
      // The camera hands a silent session to a new viewer after 15 seconds.
      // A previous session whose disconnect Wi-Fi lost (or a reloaded tab)
      // holds it until then, so keep asking for a while before reporting it.
      if (error.code === 'busy') {
        const until = busyUntil ?? Date.now() + BUSY_RETRY_MS;
        if (Date.now() + BUSY_RETRY_INTERVAL_MS < until) {
          clearTimeout(session.timeout);
          session.socket.close();
          setStatus('Camera is still closing a previous session; retrying…');
          session.timeout = setTimeout(() => { if (alive()) connect(mac, '', credential, attempt, until); }, BUSY_RETRY_INTERVAL_MS);
          return;
        }
      }
      stop(error.message || 'Cannot reach the signaling server.');
    };
    session.socket.onclose = () => { if (alive() && !session.authenticated) stop('Signaling connection disconnected'); };
  }
  // While image streaming is off, the placeholder (and the motion cells over it)
  // takes the selected resolution's size, so it matches the stream it replaces.
  const blankSize = settings?.resolutions?.find(size => size.value === settings.resolution) || { width: 640, height: 480 };
  const blank = settings?.stream_images === 0;
  const selected = validCamera(camera);
  return <section className="remote-camera" data-state={state} ref={root}>
    {/* One compact bar: the credentials while disconnected, a slim "Connected" line afterwards. */}
    <div className="rtc-panel remote-connection" data-state={state}><h2 className="sr-only">Remote camera</h2>
      <form className="remote-bar" method="post" autoComplete="on" onSubmit={submit}>
        <Icon name="signal" />
        {state === 'connected'
          ? <span key="connected" className="remote-connected"><i aria-hidden="true" />Connected · {camera}</span>
          : <Fragment key="credentials">
            <div className="camera-username" data-saved={cameras.length > 0}
              onBlur={event => {
                if (event.relatedTarget && !event.currentTarget.contains(event.relatedTarget)) setSavedOpen(false);
              }}
              onKeyDown={event => {
                if (event.key === 'Escape' && savedOpen) {
                  event.preventDefault();
                  setSavedOpen(false);
                  usernameInput.current.focus();
                }
              }}>
              <label className="sr-only" htmlFor="camera-mac">Camera MAC address</label>
              <input ref={usernameInput} id="camera-mac" name="username" value={camera} placeholder="Camera MAC address" autoComplete="username" autoCapitalize="none" spellCheck="false" required disabled={state !== 'idle'} onChange={event => { savedAccess.current = null; setCamera(event.target.value); }} />
              {cameras.length > 0 && <>
                <button type="button" className="camera-list-toggle" aria-label="Saved cameras" aria-expanded={savedOpen} aria-controls="saved-camera-list" disabled={state !== 'idle'} onClick={() => setSavedOpen(open => !open)}>
                  <span aria-hidden="true">⌄</span>
                </button>
                <ul id="saved-camera-list" className="saved-camera-list" aria-label="Saved camera addresses" hidden={!savedOpen}>
                  {cameras.map(mac => <li key={mac}>
                    <button type="button" aria-current={mac === selected ? 'true' : undefined} onClick={event => selectCamera(mac, event.currentTarget.form)}>{mac}</button>
                    <button type="button" className="remove-camera" aria-label={`Remove ${mac}`} onClick={event => removeCamera(mac, event.currentTarget.form)}><span aria-hidden="true">×</span></button>
                  </li>)}
                </ul>
              </>}
            </div>
            <label className="sr-only" htmlFor="camera-access-password">Camera password</label>
            <input id="camera-access-password" name="password" type="password" placeholder="Camera password" autoComplete="current-password" disabled={state !== 'idle'} />
          </Fragment>}
        {/* Separate keys: reusing one element would switch the clicked Disconnect
            button to type=submit mid-click, and the form would reconnect. */}
        {state === 'idle'
          ? <button key="connect" type="submit" className="button rtc-primary" aria-label="Connect camera">Connect</button>
          : <button key="disconnect" type="button" className="button rtc-secondary" onClick={() => stop()}>Disconnect</button>}
        {state === 'idle' && selected && !cameras.includes(selected) &&
          <button type="button" className="button rtc-secondary" onClick={() => { setCamera(selected); rememberCamera(selected); }}>Save camera</button>}
      </form>
      <p role="status" className="remote-status" data-testid="remote-status">{status}</p>
    </div>
    <div className="camera-workspace">
    <div className="monitor"><div className="monitor-top"><span>CAMERA PREVIEW</span><span data-testid="remote-fps" title="Frames the camera grabs per second for live video, motion detection or recording · 1-second average">{fps.toFixed(1)} FPS</span><span>{transport}</span></div><div className="remote-preview"><div className={blank ? 'preview-frame blank' : 'preview-frame'}><img ref={image} alt="Remote camera stream" data-testid="remote-image" hidden={blank} />{blank && <canvas className="blank-frame" width={blankSize.width} height={blankSize.height} data-testid="remote-blank" aria-label="Camera image streaming is off; motion is still shown" />}<sensorfan-motion-overlay ref={overlay} /></div>{state !== 'connected' && <span>Awaiting encrypted camera stream</span>}{blank && <span role="status">Camera image streaming is off.</span>}<img ref={recordingImage} className="recorded-preview" alt="Recorded clip" hidden /></div></div>
    <div className="camera-settings"><sensorfan-camera-tabs>
      <div data-label="Camera settings">{settings ? <sensorfan-camera-settings className="remote-settings" ref={settingsPanel} /> : <p className="muted">Connect a camera to adjust its settings.</p>}</div>
      <div data-label="Motion detection" hidden><sensorfan-motion-settings ref={motionPanel} group="detection" hidden data-testid="motion-settings" /></div>
      <div data-label="SD card recording" hidden><sensorfan-motion-settings ref={recordingPanel} group="recording" hidden data-testid="recording-settings" /><sensorfan-recordings ref={recordings} hidden data-testid="recordings" /></div>
    <div data-label="Diagnostics" hidden><sensorfan-camera-logs ref={logs} /></div>
    </sensorfan-camera-tabs></div>
    </div>
  </section>;
}
