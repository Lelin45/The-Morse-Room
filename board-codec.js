import { RADIO_MORSE, encodeRadioText } from './radio-codec.js';

// The timing and limits below are fixed in the board firmware (hardware/lora-chat/main/morse_code.h).
export const BOARD_UNIT_MS = 80;
export const BOARD_COPY_GAP = 14;
export const BOARD_MAX_UNITS = 500;
export const BOARD_MAX_MORSE_TEXT = 60;
export const BOARD_MAX_LORA_BYTES = 200;
export const BOARD_WIDTHS = Object.freeze(['4.8', '9.7', '19.5']);
export const BOARD_PRESETS = Object.freeze([
  { name: 'Fast', note: 'Shortest range', sf: 9, bw: 125000 },
  { name: 'Normal', note: 'Longer range', sf: 11, bw: 125000 },
  { name: 'Far', note: 'Longest range, slow', sf: 12, bw: 62500 },
]);
// Characters the app can write in Morse but the board has no code for.
const NOT_ON_BOARD = /[;_]/u;

/** Tapped or typed dots and dashes, for example "... --- ...". The board reads them itself. */
export const isMorseCode = (text) => /[.\-·–—−…•]/u.test(text) && /^[.\-·–—−…•/|\s]+$/u.test(text);

export function boardUnits(text) {
  const words = encodeRadioText(text).split(' / ').filter(Boolean);
  let units = Math.max(0, words.length - 1) * 7;
  for (const word of words) {
    const letters = word.split(' ');
    units += (letters.length - 1) * 3;
    for (const letter of letters) units += [...letter].reduce((sum, mark) => sum + (mark === '-' ? 3 : 1), 0) + letter.length - 1;
  }
  return units;
}

/** What sending this text as beeps means, or why the board would refuse it. */
export function checkBoardMorse(text) {
  const value = String(text ?? '').trim().replace(/\s+/gu, ' ').toUpperCase();
  if (!value) return { ok: false, error: '' };
  let units;
  try {
    const missing = value.match(NOT_ON_BOARD);
    if (missing) throw new RangeError(`These characters cannot be sent in Morse: ${missing[0]}`);
    units = boardUnits(value);
  } catch (error) { return { ok: false, error: error.message }; }
  if (value.replaceAll(' ', '').length < 2) return { ok: false, error: 'Use at least 2 letters. One alone sounds like noise.' };
  if (value.length > BOARD_MAX_MORSE_TEXT || units > BOARD_MAX_UNITS) return { ok: false, error: 'Too long for Morse. Keep it under about 40 letters.' };
  return { ok: true, text: value, seconds: Math.round((2 * units + BOARD_COPY_GAP) * BOARD_UNIT_MS / 1000) };
}

export const utf8Length = (text) => new TextEncoder().encode(String(text ?? '')).length;

/** Dots and dashes to show next to a message. A received "?" is a letter that was not clear. */
export function showMorse(text, received = false) {
  return String(text ?? '').toUpperCase().split(/\s+/u).filter(Boolean)
    .map((word) => [...word].map((letter) => (received && letter === '?' ? '?' : RADIO_MORSE[letter] || '')).filter(Boolean).join(' '))
    .filter(Boolean).join(' / ').replaceAll('.', '·').replaceAll('-', '–');
}

/** The part of a received message that can be played as sound. */
export const playableText = (text) => [...String(text ?? '').toUpperCase()]
  .map((letter) => (letter !== '?' && RADIO_MORSE[letter] ? letter : ' ')).join('').trim().replace(/\s+/gu, ' ');

/** Four decimals are about 11 metres and keep the beeps short. The board recognises this form. */
export function locationText({ latitude, longitude }) {
  if (![latitude, longitude].every(Number.isFinite) || Math.abs(latitude) > 90 || Math.abs(longitude) > 180) {
    throw new RangeError('Your phone did not return a usable location.');
  }
  return `LOC ${latitude.toFixed(4)} ${longitude.toFixed(4)}`;
}

const DIRECTIONS = ['north', 'north-east', 'east', 'south-east', 'south', 'south-west', 'west', 'north-west'];
/** Distance and compass direction from one place to another. */
export function wayTo(from, to) {
  const rad = Math.PI / 180;
  const [a, b] = [from.latitude * rad, to.latitude * rad];
  const across = (to.longitude - from.longitude) * rad;
  const h = Math.sin((b - a) / 2) ** 2 + Math.cos(a) * Math.cos(b) * Math.sin(across / 2) ** 2;
  const metres = 2 * 6371008.8 * Math.asin(Math.min(1, Math.sqrt(h)));
  const degrees = (Math.atan2(Math.sin(across) * Math.cos(b), Math.cos(a) * Math.sin(b) - Math.sin(a) * Math.cos(b) * Math.cos(across)) / rad + 360) % 360;
  return { metres, degrees, direction: DIRECTIONS[Math.round(degrees / 45) % 8] };
}

