import { Regex, type SomeCompanionConfigField } from '@companion-module/base';
import type { ModuleConfig } from './types.js';

export const DEFAULT_CONFIG: ModuleConfig = {
  host: '127.0.0.1',
  port: 8990,
  pin: '',
  authToken: '',
  reconnectIntervalMs: 2000,
};

export function normalizeConfig(raw: Partial<ModuleConfig> | undefined): ModuleConfig {
  return {
    host: (raw?.host ?? DEFAULT_CONFIG.host).trim() || DEFAULT_CONFIG.host,
    port: Number(raw?.port) >= 1024 && Number(raw?.port) <= 65535 ? Number(raw?.port) : DEFAULT_CONFIG.port,
    pin: (raw?.pin ?? '').trim(),
    authToken: (raw?.authToken ?? '').trim(),
    reconnectIntervalMs:
      Number(raw?.reconnectIntervalMs) >= 500 ? Number(raw?.reconnectIntervalMs) : DEFAULT_CONFIG.reconnectIntervalMs,
  };
}

export function getConfigFields(): SomeCompanionConfigField[] {
  return [
    {
      type: 'static-text',
      id: 'info',
      width: 12,
      label: 'OBS Pro Replay Connection',
      value:
        'Connect to the embedded HTTP REST & WebSocket server of obs-pro-replay (default 127.0.0.1:8990). When connecting over LAN, enter the 4-6 digit PIN configured in OBS Pro Replay Settings.',
    },
    {
      type: 'textinput',
      id: 'host',
      label: 'Host / IP Address',
      width: 8,
      default: DEFAULT_CONFIG.host,
      regex: Regex.HOSTNAME,
    },
    {
      type: 'number',
      id: 'port',
      label: 'Port',
      width: 4,
      min: 1024,
      max: 65535,
      default: DEFAULT_CONFIG.port,
    },
    {
      type: 'textinput',
      id: 'pin',
      label: 'LAN Access PIN (4-6 digits)',
      width: 6,
      default: '',
    },
    {
      type: 'textinput',
      id: 'authToken',
      label: 'Optional API Token',
      width: 6,
      default: '',
    },
    {
      type: 'number',
      id: 'reconnectIntervalMs',
      label: 'WebSocket Reconnect Interval (ms)',
      width: 6,
      min: 500,
      max: 30000,
      default: DEFAULT_CONFIG.reconnectIntervalMs,
    },
  ];
}
