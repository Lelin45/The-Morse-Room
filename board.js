import { MorsePlayer, getTiming } from './audio.js';
import { TimedMorseInput } from './timed-morse.js';
import { bindPressControls } from './press-controls.js';
import { decodeRadioMorse, encodeRadioText, normalizeRadioMorse } from './radio-codec.js';
import { playCode } from './radio.js';
import { boardRequest, callBoard, subscribeBoard } from './board-client.js';
import {
  BOARD_MAX_LORA_BYTES, BOARD_PRESETS, BOARD_WIDTHS, applyPoll, checkBoardMorse, createBoardLog, describeBoard, describeMessage,
  formatAgo, formatDistance, isMorseCode, locationText, playableText, showMorse, utf8Length, wayTo,
} from './board-codec.js';

const PREFERENCES_KEY = 'morse-room-board';
const DEFAULT_PASSWORD = 'lorachat';
const escape = (value) => String(value ?? '').replace(/[&<>"']/g, (character) => ({ '&': '&amp;', '<': '&lt;', '>': '&gt;', '"': '&quot;', "'": '&#39;' }[character]));
const icon = (name) => `<svg aria-hidden="true"><use href="#i-${name}"/></svg>`;
const backspaceIcon = '<svg viewBox="0 0 24 24" aria-hidden="true"><path d="M9 5h11v14H9L3 12z"/><path d="m12 9 6 6m0-6-6 6"/></svg>';
const isNative = () => document.documentElement.dataset.nativeApp === 'true';
const readPreferences = () => {
  const defaults = { password: DEFAULT_PASSWORD, name: '', autoplay: true };
  try { return { ...defaults, ...JSON.parse(localStorage.getItem(PREFERENCES_KEY)) }; } catch { return defaults; }
};
/** Every letter in its own element, so that a line never ends in the middle of one. */
const morseLetters = (code) => code.split(' ').map((letter) => `<span>${escape(letter)}</span>`).join(' ');
const clock = (time) => new Date(time).toLocaleTimeString([], { hour: '2-digit', minute: '2-digit' });
const megahertz = (hertz) => (hertz / 1e6).toFixed(3);

/** The LoRa board screen: real Morse beeps or LoRa text, through the board's own Wi-Fi. */
export function createBoardRoom({ panel, getSound, onAudioStart = () => {} }) {
  const state = {
    active: false, supported: null, linked: false, linking: false, reachable: true, background: false,
    poll: null, polledAt: 0, wantMode: null, sending: false, locating: false, me: null,
    composeMode: 'text', draft: '', message: '', error: false, tunes: null, changes: null, playing: null,
  };
  const preferences = readPreferences();
  const player = new MorsePlayer();
  let log = createBoardLog();
  let audioEpoch = 0;
  let linkEpoch = 0;
  let pollTimer = null;
  let polling = false;
  let failures = 0;
  let noticeTimer = null;

  const $ = (selector) => panel.querySelector(selector);
  const morseMode = () => (state.wantMode ?? state.poll?.mode) === 'morse';
  const savePreferences = () => { try { localStorage.setItem(PREFERENCES_KEY, JSON.stringify(preferences)); } catch { /* Used for this visit only. */ } };

  const morseInput = new TimedMorseInput({
    getLetterGap: () => Math.max(500, Math.min(1500, getTiming(getSound()).characterGap * 1000)),
    maxLength: 400,
    onChange(value) {
      state.draft = value;
      const input = $('#board-draft');
      if (input && state.composeMode === 'morse') input.value = value;
      updateDraft();
    },
    onBoundary() { updateDraft(); },
  });
  const pressControls = bindPressControls(panel, {
    selector: '[data-board-key]',
    onPress(control) { insertMorse(control.dataset.boardKey); },
    repeats: (control) => control.dataset.boardKey === 'backspace',
  });

  function notice(message = '', error = false) {
    state.message = message; state.error = error;
    const node = $('#board-notice');
    if (node) { node.textContent = message; node.hidden = !message; node.classList.toggle('is-error', error); }
    clearTimeout(noticeTimer);
    if (message && !error) noticeTimer = setTimeout(() => { if (state.message === message) notice(); }, 6000);
  }

  function stopAudio() { audioEpoch += 1; player.stop(); state.playing = null; panel.querySelectorAll('.is-playing').forEach((node) => node.classList.remove('is-playing')); }

  async function play(text, seq) {
    const value = playableText(text);
    if (!value) return;
    stopAudio(); onAudioStart();
    const current = audioEpoch;
    state.playing = seq;
    $(`[data-board-play="${seq}"]`)?.classList.add('is-playing');
    try { await playCode(player, encodeRadioText(value), getSound(), () => state.active && current === audioEpoch); }
    finally { if (current === audioEpoch) stopAudio(); }
  }

  /* ---------------------------------------------------------------- screens */

  function render() {
    panel.classList.add('radio-panel');
    panel.innerHTML = `<div class="radio-workspace board-workspace">
      <header class="radio-station-bar"><div class="radio-station-identity"><span class="radio-radio-icon" aria-hidden="true">${icon('radio')}</span><div><strong id="board-name">LoRa board</strong><small id="board-frequency">Not connected</small></div></div><button type="button" class="button quiet" data-board-action="settings" hidden>Board settings ${icon('arrow')}</button></header>
      ${state.linked ? connectedView() : linkView()}
      <p id="board-notice" class="radio-status" role="status" hidden></p>
    </div>${state.linked ? `<dialog class="radio-dialog" aria-labelledby="board-settings-title"><form method="dialog" class="radio-dialog-heading"><h2 id="board-settings-title">Board settings</h2><button type="submit" class="button quiet" aria-label="Close board settings">${icon('close')}</button></form><div class="radio-dialog-body">${settingsView()}</div></dialog>` : ''}`;
    if (state.linked) { $('#board-draft').value = state.draft; updateMode(); updateMessages(true); }
    update();
    notice(state.message, state.error);
  }

  function linkView() {
    if (!isNative()) return `<section class="radio-receiver board-link"><h2>Use your LoRa board</h2><p>The board connects to your phone through the Morse Room app for Android.</p><p>Without the app, join the board’s Wi-Fi and open <strong>http://192.168.4.1</strong> in a browser.</p></section>`;
    if (state.supported === false) return '<section class="radio-receiver board-link"><h2>Update the app first</h2><p>This version of the app cannot connect to a LoRa board yet. Install the newest version, then come back here.</p></section>';
    return `<section class="radio-receiver board-link"><h2>Connect your board</h2>
      <p>Turn the board on and keep it near your phone. Android then shows a small window: choose <strong>LoRaChat-…</strong> there.</p>
      <p>Only this app uses the board’s Wi-Fi. Your phone keeps its own internet.</p>
      <button type="button" class="button primary" data-board-action="connect" ${state.linking ? 'disabled' : ''}>${icon('link')}<span>${state.linking ? 'Looking for the board' : 'Connect'}</span></button>
      <details class="board-password"><summary>Board Wi-Fi password</summary><label for="board-password">Password</label><input id="board-password" type="text" autocomplete="off" autocapitalize="none" spellcheck="false" maxlength="63" value="${escape(preferences.password)}"><small>It is on the Wi-Fi page of the board’s screen. Press the PRG button to get there.</small></details></section>`;
  }

  function connectedView() {
    return `<section class="radio-receiver" aria-label="Messages">
      <div class="segmented board-mode" role="group" aria-label="How the board sends"><button type="button" data-board-mode="morse">Morse beeps</button><button type="button" data-board-mode="lora">LoRa text</button></div>
      <div class="board-now"><div><strong id="board-status" class="board-status" role="status"></strong><p id="board-live" class="board-live" hidden></p><small id="board-level"></small></div><button type="button" class="button stop" data-board-action="stop" hidden>${icon('stop')}Stop</button></div>
      <article id="board-location" class="board-location" hidden></article>
      <div id="board-messages" class="radio-copy board-messages" role="log" aria-live="polite" aria-label="Messages" tabindex="0"></div></section>
      <section class="radio-transmitter" aria-labelledby="board-send-title"><div class="radio-section-heading"><h2 id="board-send-title">Send</h2><div class="segmented radio-composer-mode" role="group" aria-label="How you write"><button type="button" data-board-compose="text">Type</button><button type="button" data-board-compose="morse">Tap Morse</button></div></div>
      <div class="board-quick" role="group" aria-label="Fill in a message"><button type="button" class="button" data-board-fill="HELP">HELP</button><button type="button" class="button" data-board-fill="I AM OK">I am OK</button><button type="button" class="button" data-board-action="location">My location</button></div>
      <div class="radio-compose-row"><textarea id="board-draft" rows="2" spellcheck="false" autocomplete="off" aria-label="Message"></textarea><button type="button" class="button primary radio-transmit-button" data-board-action="send" aria-label="Send" disabled>${icon('send')}<span>Send</span></button></div>
      <div id="board-preview" class="radio-draft-preview" aria-live="polite"></div>
      <div id="board-morse-controls" class="radio-morse-controls" hidden><p>Pause between letters. Space between words.</p><div class="radio-paddles"><button class="radio-paddle" type="button" data-board-key="." aria-label="Dit"><strong>.</strong><span>Dit</span></button><button class="radio-paddle" type="button" data-board-key="-" aria-label="Dah"><strong>−</strong><span>Dah</span></button><button type="button" class="radio-word-space" data-board-key="word">Space</button><button type="button" class="radio-backspace" data-board-key="backspace" aria-label="Backspace">${backspaceIcon}</button></div></div></section>`;
  }

  function settingsView() {
    const radios = (name, items) => items.map(([value, title, note = '']) => `<label><input type="radio" name="${name}" value="${value}"><span><b>${title}</b><small>${note}</small></span></label>`).join('');
    return `<section class="board-setting" data-board-for="morse"><h3>Channel</h3><p>Both boards need the same channel.</p><div class="board-choices" data-board-choices="channel"></div><button type="button" class="button" data-board-command="scan">Check noise on all channels</button></section>
      <section class="board-setting" data-board-for="morse"><h3>Listening width</h3><p>Narrow lets in less noise, so beeps are heard from further away. Match the two boards first.</p><div class="board-choices" data-board-choices="width">${radios('board-width', BOARD_WIDTHS.map((width, index) => [index, `${width} kHz`, ['Least noise', 'Normal', 'Easiest'][index]]))}</div></section>
      <section class="board-setting" data-board-for="morse"><h3>Match the two boards</h3><p>Every board is a little off its frequency. Send a long beep from one board and press Find on the other one. Then do the same the other way round.</p><div class="board-buttons"><button type="button" class="button" data-board-command="tone">Send a long beep</button><button type="button" class="button" data-board-command="tune">Find the long beep</button></div><p id="board-tuning" class="board-result"></p><button type="button" class="button quiet" data-board-command="untune">Remove the correction</button></section>
      <section class="board-setting" data-board-for="lora"><h3>Range</h3><p>Boards only hear each other on the same setting.</p><div class="board-choices" data-board-choices="preset">${radios('board-preset', BOARD_PRESETS.map((preset, index) => [index, preset.name, preset.note]))}</div><label class="board-check"><input id="board-sync" type="checkbox" checked><span>Also change the boards nearby</span></label><p id="board-change" class="board-result"></p></section>
      <section class="board-setting"><h3>On this phone</h3><label class="board-check"><input id="board-autoplay" type="checkbox" ${preferences.autoplay ? 'checked' : ''}><span>Play received Morse aloud</span></label><label for="board-person" data-board-for="lora">Your name in LoRa messages</label><input id="board-person" data-board-for="lora" type="text" maxlength="16" autocomplete="nickname" value="${escape(preferences.name)}"></section>
      <p id="board-settings-notice" class="radio-status" role="status" hidden></p>
      <button type="button" class="button radio-save-setup" data-board-action="disconnect">Disconnect from the board</button>`;
  }

  /* ---------------------------------------------------------------- bringing the page up to date */

  function update() {
    if (!state.active) return;
    const poll = state.poll;
    $('#board-name').textContent = state.linked && poll ? poll.ssid : 'LoRa board';
    $('#board-frequency').textContent = !state.linked ? 'Not connected' : !poll ? 'Connected' : `${morseMode() ? `Channel ${poll.mo.ch + 1} · ` : ''}${megahertz(morseMode() ? poll.mo.freq : poll.radio.freq)} MHz`;
    if (!state.linked) return;
    $('[data-board-action="settings"]').hidden = !poll;
    panel.querySelectorAll('[data-board-mode]').forEach((button) => {
      const selected = button.dataset.boardMode === (morseMode() ? 'morse' : 'lora');
      button.classList.toggle('active', Boolean(poll) && selected);
      button.setAttribute('aria-pressed', String(Boolean(poll) && selected));
      button.disabled = !poll || state.wantMode !== null || poll.switching;
    });
    const now = state.reachable ? describeBoard(poll) : { text: 'No answer from the board. Trying again', tone: 'bad' };
    const status = $('#board-status');
    if (status.textContent !== now.text) status.textContent = now.text;
    status.dataset.tone = now.tone;
    const morse = poll?.mode === 'morse' ? poll.mo : null;
    const live = $('#board-live');
    live.hidden = !morse || !/hearing|checking/.test(morse.st) || !morse.live;
    live.textContent = morse?.live ?? '';
    $('#board-level').textContent = morse && /listening|hearing|checking|steady/.test(morse.st) ? `Noise ${Math.round(morse.noise)} dBm · now ${Math.round(morse.peak)} dBm` : '';
    $('[data-board-action="stop"]').hidden = !morse || !(/sending|tone|tuning/.test(morse.st) || morse.q);
    updateLocation(); updateDraft(); updateSettings();
  }

  function updateLocation() {
    const card = $('#board-location');
    const place = state.poll?.loc;
    card.hidden = !place;
    if (!place) { card.innerHTML = ''; card.dataset.place = ''; return; }
    const key = `${place.name} ${place.lat} ${place.lon} ${state.locating} ${state.me?.time ?? ''}`;
    if (card.dataset.place !== key) {
      card.dataset.place = key;
      const there = { latitude: Number(place.lat), longitude: Number(place.lon) };
      const way = state.me ? wayTo(state.me, there) : null;
      const map = `https://www.google.com/maps/search/?api=1&query=${encodeURIComponent(`${place.lat},${place.lon}`)}`;
      card.innerHTML = `<small></small><strong>${escape(place.lat)}, ${escape(place.lon)}</strong>${way ? `<p>${way.metres < 20 ? 'Right next to you' : `${formatDistance(way.metres)} ${way.direction} of you`}</p>` : ''}<div class="board-buttons"><button type="button" class="button quiet" data-board-action="copy-location">${icon('copy')}Copy</button><a class="button quiet" href="${map}" target="_blank" rel="noopener">Map</a><button type="button" class="button quiet" data-board-action="distance" ${state.locating ? 'disabled' : ''}>${state.locating ? 'Finding you' : way ? 'Update distance' : 'How far?'}</button></div>`;
    }
    card.querySelector('small').textContent = `${place.name === 'Morse' ? 'Location received by Morse' : `${place.name}’s location`} · ${formatAgo(place.ago + Date.now() - state.polledAt)}`;
  }

  function updateMessages(force = false) {
    if (!state.active || !state.linked) return;
    const box = $('#board-messages');
    const nearEnd = force || box.scrollHeight - box.scrollTop - box.clientHeight < 80;
    const list = [...log.messages.values()].sort((a, b) => a.seq - b.seq);
    box.innerHTML = list.length ? list.map((message) => `<div class="board-message${message.out ? ' is-out' : ''}">
      <p>${escape(message.text)}</p>${message.kind ? `<code>${morseLetters(showMorse(message.text, !message.out))}</code>` : ''}
      <footer><span>${escape([clock(message.time), message.kind || message.out ? '' : message.name, describeMessage(message)].filter(Boolean).join(' · '))}</span>${message.kind ? `<button type="button" class="button quiet${state.playing === message.seq ? ' is-playing' : ''}" data-board-play="${message.seq}" aria-label="Listen to ${escape(message.text)}">${icon('volume')}</button>` : ''}</footer></div>`).join('')
      : `<p class="radio-copy-placeholder">${log.loaded ? 'No messages yet.' : 'Reading messages.'}</p>`;
    if (nearEnd) box.scrollTop = box.scrollHeight;
  }

  function updateMode() {
    const input = $('#board-draft');
    const tapping = state.composeMode === 'morse';
    input.readOnly = tapping;
    input.inputMode = tapping ? 'none' : 'text';
    input.classList.toggle('is-morse', tapping);
    input.maxLength = tapping ? 400 : 300;
    input.placeholder = tapping ? 'Tap dit and dah below' : 'Type a message';
    input.value = state.draft;
    $('#board-morse-controls').hidden = !tapping;
    panel.querySelectorAll('[data-board-compose]').forEach((button) => {
      const selected = button.dataset.boardCompose === state.composeMode;
      button.classList.toggle('active', selected);
      button.setAttribute('aria-pressed', String(selected));
    });
    updateDraft();
  }

  /** What Send would do with the draft: {text, preview, error}. text is empty while it cannot be sent. */
  function outgoing() {
    const typedCode = state.composeMode === 'text' && isMorseCode(state.draft);
    let text = state.draft.trim().replace(/\s+/gu, ' ');
    if (!text) return { text: '', preview: '', error: false };
    try {
      if (state.composeMode === 'morse') text = decodeRadioMorse(state.draft, { composer: true });
      else if (typedCode && morseMode()) text = decodeRadioMorse(normalizeRadioMorse(state.draft.replace(/[·•]/gu, '.').replace(/…/gu, '...').replace(/—/gu, '-').replaceAll('|', '/')));
    } catch (error) { return { text: '', preview: error.message, error: true }; }
    if ((state.composeMode === 'morse' || (typedCode && morseMode())) && text.includes('?') && !morseInput.letterPending) {
      return { text: '', preview: `${text}\nA ? is not a letter in Morse. Correct it before sending.`, error: true };
    }
    if (morseMode()) {
      const check = checkBoardMorse(text);
      if (!check.ok) return { text: '', preview: check.error, error: !/at least 2/.test(check.error) };
      return { text: check.text, preview: `${state.composeMode === 'morse' || typedCode ? check.text : showMorse(check.text)}  ·  ${check.seconds} s, sent twice`, error: false };
    }
    const size = utf8Length(text);
    if (size > BOARD_MAX_LORA_BYTES) return { text: '', preview: `Too long: ${size} of ${BOARD_MAX_LORA_BYTES} bytes.`, error: true };
    return { text, preview: state.composeMode === 'morse' ? text : '', error: false };
  }

  function updateDraft() {
    if (!state.active || !state.linked) return;
    const { text, preview, error } = outgoing();
    const node = $('#board-preview');
    if (node.textContent !== preview) node.textContent = preview;
    node.classList.toggle('is-error', error);
    $('[data-board-action="send"]').disabled = !text || state.sending || !state.poll?.radio.ok || state.poll.switching || state.wantMode !== null || !state.reachable;
    $('[data-board-action="location"]').disabled = state.locating;
    $('[data-board-action="location"]').textContent = state.locating ? 'Finding you' : 'My location';
  }

  function updateSettings() {
    const poll = state.poll;
    if (!poll || !$('.radio-dialog')?.open) return;
    const morse = poll.mode === 'morse';
    panel.querySelectorAll('[data-board-for]').forEach((node) => { node.hidden = node.dataset.boardFor !== (morse ? 'morse' : 'lora'); });
    const check = (name, value, disabled) => panel.querySelectorAll(`input[name="${name}"]`).forEach((input) => { input.checked = input.value === String(value); input.disabled = disabled; });
    if (morse) {
      const mo = poll.mo;
      const busy = /sending|tone|tuning|scanning/.test(mo.st);
      const channels = $('[data-board-choices="channel"]');
      if (channels.childElementCount !== mo.chans.length) channels.innerHTML = mo.chans.map((_, index) => `<label><input type="radio" name="board-channel" value="${index}"><span><b>${index + 1}</b><small></small></span></label>`).join('');
      channels.querySelectorAll('small').forEach((node, index) => { const channel = mo.chans[index]; node.textContent = channel.avg === undefined ? megahertz(channel.freq).slice(0, 5) : `${Math.round(channel.avg)} dBm`; });
      check('board-channel', mo.ch, busy); check('board-width', mo.width, busy);
      const button = (command, idle, running, own) => { const node = $(`[data-board-command="${command}"]`); node.textContent = own ? `${running} (${Math.ceil(mo.left / 1000)} s)` : idle; node.disabled = busy && !(own && command !== 'scan'); };
      button('scan', 'Check noise on all channels', 'Checking', mo.st === 'scanning');
      button('tone', 'Send a long beep', 'Stop the beep', mo.st === 'tone');
      button('tune', 'Find the long beep', 'Stop looking', mo.st === 'tuning');
      const correction = `${mo.off > 0 ? '+' : '−'}${(Math.abs(mo.off) / 1000).toFixed(2)} kHz`;
      const untune = $('[data-board-command="untune"]');
      untune.hidden = !mo.off; untune.disabled = busy;
      if (state.tunes === null) state.tunes = mo.tunes;
      const tuning = $('#board-tuning');
      if (mo.tunes !== state.tunes) {
        state.tunes = mo.tunes;
        tuning.textContent = mo.tuneok ? `Found it${mo.off ? `, ${correction} away` : ', exactly in the middle'}. Saved. Now try 4.8 kHz.` : 'No long beep found. Is the other board sending it on the same channel?';
        tuning.classList.toggle('is-error', !mo.tuneok);
      } else if (!tuning.textContent && mo.off) tuning.textContent = `Correction now: ${correction}`;
    } else {
      const current = BOARD_PRESETS.findIndex((preset) => preset.sf === poll.radio.sf && preset.bw === poll.radio.bw);
      const busy = poll.cfg.phase !== 'idle';
      const chosen = busy ? BOARD_PRESETS.findIndex((preset) => preset.sf === poll.cfg.sf && preset.bw === poll.cfg.bw) : current;
      check('board-preset', chosen, busy || !poll.radio.ok);
      if (state.changes === null) state.changes = poll.cfg.count;
      const result = $('#board-change');
      if (busy) { result.textContent = 'Changing the boards. This takes a few seconds.'; result.classList.remove('is-error'); }
      else if (poll.cfg.count !== state.changes) {
        state.changes = poll.cfg.count;
        const [text, bad] = { local: ['Changed on this board only.', false], synced: ['Changed on this board and the boards nearby.', false],
          notconfirmed: ['Nothing changed: not every board nearby answered. Try again.', true], reverted: ['It did not work with the other board, so everything is back as it was.', true],
          radioerror: ['The radio did not accept this setting.', true] }[poll.cfg.res] ?? ['', false];
        result.textContent = text; result.classList.toggle('is-error', bad);
      } else if (current < 0 && !result.textContent) result.textContent = `Now: SF${poll.radio.sf}, ${poll.radio.bw / 1000} kHz, set on the board’s own page.`;
    }
  }

  function settingsNotice(message = '') { const node = $('#board-settings-notice'); if (node) { node.textContent = message; node.hidden = !message; } }

  /* ---------------------------------------------------------------- talking to the board */

  function schedulePoll(delay) {
    clearTimeout(pollTimer);
    pollTimer = state.active && state.linked && !state.background ? setTimeout(poll, delay) : null;
  }

  async function poll() {
    if (polling || !state.linked) return;
    polling = true;
    const epoch = linkEpoch;
    let delay = 1500;
    try {
      const answer = await boardRequest('GET', `/api/poll?since=${log.rev}`);
      if (epoch !== linkEpoch) return;
      failures = 0;
      state.reachable = true;
      const result = applyPoll(log, answer);
      if (result.restart) { Object.assign(state, { tunes: null, changes: null, wantMode: null }); delay = 0; }
      else {
        state.poll = answer; state.polledAt = Date.now();
        if (state.wantMode !== null && !answer.switching && answer.mode === state.wantMode) state.wantMode = null;
        if (answer.mode === 'morse' || answer.switching || answer.cfg.phase !== 'idle') delay = 500;
      }
      update();
      if (result.changed) updateMessages();
      const heard = result.heard.at(-1);
      if (heard && preferences.autoplay && !state.sending) void play(heard.text, heard.seq).catch(() => {});
    } catch {
      if (epoch !== linkEpoch) return;
      failures += 1;
      if (failures >= 3 && state.reachable) { state.reachable = false; update(); }
    } finally {
      polling = false;
      if (epoch === linkEpoch) schedulePoll(delay);
    }
  }

  function linked() {
    linkEpoch += 1;
    log = createBoardLog();
    failures = 0;
    Object.assign(state, { linked: true, linking: false, reachable: true, poll: null, wantMode: null, tunes: null, changes: null, message: '', error: false });
    if (state.active) { render(); schedulePoll(0); }
  }

  function unlinked(message = '', error = false) {
    linkEpoch += 1;
    clearTimeout(pollTimer);
    $('.radio-dialog')?.close();
    morseInput.flush();
    Object.assign(state, { linked: false, linking: false, poll: null, wantMode: null, sending: false, message, error });
    if (state.active) render();
  }

  async function connect() {
    if (state.linking || state.linked) return;
    const password = ($('#board-password')?.value ?? preferences.password).trim();
    if (password && password.length < 8) { notice('The Wi-Fi password has at least 8 characters.', true); return; }
    preferences.password = password; savePreferences();
    Object.assign(state, { linking: true, message: '', error: false });
    render();
    const epoch = linkEpoch;
    try {
      await callBoard('connect', { password });
      if (epoch === linkEpoch && !state.linked) linked();
    } catch (error) { if (epoch === linkEpoch) unlinked(error.message, true); }
  }

  async function disconnect() {
    await callBoard('disconnect').catch(() => {});
    if (state.linked) unlinked();
  }

  async function changeMode(mode) {
    if (!state.poll || state.wantMode !== null || state.poll.mode === mode) return;
    state.wantMode = mode; notice(); update(); updateDraft();
    try {
      await boardRequest('POST', '/api/mode', { morse: mode === 'morse' ? 1 : 0 });
      notice(`Switch the other board to ${mode === 'morse' ? 'Morse' : 'LoRa'} too.`);
      setTimeout(() => { if (state.wantMode === mode) { state.wantMode = null; update(); } }, 6000);
    } catch (error) { state.wantMode = null; notice(error.message, true); update(); }
    schedulePoll(0);
  }

  async function send() {
    morseInput.flush();
    const { text } = outgoing();
    if (!text || state.sending) return;
    const before = state.draft;
    stopAudio(); state.sending = true; notice(); updateDraft();
    try {
      await boardRequest('POST', '/api/send', { text, name: preferences.name.trim() });
      if (state.draft === before) setDraft('');
    } catch (error) {
      notice(/did not answer/.test(error.message) ? 'No answer from the board. Look at the list above before you send it again.' : error.message, true);
    } finally { state.sending = false; updateDraft(); schedulePoll(0); }
  }

  function setDraft(value) {
    if (state.composeMode === 'morse') morseInput.replace(value);
    state.draft = value;
    const input = $('#board-draft');
    if (input) input.value = value;
    updateDraft();
  }

  function setCompose(mode) {
    if (mode === state.composeMode) return;
    morseInput.flush(); stopAudio();
    let draft = state.draft;
    try { draft = mode === 'morse' ? encodeRadioText(draft).split(' / ').map((word) => word.split(' ').join('/')).join('//') : decodeRadioMorse(draft, { composer: true }); }
    catch (error) { notice(error.message, true); return; }
    state.composeMode = mode; state.draft = draft;
    if (mode === 'morse') morseInput.replace(draft); else morseInput.stop();
    updateMode();
  }

  function insertMorse(symbol) {
    if (!state.active || state.composeMode !== 'morse') return;
    try {
      if (symbol === 'word') morseInput.word();
      else if (symbol === 'backspace') morseInput.backspace();
      else {
        morseInput.append(symbol);
        if (state.error) notice();
        audioEpoch += 1; onAudioStart(); player.playSymbol(symbol, getSound()).catch((error) => notice(error.message, true));
      }
    } catch (error) { notice(error.message, true); }
  }

  async function findMe() {
    if (state.locating) return null;
    state.locating = true; notice(); update();
    try {
      const place = await callBoard('location');
      state.me = { ...place, time: Date.now() };
      return place;
    } finally { state.locating = false; update(); }
  }

  async function fillLocation() {
    const place = await findMe();
    if (!place) return;
    if (state.composeMode !== 'text') setCompose('text');
    if (state.composeMode !== 'text') return;
    setDraft(locationText(place));
    const accuracy = Math.max(1, Math.round(place.accuracy ?? 0));
    notice(accuracy > 100 ? `Only accurate to about ${formatDistance(accuracy)}. Go outside and try again for a better one, or press Send.` : `Accurate to about ${accuracy} m. Press Send to share it.`);
  }

  async function command(name) {
    const running = { tone: 'tone', tune: 'tuning' }[name];
    settingsNotice();
    if (name === 'tune') { const node = $('#board-tuning'); node.textContent = ''; }
    await boardRequest('POST', '/api/morse', { do: running && state.poll?.mo.st === running ? 'stop' : name });
    schedulePoll(150);
  }

  async function handleAction(action) {
    if (action === 'connect') return connect();
    if (action === 'disconnect') return disconnect();
    if (action === 'send') return send();
    if (action === 'stop') { await boardRequest('POST', '/api/morse', { do: 'stop' }); schedulePoll(150); return undefined; }
    if (action === 'location') return fillLocation();
    if (action === 'distance') return findMe();
    if (action === 'settings') { settingsNotice(); $('.radio-dialog').showModal(); updateSettings(); return undefined; }
    if (action === 'copy-location') {
      const place = state.poll?.loc;
      if (!place) return undefined;
      try { await navigator.clipboard.writeText(`${place.lat}, ${place.lon}`); notice('Coordinates copied.'); }
      catch { notice('Copying is not possible here. Press and hold the numbers instead.', true); }
    }
    return undefined;
  }

  const report = (error) => { if ($('.radio-dialog')?.open) settingsNotice(error.message); else notice(error.message, true); };

  panel.addEventListener('click', (event) => {
    const button = event.target.closest('button');
    if (!button || button.disabled || !panel.contains(button)) return;
    const { boardMode, boardCompose, boardFill, boardPlay, boardCommand, boardAction } = button.dataset;
    if (boardMode) changeMode(boardMode);
    else if (boardCompose) setCompose(boardCompose);
    else if (boardFill) { if (state.composeMode === 'morse') setCompose('text'); if (state.composeMode === 'text') setDraft(boardFill); }
    else if (boardPlay) { const message = log.messages.get(Number(boardPlay)); if (state.playing === message?.seq) stopAudio(); else if (message) play(message.text, message.seq).catch(report); }
    else if (boardCommand) command(boardCommand).catch(report);
    else if (boardAction) Promise.resolve(handleAction(boardAction)).catch(report);
  });
  panel.addEventListener('input', (event) => { if (event.target.id === 'board-draft' && state.composeMode === 'text') { state.draft = event.target.value; if (state.error) notice(); updateDraft(); } });
  panel.addEventListener('change', (event) => {
    const { name, value, id } = event.target;
    if (name === 'board-channel' || name === 'board-width') boardRequest('POST', '/api/morse', { do: name === 'board-width' ? 'width' : 'channel', v: value }).then(() => schedulePoll(150), report);
    else if (name === 'board-preset') {
      const preset = BOARD_PRESETS[Number(value)];
      settingsNotice(); $('#board-change').textContent = '';
      boardRequest('POST', '/api/lora', { sf: preset.sf, bw: preset.bw, sync: $('#board-sync').checked && state.poll?.peers.some((peer) => peer.act) ? 1 : 0 }).then(() => schedulePoll(150), (error) => { report(error); updateSettings(); });
    } else if (id === 'board-autoplay') { preferences.autoplay = event.target.checked; savePreferences(); }
    else if (id === 'board-person') { preferences.name = value.trim(); savePreferences(); }
  });

  const unsubscribe = subscribeBoard((event) => {
    if (event.kind === 'app') {
      state.background = event.state !== 'active';
      if (!state.background) schedulePoll(0);
    } else if (event.kind === 'link' && event.state === 'disconnected' && state.linked) unlinked(event.message || 'The connection to the board was lost.', true);
  });
  window.addEventListener('morse-native-background', () => { state.background = true; clearTimeout(pollTimer); stopAudio(); morseInput.stop(); pressControls.cancel(); });

  return {
    async open() {
      if (state.active) return;
      state.active = true;
      render();
      if (!isNative()) return;
      if (state.linked) { schedulePoll(0); return; }
      try {
        const board = await callBoard('getState');
        state.supported = board.supported === true;
        if (board.connected && !state.linked) linked();
        else if (state.active && !state.linked) render();
      } catch (error) { if (state.active) notice(error.message, true); }
    },
    close() {
      state.active = false;
      clearTimeout(pollTimer);
      stopAudio(); morseInput.flush(); pressControls.cancel();
      $('.radio-dialog')?.close();
    },
    stopAudio,
    destroy() { this.close(); unsubscribe(); pressControls.destroy(); },
  };
}
