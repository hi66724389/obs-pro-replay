import type {
  ChannelId,
  MarkSourceMode,
  ReplayEvent,
  ReplayState,
  WsIncomingMessage,
} from '../types/replay';

export class ApiError extends Error {
  status: number;
  code: string;

  constructor(status: number, code: string, message: string) {
    super(message);
    this.status = status;
    this.code = code;
  }
}

export interface ReplayApiClient {
  setPin(pin: string): void;
  getPin(): string;
  getState(): Promise<ReplayState>;
  startRecording(): Promise<void>;
  stopRecording(): Promise<void>;
  setActiveBank(bank: number): Promise<void>;
  markIn(payload: { source: MarkSourceMode; bank_index?: number; angles_mask?: number }): Promise<void>;
  markOut(payload: { source: MarkSourceMode; title?: string; tags?: string[] }): Promise<ReplayEvent>;
  quickMark(payload: {
    duration_sec: number;
    source: MarkSourceMode;
    bank_index?: number;
    angles_mask?: number;
    title?: string;
    tags?: string[];
  }): Promise<ReplayEvent>;
  channelTransport(
    channel: ChannelId,
    payload: {
      action: 'play' | 'pause' | 'stop' | 'rollback' | 'step' | 'seek' | 'linked' | 'goto_live';
      seconds?: number;
      delta?: number;
      pts_ns?: number;
      linked?: boolean;
      from_live_edge?: boolean;
      auto_play?: boolean;
    },
  ): Promise<void>;
  setChannelSpeed(channel: ChannelId, speed: number): Promise<void>;
  setChannelAngle(channel: ChannelId, cameraId: number): Promise<void>;
  listEvents(params?: {
    bank?: number;
    keyword?: string;
    tag?: string;
    starred?: boolean;
  }): Promise<ReplayEvent[]>;
  playEvent(eventId: string, opts?: { channel?: ChannelId; camera_id?: number; speed?: number; use_stinger?: boolean }): Promise<void>;
  patchEvent(
    eventId: string,
    patch: Partial<{
      title: string;
      tags: string[];
      starred: boolean;
      pinned: boolean;
      played: boolean;
      bank_index: number;
      angles_mask: number;
      in_pts_ns: number;
      out_pts_ns: number;
    }>,
  ): Promise<ReplayEvent>;
  deleteEvent(eventId: string): Promise<void>;
  exportEvent(payload: { event_id: string; container?: 'mov' | 'mxf' | 'mp4'; camera_id?: number }): Promise<{ ok: boolean; output_path?: string }>;
  restoreDirtySession(): Promise<{ ok: boolean; restored_events: number }>;
  connectWebSocket(handlers: {
    onMessage: (msg: WsIncomingMessage) => void;
    onOpen?: () => void;
    onClose?: () => void;
  }): { send: (payload: object) => void; close: () => void };
}

const PIN_STORAGE_KEY = 'obs_pro_replay_pin';

