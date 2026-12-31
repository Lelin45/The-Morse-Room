import test from 'node:test';
import assert from 'node:assert/strict';
import { readFile } from 'node:fs/promises';
import {
  BOARD_COPY_GAP, BOARD_MAX_MORSE_TEXT, BOARD_MAX_UNITS, BOARD_UNIT_MS, applyPoll, boardUnits, checkBoardMorse, createBoardLog,
  describeBoard, describeMessage, formatAgo, formatDistance, isMorseCode, locationText, playableText, showMorse, wayTo,
} from '../board-codec.js';
import { RADIO_MORSE } from '../radio-codec.js';

const firmware = (name) => readFile(new URL(`../hardware/lora-chat/main/${name}`, import.meta.url), 'utf8');

test('timing, limits and codes are the ones in the board firmware', async () => {
  const header = await firmware('morse_code.h');
  const constant = (name) => Number(header.match(new RegExp(`#define ${name}\\s+(\\d+)`))[1]);
  assert.equal(BOARD_UNIT_MS, constant('MORSE_UNIT_MS'));
  assert.equal(BOARD_COPY_GAP, constant('MORSE_COPY_GAP'));
  assert.equal(BOARD_MAX_UNITS, constant('MORSE_UNITS_MAX'));
  assert.equal(BOARD_MAX_MORSE_TEXT, constant('MORSE_TEXT_MAX'));
  const table = [...(await firmware('morse_code.c')).matchAll(/\{'(\\?.)', "([.-]+)"\}/g)].map(([, letter, code]) => [letter.at(-1), code]);
  assert(table.length > 45);
  for (const [letter, code] of table) assert.equal(RADIO_MORSE[letter], code, letter);
  const missing = Object.keys(RADIO_MORSE).filter((letter) => !table.some(([known]) => known === letter));
  for (const letter of missing) assert.equal(checkBoardMorse(`AB${letter}`).ok, false, letter);
});

test('sending time matches what the board reports', () => {
  assert.equal(boardUnits('E'), 1);
  assert.equal(boardUnits('HELP'), 7 + 3 + 1 + 3 + 9 + 3 + 11);
  // From the log of a real board: "IT7DSY" 10.6 s, "IMYEYIN" 11.2 s, "KXAGAURV" 14.4 s
  for (const [text, seconds] of [['IT7DSY', 10.56], ['IMYEYIN', 11.2], ['KXAGAURV', 14.4]]) {
    assert.equal((2 * boardUnits(text) + BOARD_COPY_GAP) * BOARD_UNIT_MS / 1000, seconds);
  }
  assert.deepEqual(checkBoardMorse('  help   me '), { ok: true, text: 'HELP ME', seconds: 10 });
});

test('messages the board would refuse are explained before sending', () => {
  assert.deepEqual(checkBoardMorse('   '), { ok: false, error: '' });
  assert.match(checkBoardMorse('a').error, /at least 2 letters/);
  assert.match(checkBoardMorse('नमस्ते').error, /cannot be sent/);
  assert.match(checkBoardMorse('0'.repeat(28)).error, /Too long/);
  assert.match(checkBoardMorse('e'.repeat(61)).error, /Too long/);
  assert(checkBoardMorse('LOC -33.8688 -151.2093').ok);
});

test('dots and dashes are recognised and shown', () => {
  assert(isMorseCode('... --- ...'));
  assert(isMorseCode('· – / ···'));
  assert(!isMorseCode('27.7172 -85'));
  assert(!isMorseCode('  '));
  assert.equal(showMorse('Hi a'), '···· ·· / ·–');
  assert.equal(showMorse('A?', true), '·– ?');
  assert.equal(showMorse('A?'), '·– ··––··');
  assert.equal(playableText('HE?P 27.7%'), 'HE P 27.7');
});

test('a location is sent the way the board recognises it', () => {
  assert.equal(locationText({ latitude: 27.71722, longitude: 85.32401 }), 'LOC 27.7172 85.3240');
  assert.equal(locationText({ latitude: -0.00001, longitude: 0 }), 'LOC -0.0000 0.0000');
  assert.throws(() => locationText({ latitude: 91, longitude: 0 }));
  assert.throws(() => locationText({ latitude: NaN, longitude: 0 }));
});

