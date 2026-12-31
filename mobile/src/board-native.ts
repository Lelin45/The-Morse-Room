import { requireOptionalNativeModule, type EventSubscription } from 'expo-modules-core';
import * as Location from 'expo-location';
import { Platform } from 'react-native';

export interface BoardState { supported: boolean; connected: boolean }
export interface BoardAnswer { status: number; body: string }
export interface BoardRequest { method: 'GET' | 'POST'; path: string; body?: string }
export type BoardEvent = { kind: 'link'; state: 'disconnected'; message?: string };
export interface PhoneLocation { latitude: number; longitude: number; accuracy: number | null; approximate: boolean }

interface NativeBoardModule {
  getStateAsync(): Promise<BoardState>;
  connectAsync(options: { password: string }): Promise<{ connected: boolean }>;
  disconnectAsync(): Promise<void>;
  requestAsync(options: BoardRequest): Promise<BoardAnswer>;
  addListener(event: 'onBoardEvent', listener: (payload: BoardEvent) => void): EventSubscription;
}

const nativeModule = Platform.OS === 'android' ? requireOptionalNativeModule<NativeBoardModule>('MorseBoard') : null;

function requireBoard(): NativeBoardModule {
  if (!nativeModule) throw new Error('The LoRa board needs the Android app.');
  return nativeModule;
}

export const nativeBoard = {
  async getStateAsync(): Promise<BoardState> { return nativeModule ? nativeModule.getStateAsync() : { supported: false, connected: false }; },
  async connectAsync(password: string): Promise<{ connected: boolean }> { return requireBoard().connectAsync({ password }); },
  async disconnectAsync(): Promise<void> { if (nativeModule) await nativeModule.disconnectAsync(); },
  async requestAsync(request: BoardRequest): Promise<BoardAnswer> { return requireBoard().requestAsync(request); },
  addListener(event: 'onBoardEvent', listener: (payload: BoardEvent) => void): EventSubscription {
    return nativeModule ? nativeModule.addListener(event, listener) : { remove() {} };
  },
};

const FIX_TIMEOUT_MS = 40000;

/** One position from this phone, asked for only when the person taps a location button. */
export async function findPhone(): Promise<PhoneLocation> {
  const permission = await Location.requestForegroundPermissionsAsync();
  if (!permission.granted) {
    throw new Error(permission.canAskAgain ? 'Allow location access to use this.' : 'Allow location for Morse Room in the Android app settings.');
  }
  if (!await Location.hasServicesEnabledAsync()) throw new Error('Turn on Location on your phone, then try again.');
  let timer: ReturnType<typeof setTimeout> | undefined;
  const timeout = new Promise<null>((resolve) => { timer = setTimeout(() => resolve(null), FIX_TIMEOUT_MS); });
  try {
    const position = await Promise.race([Location.getCurrentPositionAsync({ accuracy: Location.Accuracy.Highest }), timeout])
      ?? await Location.getLastKnownPositionAsync({ maxAge: 5 * 60 * 1000, requiredAccuracy: 200 });
    if (!position) throw new Error('No position found. Go outside or near a window and try again.');
    const { latitude, longitude, accuracy } = position.coords;
    return { latitude, longitude, accuracy, approximate: permission.android?.accuracy === 'coarse' };
  } finally { clearTimeout(timer); }
}
