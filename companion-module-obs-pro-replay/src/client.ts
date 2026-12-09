import { EventEmitter } from 'node:events';
import WebSocket from 'ws';
import type { ChannelId, MarkSourceMode, ModuleConfig, ReplayEvent, ReplayState, WsIncomingMessage } from './types.js';

export class ReplayApiError extends Error {
  readonly status: number;
  readonly code: string;

  constructor(status: number, code: string, message: string) {
    super(message);
    this.name = 'ReplayApiError';
    this.status = status;
    this.code = code;
  }
}

export interface MinimalWebSocket {
  readyState: number;
  send(data: string): void;
  close(): void;
  on(event: 'open', listener: () => void): this;
  on(event: 'message', listener: (data: WebSocket.RawData) => void): this;
  on(event: 'close', listener: (code: number, reason: Buffer) => void): this;
  on(event: 'error', listener: (err: Error) => void): this;
}

export type FetchLike = (input: string, init?: RequestInit) => Promise<Response>;
export type WebSocketFactory = (url: string, headers: Record<string, string>) => MinimalWebSocket;

export interface ClientOptions {
  fetchFn?: FetchLike;
  wsFactory?: WebSocketFactory;
}

export class ObsProReplayClient extends EventEmitter {
  private config: ModuleConfig;
  private readonly fetchFn: FetchLike;
  private readonly wsFactory: WebSocketFactory;

  private ws: MinimalWebSocket | null = null;
  private reconnectTimer: NodeJS.Timeout | null = null;
  private manuallyClosed = false;

  private state: ReplayState | null = null;
  private events: ReplayEvent[] = [];
  private selectedEventId = '';

  constructor(config: ModuleConfig, options: ClientOptions = {}) {
    super();
    this.config = { ...config };
    this.fetchFn = options.fetchFn ?? ((url, init) => fetch(url, init));
    this.wsFactory =
      options.wsFactory ??
      ((url, headers) => new WebSocket(url, { headers }) as unknown as MinimalWebSocket);
  }

  updateConfig(config: ModuleConfig): void {
    this.config = { ...config };
  }

  get baseHttpUrl(): string {
    return `http://${this.config.host}:${this.config.port}`;
  }

  get wsUrl(): string {
    const params = new URLSearchParams();
    if (this.config.pin) {
      params.set('pin', this.config.pin);
    }
    if (this.config.authToken) {
      params.set('token', this.config.authToken);
    }
    const qs = params.toString();
    return `ws://${this.config.host}:${this.config.port}/ws${qs ? `?${qs}` : ''}`;
  }

  getStateSnapshot(): ReplayState | null {
    return this.state;
  }

  getEventsSnapshot(): ReplayEvent[] {
    return this.events;
  }

  getSelectedEventId(): string {
    return this.selectedEventId;
  }

  setSelectedEventId(eventId: string): void {
    this.selectedEventId = eventId;
    this.emit('selectionChanged', eventId);
  }

  stepSelectedEvent(delta: 1 | -1): ReplayEvent | null {
    if (this.events.length === 0) {
      return null;
    }
    const currentIdx = this.events.findIndex((ev) => ev.event_id === this.selectedEventId);
    let nextIdx: number;
    if (currentIdx < 0) {
      nextIdx = delta > 0 ? 0 : this.events.length - 1;
    } else {
      nextIdx = (currentIdx + delta + this.events.length) % this.events.length;
    }
    const target = this.events[nextIdx];
    this.selectedEventId = target.event_id;
    this.emit('selectionChanged', target.event_id);
    return target;
  }

  buildAuthHeaders(): Record<string, string> {
    const headers: Record<string, string> = {};
    if (this.config.pin) {
      headers['X-Replay-Pin'] = this.config.pin;
    }
    if (this.config.authToken) {
      headers['X-Api-Token'] = this.config.authToken;
      headers['Authorization'] = `Bearer ${this.config.authToken}`;
    }
    return headers;
  }