test('distance and direction', () => {
  const kathmandu = { latitude: 27.7172, longitude: 85.3240 };
  const north = wayTo(kathmandu, { latitude: 27.7262, longitude: 85.3240 });
  assert(Math.abs(north.metres - 1000.8) < 1);
  assert.equal(north.direction, 'north');
  assert.equal(wayTo(kathmandu, { latitude: 27.7172, longitude: 85.33 }).direction, 'east');
  assert.equal(wayTo(kathmandu, { latitude: 27.70, longitude: 85.30 }).direction, 'south-west');
  const sydney = wayTo(kathmandu, { latitude: -33.8688, longitude: 151.2093 });
  assert(Math.abs(sydney.metres - 9_760_000) < 60_000);
  assert.equal(wayTo(kathmandu, kathmandu).metres, 0);
  assert.equal(wayTo({ latitude: 0, longitude: 179.99 }, { latitude: 0, longitude: -179.99 }).direction, 'east');
  assert.deepEqual([4, 996, 1234, 12345, 250000].map(formatDistance), ['0 m', '1.00 km', '1.23 km', '12.3 km', '250 km']);
  assert.deepEqual([400, 61000, 7384000].map(formatAgo), ['0 s ago', '1 min ago', '2 h 3 min ago']);
});

const poll = (extra) => ({ node: 'C1E34194', up: 100000, rev: 5, msgs: [], ...extra });
const morse = (seq, extra) => ({ seq, out: 0, kind: 3, up: 90000, text: 'HELP', st: 'received', rssi: -72, ...extra });

test('old messages load silently, new Morse is reported once, updates replace', () => {
  const log = createBoardLog();
  assert.deepEqual(applyPoll(log, poll({ msgs: [morse(1)] }), 1_000_000), { restart: false, changed: true, heard: [] });
  assert.equal(log.messages.get(1).time, 990_000);
  assert.deepEqual(applyPoll(log, poll({ up: 101000, rev: 5 })), { restart: false, changed: false, heard: [] });
  const next = applyPoll(log, poll({ up: 102000, rev: 7, msgs: [morse(2), morse(3, { out: 1, st: 'queued' }), morse(4, { kind: 0 })] }), 2_000_000);
  assert.deepEqual(next.heard.map((message) => message.seq), [2]);
  assert.equal(log.rev, 7);
  assert.deepEqual(applyPoll(log, poll({ up: 103000, rev: 8, msgs: [morse(2)] })).heard, []);
  const time = log.messages.get(3).time;
  applyPoll(log, poll({ up: 109000, rev: 9, msgs: [morse(3, { out: 1, st: 'sent' })] }), 9_000_000);
  assert.equal(log.messages.get(3).st, 'sent');
  assert.equal(log.messages.get(3).time, time);
});

test('another board or a restarted board starts a new list', () => {
  const log = createBoardLog();
  applyPoll(log, poll({ msgs: [morse(1)] }));
  assert.equal(applyPoll(log, poll({ node: 'C1E34D38' })).restart, true);
  assert.equal(log.messages.size, 0);
  assert.equal(log.rev, 0);
  assert.deepEqual(applyPoll(log, poll({ node: 'C1E34D38', msgs: [morse(9)] })).heard, []);
  assert.equal(applyPoll(log, poll({ node: 'C1E34D38', up: 500 })).restart, true);
});

test('states and messages are described in plain words', () => {
  const base = { radio: { ok: true, state: 'rx' }, cfg: { phase: 'idle' }, peers: [{ act: true }, { act: false }], mode: 'lora' };
  assert.equal(describeBoard(base).text, 'Listening · 1 board nearby');
  const beeps = { ...base, mode: 'morse', mo: { st: 'sending', now: 'HELP', left: 4200, q: 1 } };
  assert.deepEqual(describeBoard(beeps), { text: 'Sending “HELP” twice · 5 s · 1 waiting', tone: 'busy' });
  assert.equal(describeBoard({ ...base, radio: { ok: false } }).tone, 'bad');
  assert.equal(describeMessage(morse(1)), 'heard twice, both the same · -72 dBm');
  assert.equal(describeMessage({ out: 1, kind: 2, st: 'sent' }), 'Sent as beeps');
  assert.equal(describeMessage({ out: 1, kind: 0, st: 'delivered', acks: 1 }), 'Received by 1 board');
  assert.equal(describeMessage({ out: 1, kind: 0, st: 'noack' }), 'Sent, but no board answered');
});