export function formatDistance(metres) {
  if (metres < 995) return `${Math.round(metres / 10) * 10} m`;
  return `${(metres / 1000).toFixed(metres < 9950 ? 2 : metres < 99500 ? 1 : 0)} km`;
}

export function formatAgo(milliseconds) {
  const seconds = Math.max(0, Math.round(milliseconds / 1000));
  if (seconds < 60) return `${seconds} s ago`;
  if (seconds < 3600) return `${Math.floor(seconds / 60)} min ago`;
  return `${Math.floor(seconds / 3600)} h ${Math.floor(seconds % 3600 / 60)} min ago`;
}

export const createBoardLog = () => ({ node: null, up: 0, rev: 0, loaded: false, messages: new Map() });

/**
 * Add one /api/poll answer to the message list.
 * restart: this is another board, or it was switched off and on, so ask again from the beginning.
 * heard: Morse messages that arrived just now. Older ones, loaded when connecting, are not in it.
 */
export function applyPoll(log, poll, now = Date.now()) {
  if (log.node !== null && (poll.node !== log.node || poll.up < log.up)) {
    Object.assign(log, { node: poll.node, up: poll.up, rev: 0, loaded: false });
    log.messages.clear();
    return { restart: true, changed: true, heard: [] };
  }
  const heard = [];
  let changed = !log.loaded;
  for (const message of poll.msgs ?? []) {
    const old = log.messages.get(message.seq);
    // The board has no clock, only its running time.
    log.messages.set(message.seq, { ...message, time: old?.time ?? now - (poll.up - message.up) });
    if (!old && !message.out && message.kind && log.loaded) heard.push(message);
    changed = true;
  }
  Object.assign(log, { node: poll.node, up: poll.up, rev: poll.rev, loaded: true });
  return { restart: false, changed, heard };
}

const HEARD = ['', 'heard only once', 'heard twice', 'heard twice, both the same'];
const SENT = {
  queued: 'Waiting to be sent', sending: 'Sending', sent: 'Sent, waiting for an answer', noack: 'Sent, but no board answered',
  failed: 'Not sent', stopped: 'Stopped',
};
export function describeMessage(message) {
  if (message.kind) {
    if (message.out) return message.st === 'sent' ? 'Sent as beeps' : message.st === 'sending' ? 'Sending beeps' : SENT[message.st] ?? '';
    return `${HEARD[message.kind] ?? ''} · ${message.rssi} dBm`;
  }
  if (!message.out) return `${message.rssi} dBm`;
  if (message.st === 'delivered') return `Received by ${message.acks} ${message.acks === 1 ? 'board' : 'boards'}`;
  return SENT[message.st] ?? '';
}

/** One line about what the board is doing. tone: '' | 'hot' (something is coming in) | 'busy' | 'bad'. */
export function describeBoard(poll) {
  if (!poll) return { text: 'Reading the board', tone: '' };
  if (!poll.radio.ok) return { text: 'The radio on the board has a problem', tone: 'bad' };
  if (poll.switching) return { text: 'Switching', tone: 'busy' };
  if (poll.mode === 'morse') {
    const morse = poll.mo;
    const left = `${Math.ceil(morse.left / 1000)} s`;
    const [text, tone] = {
      learning: ['Measuring the background noise', ''], listening: ['Listening for beeps', ''],
      hearing: ['Hearing beeps', 'hot'], checking: ['Hearing it a second time', 'hot'], steady: ['Hearing a long beep', 'hot'],
      sending: [`Sending “${morse.now}” twice · ${left}`, 'busy'], tone: [`Sending a long beep · ${left}`, 'busy'],
      tuning: [`Looking for the long beep · ${left}`, 'busy'], scanning: [`Checking the noise · ${left}`, 'busy'],
    }[morse.st] ?? ['Starting', ''];
    return { text: morse.q ? `${text} · ${morse.q} waiting` : text, tone };
  }
  if (poll.cfg.phase !== 'idle') return { text: 'Changing the LoRa settings', tone: 'busy' };
  if (poll.radio.state === 'tx') return { text: 'Sending', tone: 'busy' };
  const near = poll.peers.filter((peer) => peer.act).length;
  return { text: `Listening · ${near} ${near === 1 ? 'board' : 'boards'} nearby`, tone: '' };
}
