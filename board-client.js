// Messages to the Android part of the app, which talks to the LoRa board over the board's own Wi-Fi.
const listeners = new Set();
const requests = new Map();
let counter = 0;

if (typeof window !== 'undefined') window.addEventListener('morse-board', ({ detail = {} }) => {
  if (detail.requestId && requests.has(detail.requestId)) {
    const request = requests.get(detail.requestId);
    requests.delete(detail.requestId); clearTimeout(request.timer);
    if (detail.ok) request.resolve(detail.data);
    else request.reject(new Error(detail.error || 'The board did not answer.'));
  }
  if (detail.kind) for (const listener of listeners) listener(detail);
});

export function subscribeBoard(listener) {
  listeners.add(listener);
  return () => listeners.delete(listener);
}

// Connecting waits for the person to choose the board in Android's own window.
const TIMEOUTS = { connect: 100000, location: 60000 };

export function callBoard(action, payload = {}) {
  if (!globalThis.window?.ReactNativeWebView) {
    return action === 'getState' ? Promise.resolve({ supported: false }) : Promise.reject(new Error('The LoRa board connects through the Android app.'));
  }
  const requestId = `board${Date.now()}_${++counter}`;
  return new Promise((resolve, reject) => {
    const timer = setTimeout(() => { requests.delete(requestId); reject(new Error('The board did not answer.')); }, TIMEOUTS[action] ?? 12000);
    requests.set(requestId, { resolve, reject, timer });
    window.ReactNativeWebView.postMessage(JSON.stringify({ type: 'board-command', action, payload, requestId }));
  });
}

/** One request to the board's web address. Its answers are JSON, errors as {ok:false, err}. */
export async function boardRequest(method, path, form) {
  const answer = await callBoard('request', { method, path, ...(form ? { body: new URLSearchParams(form).toString() } : {}) });
  let data;
  try { data = JSON.parse(answer.body); } catch { throw new Error('The board sent an answer the app does not understand.'); }
  if (answer.status !== 200 || data.ok === false) throw new Error(data.err || 'The board refused this.');
  return data;
}