export function createReplayApiClient(baseUrl = ''): ReplayApiClient {
  let currentPin = typeof sessionStorage !== 'undefined' ? sessionStorage.getItem(PIN_STORAGE_KEY) ?? '' : '';

  const request = async <T>(path: string, init?: RequestInit): Promise<T> => {
    const headers: Record<string, string> = {
      'Content-Type': 'application/json',
      ...(init?.headers as Record<string, string> | undefined),
    };
    if (currentPin) {
      headers['X-Replay-Pin'] = currentPin;
    }

    const res = await fetch(`${baseUrl}${path}`, {
      ...init,
      headers,
    });

    const data = await res.json().catch(() => ({}));
    if (!res.ok) {
      throw new ApiError(
        res.status,
        typeof data.error === 'string' ? data.error : 'request_failed',
        typeof data.message === 'string' ? data.message : typeof data.error === 'string' ? data.error : `HTTP ${res.status}`,
      );
    }
    return data as T;
  };

  return {
    setPin(pin: string) {
      currentPin = pin.trim();
      if (typeof sessionStorage !== 'undefined') {
        if (currentPin) {
          sessionStorage.setItem(PIN_STORAGE_KEY, currentPin);
        } else {
          sessionStorage.removeItem(PIN_STORAGE_KEY);
        }
      }
    },

    getPin() {
      return currentPin;
    },

    getState() {
      return request<ReplayState>('/api/v1/state');
    },

    async startRecording() {
      await request('/api/v1/recording/start', { method: 'POST', body: '{}' });
    },

    async stopRecording() {
      await request('/api/v1/recording/stop', { method: 'POST', body: '{}' });
    },

    async setActiveBank(bank: number) {
      await request(`/api/v1/banks/${bank}`, { method: 'POST', body: '{}' });
    },

    async markIn(payload) {
      await request('/api/v1/mark/in', { method: 'POST', body: JSON.stringify(payload) });
    },

    async markOut(payload) {
      const res = await request<{ event: ReplayEvent }>('/api/v1/mark/out', {
        method: 'POST',
        body: JSON.stringify(payload),
      });
      return res.event;
    },

    async quickMark(payload) {
      const res = await request<{ event: ReplayEvent }>('/api/v1/mark/quick', {
        method: 'POST',
        body: JSON.stringify(payload),
      });
      return res.event;
    },

    async channelTransport(channel, payload) {
      await request(`/api/v1/channel/${channel}/transport`, {
        method: 'POST',
        body: JSON.stringify(payload),
      });
    },

    async setChannelSpeed(channel, speed) {
      await request(`/api/v1/channel/${channel}/speed`, {
        method: 'POST',
        body: JSON.stringify({ speed }),
      });
    },

    async setChannelAngle(channel, cameraId) {
      await request(`/api/v1/channel/${channel}/angle`, {
        method: 'POST',
        body: JSON.stringify({ camera_id: cameraId }),
      });
    },

    async listEvents(params) {
      const qs = new URLSearchParams();
      if (params?.bank) qs.set('bank', String(params.bank));
      if (params?.keyword) qs.set('keyword', params.keyword);
      if (params?.tag) qs.set('tag', params.tag);
      if (params?.starred) qs.set('starred', 'true');
      const query = qs.toString() ? `?${qs.toString()}` : '';
      const res = await request<{ events: ReplayEvent[] }>(`/api/v1/events${query}`);
      return res.events ?? [];
    },

    async playEvent(eventId, opts) {
      await request(`/api/v1/events/${encodeURIComponent(eventId)}/play`, {
        method: 'POST',
        body: JSON.stringify(opts ?? {}),
      });
    },

    async patchEvent(eventId, patch) {
      const res = await request<{ event: ReplayEvent }>(`/api/v1/events/${encodeURIComponent(eventId)}`, {
        method: 'PATCH',
        body: JSON.stringify(patch),
      });
      return res.event;
    },

    async deleteEvent(eventId) {
      await request(`/api/v1/events/${encodeURIComponent(eventId)}`, { method: 'DELETE' });
    },

    exportEvent(payload) {
      return request('/api/v1/export', { method: 'POST', body: JSON.stringify(payload) });
    },

    restoreDirtySession() {
      return request('/api/v1/recovery/restore', { method: 'POST', body: '{}' });
    },

    connectWebSocket({ onMessage, onOpen, onClose }) {
      let ws: WebSocket | null = null;
      let closedManually = false;
      let reconnectTimer: number | null = null;

      const openSocket = () => {
        const proto = window.location.protocol === 'https:' ? 'wss:' : 'ws:';
        const host = baseUrl ? baseUrl.replace(/^https?:\/\//, '') : window.location.host;
        const pinParam = currentPin ? `?pin=${encodeURIComponent(currentPin)}` : '';
        ws = new WebSocket(`${proto}//${host}/ws${pinParam}`);

        ws.onopen = () => {
          onOpen?.();
        };

        ws.onmessage = (ev) => {
          try {
            const parsed = JSON.parse(String(ev.data)) as WsIncomingMessage;
            onMessage(parsed);
          } catch {
            // Ignore malformed telemetry frame
          }
        };

        ws.onclose = () => {
          onClose?.();
          if (!closedManually) {
            reconnectTimer = window.setTimeout(openSocket, 1500);
          }
        };
      };

      openSocket();

      return {
        send(payload: object) {
          if (ws && ws.readyState === WebSocket.OPEN) {
            ws.send(JSON.stringify(payload));
          }
        },
        close() {
          closedManually = true;
          if (reconnectTimer !== null) {
            window.clearTimeout(reconnectTimer);
          }
          ws?.close();
        },
      };
    },
  };
}
