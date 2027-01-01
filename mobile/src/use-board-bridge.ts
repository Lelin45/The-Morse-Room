import { useCallback, useEffect, type RefObject } from 'react';
import { AppState } from 'react-native';
import type { WebView } from 'react-native-webview';
import { findPhone, nativeBoard } from './board-native';

type BoardMessage = { type?: string; action?: string; requestId?: string; payload?: Record<string, unknown> };

/** Expo puts the name of the native function in front of the message. */
const readable = (error: unknown) => {
  const message = (error instanceof Error ? error.message : '').split('→ Caused by: ').pop()?.trim() ?? '';
  // An unexpected fault has only a technical name. Keep it, because it helps to find the cause.
  const fault = /^(?:[\w$]+\.)+([\w$]+)$/u.exec(message);
  if (fault) return `The app has a problem here (${fault[1]}). Please report it.`;
  return message.replace(/^[\w.$]+Exception: /u, '').trim() || 'The board did not answer.';
};

function injectBoardEvent(webview: RefObject<WebView | null>, detail: unknown) {
  // Received text ends up in a script here, so nothing in it may end that script.
  const json = JSON.stringify(detail).replace(/</g, '\\u003c').replace(/\u2028/g, '\\u2028').replace(/\u2029/g, '\\u2029');
  webview.current?.injectJavaScript(`window.dispatchEvent(new CustomEvent('morse-board',{detail:${json}}));true;`);
}

/** Lets the bundled Board screen reach the LoRa board and this phone's position. */
export function useBoardBridge(webview: RefObject<WebView | null>) {
  const publish = useCallback((detail: unknown) => injectBoardEvent(webview, detail), [webview]);

  useEffect(() => {
    const events = nativeBoard.addListener('onBoardEvent', publish);
    const lifecycle = AppState.addEventListener('change', (state) => {
      if (state === 'active') publish({ kind: 'app', state: 'active' });
    });
    return () => { events.remove(); lifecycle.remove(); };
  }, [publish]);

  return useCallback((message: BoardMessage): boolean => {
    if (message.type !== 'board-command') return false;
    if (!message.requestId || !/^board[0-9_]+$/u.test(message.requestId)) return true;
    const requestId = message.requestId;
    const payload = message.payload && typeof message.payload === 'object' && !Array.isArray(message.payload) ? message.payload : {};
    void (async () => {
      try {
        let data: unknown;
        switch (message.action) {
          case 'getState': data = await nativeBoard.getStateAsync(); break;
          case 'connect': data = await nativeBoard.connectAsync(String(payload.password ?? '')); break;
          case 'disconnect': data = await nativeBoard.disconnectAsync(); break;
          case 'request': {
            const method = payload.method === 'POST' ? 'POST' : 'GET';
            data = await nativeBoard.requestAsync({ method, path: String(payload.path ?? ''), ...(method === 'POST' ? { body: String(payload.body ?? '') } : {}) });
            break;
          }
          case 'location': data = await findPhone(); break;
          default: throw new Error('This board command is unavailable.');
        }
        publish({ requestId, ok: true, data: data ?? null });
      } catch (error) { publish({ requestId, ok: false, error: readable(error) }); }
    })();
    return true;
  }, [publish]);
}