  async requestJson<T>(method: string, path: string, body?: unknown): Promise<T> {
    const headers: Record<string, string> = {
      ...this.buildAuthHeaders(),
    };
    if (body !== undefined) {
      headers['Content-Type'] = 'application/json';
    }

    const res = await this.fetchFn(`${this.baseHttpUrl}${path}`, {
      method,
      headers,
      body: body !== undefined ? JSON.stringify(body) : undefined,
    });

    const text = await res.text();
    let parsed: Record<string, unknown> = {};
    if (text.trim().length > 0) {
      try {
        parsed = JSON.parse(text) as Record<string, unknown>;
      } catch {
        parsed = { raw: text };
      }
    }

    if (!res.ok) {
      const errCode = typeof parsed.error === 'string' ? parsed.error : `http_${res.status}`;
      const errMsg = typeof parsed.message === 'string' ? parsed.message : `Request failed with HTTP ${res.status}`;
      if (res.status === 401) {
        this.emit('authError', errMsg);
      }
      throw new ReplayApiError(res.status, errCode, errMsg);
    }

    return parsed as T;
  }

  // ---------------------------------------------------------------------------
  // REST Control Methods
  // ---------------------------------------------------------------------------

  async fetchState(): Promise<ReplayState> {
    const next = await this.requestJson<ReplayState>('GET', '/api/v1/state');
    this.state = next;
    this.emit('stateUpdated', next);
    return next;
  }

  async fetchEvents(): Promise<ReplayEvent[]> {
    const res = await this.requestJson<{ events?: ReplayEvent[] }>('GET', '/api/v1/events');
    this.events = Array.isArray(res.events) ? res.events : [];
    if (!this.selectedEventId && this.events.length > 0) {
      this.selectedEventId = this.events[this.events.length - 1].event_id;
    }
    this.emit('eventsUpdated', this.events);
    return this.events;
  }

  async startRecording(): Promise<void> {
    await this.requestJson('POST', '/api/v1/recording/start');
  }

  async stopRecording(): Promise<void> {
    await this.requestJson('POST', '/api/v1/recording/stop');
  }

  async setActiveBank(bank: number): Promise<void> {
    await this.requestJson('POST', `/api/v1/banks/${bank}`);
  }

  async markIn(source: MarkSourceMode = 'live', bankIndex?: number): Promise<void> {
    await this.requestJson('POST', '/api/v1/mark/in', {
      source,
      ...(bankIndex !== undefined ? { bank_index: bankIndex } : {}),
    });
  }

  async markOut(source: MarkSourceMode = 'live', title?: string): Promise<{ event?: ReplayEvent }> {
    return this.requestJson<{ event?: ReplayEvent }>('POST', '/api/v1/mark/out', {
      source,
      ...(title ? { title } : {}),
    });
  }

  async quickMark(durationSec: number, source: MarkSourceMode = 'live', title?: string): Promise<{ event?: ReplayEvent }> {
    return this.requestJson<{ event?: ReplayEvent }>('POST', '/api/v1/mark/quick', {
      duration_sec: durationSec,
      source,
      ...(title ? { title } : {}),
    });
  }

  async channelTransport(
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
  ): Promise<void> {
    await this.requestJson('POST', `/api/v1/channel/${channel}/transport`, payload);
  }

  async setSpeed(channel: ChannelId, speed: number): Promise<void> {
    await this.requestJson('POST', `/api/v1/channel/${channel}/speed`, { speed });
  }

  async switchAngle(channel: ChannelId, cameraId: number): Promise<void> {
    await this.requestJson('POST', `/api/v1/channel/${channel}/angle`, { camera_id: cameraId });
  }

  async playEvent(
    eventId: string,
    options: { channel?: ChannelId; camera_id?: number; speed?: number; use_stinger?: boolean } = {},
  ): Promise<void> {
    await this.requestJson('POST', `/api/v1/events/${encodeURIComponent(eventId)}/play`, options);
  }

  // ---------------------------------------------------------------------------
  // WebSocket Lifecycle & Reactive State Handling
  // ---------------------------------------------------------------------------

  connect(): void {
    this.manuallyClosed = false;
    this.clearReconnectTimer();
    this.openSocket();
  }

  disconnect(): void {
    this.manuallyClosed = true;
    this.clearReconnectTimer();
    if (this.ws) {
      try {
        this.ws.close();
      } catch {
        // Ignore close errors during teardown
      }
      this.ws = null;
    }
  }

  handleIncomingWsMessage(msg: WsIncomingMessage): void {
    switch (msg.type) {
      case 'state_snapshot': {
        this.state = msg.data;
        this.emit('stateUpdated', this.state);
        break;
      }
      case 'timecode_tick': {
        if (this.state) {
          this.state = {
            ...this.state,
            ...msg,
            channel_a: msg.channel_a ?? this.state.channel_a,
            channel_b: msg.channel_b ?? this.state.channel_b,
            tally: msg.tally ?? this.state.tally,
            buffer: msg.buffer ?? this.state.buffer,
            telemetry: msg.telemetry ?? this.state.telemetry,
            pending_mark: msg.pending_mark ?? this.state.pending_mark,
          };
        } else if (msg.channel_a && msg.channel_b && msg.tally && msg.buffer && msg.telemetry && msg.pending_mark) {
          this.state = {
            engine_state: msg.engine_state ?? 'IDLE',
            session_id: msg.session_id ?? '',
            master_pts_ns: msg.master_pts_ns ?? 0,
            master_timecode: msg.master_timecode ?? '00:00:00:00',
            fps: msg.fps ?? 60,
            active_bank: msg.active_bank ?? 1,
            linked_mode: msg.linked_mode ?? false,
            pending_mark: msg.pending_mark,
            buffer: msg.buffer,
            channel_a: msg.channel_a,
            channel_b: msg.channel_b,
            tally: msg.tally,
            telemetry: msg.telemetry,
            cameras: msg.cameras ?? [],
          };
        }
        if (this.state) {
          this.emit('stateUpdated', this.state);
        }
        break;
      }
      case 'event_added': {
        const idx = this.events.findIndex((e) => e.event_id === msg.event.event_id);
        if (idx >= 0) {
          this.events[idx] = msg.event;
        } else {
          this.events = [...this.events, msg.event];
        }
        this.selectedEventId = msg.event.event_id;
        this.emit('eventsUpdated', this.events);
        break;
      }
      case 'event_updated': {
        const idx = this.events.findIndex((e) => e.event_id === msg.event.event_id);
        if (idx >= 0) {
          const next = [...this.events];
          next[idx] = msg.event;
          this.events = next;
        } else {
          this.events = [...this.events, msg.event];
        }
        this.emit('eventsUpdated', this.events);
        break;
      }
      case 'event_deleted': {
        this.events = this.events.filter((e) => e.event_id !== msg.event_id);
        if (this.selectedEventId === msg.event_id) {
          this.selectedEventId = this.events.length > 0 ? this.events[this.events.length - 1].event_id : '';
        }
        this.emit('eventsUpdated', this.events);
        break;
      }
      case 'tally_changed': {
        if (this.state) {
          this.state = {
            ...this.state,
            tally: msg.tally,
            channel_a: {
              ...this.state.channel_a,
              on_air: msg.tally.output_a_on_air,
              active_event_id: msg.tally.channel_a_event_id,
            },
            channel_b: {
              ...this.state.channel_b,
              on_air: msg.tally.output_b_on_air,
              active_event_id: msg.tally.channel_b_event_id,
            },
          };
        }
        this.emit('tallyChanged', msg.tally);
        if (this.state) {
          this.emit('stateUpdated', this.state);
        }
        break;
      }
      case 'buffer_warning': {
        this.emit('bufferWarning', msg);
        break;
      }
      case 'pong':
        break;
    }
  }

  private openSocket(): void {
    if (this.ws) {
      try {
        this.ws.close();
      } catch {
        // Ignore prior socket close error
      }
      this.ws = null;
    }

    const socket = this.wsFactory(this.wsUrl, this.buildAuthHeaders());
    this.ws = socket;

    socket.on('open', () => {
      this.emit('connected');
      void this.fetchState().catch((err) => this.emit('error', err));
      void this.fetchEvents().catch((err) => this.emit('error', err));
    });

    socket.on('message', (raw) => {
      try {
        const text = typeof raw === 'string' ? raw : raw.toString('utf8');
        const parsed = JSON.parse(text) as WsIncomingMessage;
        this.handleIncomingWsMessage(parsed);
      } catch {
        // Ignore malformed frame
      }
    });

    socket.on('error', (err) => {
      this.emit('socketError', err);
    });

    socket.on('close', () => {
      this.ws = null;
      this.emit('disconnected');
      if (!this.manuallyClosed) {
        this.scheduleReconnect();
      }
    });
  }

  private scheduleReconnect(): void {
    this.clearReconnectTimer();
    this.reconnectTimer = setTimeout(() => {
      this.reconnectTimer = null;
      if (!this.manuallyClosed) {
        this.openSocket();
      }
    }, this.config.reconnectIntervalMs);
  }

  private clearReconnectTimer(): void {
    if (this.reconnectTimer !== null) {
      clearTimeout(this.reconnectTimer);
      this.reconnectTimer = null;
    }
  }
}
