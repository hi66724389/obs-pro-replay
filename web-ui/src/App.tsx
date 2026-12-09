import React, { useCallback, useEffect, useMemo, useRef, useState } from 'react';
import { ApiError, createReplayApiClient } from './api/client';
import { PinAuthModal } from './components/PinAuthModal';
import type {
  BufferWarningMessage,
  ProxyPreviewFrame,
  ReplayEvent,
  ReplayState,
  ViewMode,
} from './types/replay';
import { LoggerView } from './views/LoggerView';
import { OperatorView } from './views/OperatorView';
import { TouchDeckView } from './views/TouchDeckView';

const DEFAULT_STATE: ReplayState = {
  engine_state: 'IDLE',
  session_id: '',
  master_pts_ns: 0,
  master_timecode: '00:00:00:00',
  fps: 60,
  active_bank: 1,
  linked_mode: false,
  pending_mark: { active: false, in_pts_ns: 0, in_timecode: '' },
  buffer: { valid: false, earliest_pts_ns: 0, latest_pts_ns: 10_000_000_000, duration_sec: 10 },
  channel_a: {
    channel: 'A',
    state: 'STOPPED',
    active_camera_id: 1,
    speed: 1.0,
    has_frame: false,
    current_pts_ns: 0,
    current_timecode: '00:00:00:00',
    on_air: false,
    active_event_id: '',
  },
  channel_b: {
    channel: 'B',
    state: 'STOPPED',
    active_camera_id: 2,
    speed: 1.0,
    has_frame: false,
    current_pts_ns: 0,
    current_timecode: '00:00:00:00',
    on_air: false,
    active_event_id: '',
  },
  tally: {
    output_a_on_air: false,
    output_b_on_air: false,
    protection_enabled: true,
    program_scene_name: '',
    channel_a_event_id: '',
    channel_b_event_id: '',
  },
  telemetry: {
    disk_free_gb: 0,
    disk_total_gb: 0,
    estimated_remaining_minutes: 0,
    gpu_load_percent: 0,
    buffer_warning: false,
  },
  cameras: [],
};

export const App: React.FC = () => {
  const api = useMemo(() => createReplayApiClient(), []);
  const [view, setView] = useState<ViewMode>('operator');
  const [state, setState] = useState<ReplayState>(DEFAULT_STATE);
  const [events, setEvents] = useState<ReplayEvent[]>([]);
  const [connected, setConnected] = useState<boolean>(false);
  const [authNeeded, setAuthNeeded] = useState<boolean>(false);
  const [authError, setAuthError] = useState<string>('');
  const [previewCameraId, setPreviewCameraId] = useState<number>(1);
  const [previewFrame, setPreviewFrame] = useState<ProxyPreviewFrame | null>(null);
  const [bufferWarning, setBufferWarning] = useState<BufferWarningMessage | null>(null);
  const [toast, setToast] = useState<{ text: string; isError: boolean } | null>(null);
  const wsHandleRef = useRef<{ send: (payload: object) => void; close: () => void } | null>(null);

  const notify = useCallback((text: string, isError = false) => {
    setToast({ text, isError });
    window.setTimeout(() => {
      setToast((prev) => (prev && prev.text === text ? null : prev));
    }, 3200);
  }, []);

  const refreshEvents = useCallback(async () => {
    try {
      const list = await api.listEvents();
      setEvents(list);
    } catch (err) {
      if (err instanceof ApiError && err.status === 401) {
        setAuthNeeded(true);
      }
    }
  }, [api]);

  const bootstrap = useCallback(async () => {
    try {
      const [s, evs] = await Promise.all([api.getState(), api.listEvents()]);
      setState(s);
      setEvents(evs);
      setAuthNeeded(false);
      setAuthError('');
    } catch (err) {
      if (err instanceof ApiError && err.status === 401) {
        setAuthNeeded(true);
      }
    }
  }, [api]);

  useEffect(() => {
    void bootstrap();
  }, [bootstrap]);

  useEffect(() => {
    if (authNeeded) return;

    const handle = api.connectWebSocket({
      onOpen: () => {
        setConnected(true);
        handle.send({ type: 'subscribe_preview', camera_id: previewCameraId, enabled: true });
      },
      onClose: () => setConnected(false),
      onMessage: (msg) => {
        switch (msg.type) {
          case 'timecode_tick':
            setState((prev) => ({
              ...prev,
              ...msg,
              channel_a: msg.channel_a ?? prev.channel_a,
              channel_b: msg.channel_b ?? prev.channel_b,
              tally: msg.tally ?? prev.tally,
              buffer: msg.buffer ?? prev.buffer,
              telemetry: msg.telemetry ?? prev.telemetry,
              pending_mark: msg.pending_mark ?? prev.pending_mark,
            }));
            break;
          case 'state_snapshot':
            setState(msg.data);
            break;
          case 'event_added':
            setEvents((prev) => [...prev.filter((e) => e.event_id !== msg.event.event_id), msg.event]);
            break;
          case 'event_updated':
            setEvents((prev) => prev.map((e) => (e.event_id === msg.event.event_id ? msg.event : e)));
            break;
          case 'event_deleted':
            setEvents((prev) => prev.filter((e) => e.event_id !== msg.event_id));
            break;
          case 'tally_changed':
            setState((prev) => ({ ...prev, tally: msg.tally }));
            break;
          case 'buffer_warning':
            setBufferWarning(msg);
            break;
          case 'proxy_preview':
            setPreviewFrame(msg);
            break;
          default:
            break;
        }
      },
    });
    wsHandleRef.current = handle;

    return () => {
      handle.close();
      wsHandleRef.current = null;
    };
  }, [api, authNeeded, previewCameraId]);

  const handleSelectPreviewCamera = (camId: number) => {
    setPreviewCameraId(camId);
    wsHandleRef.current?.send({ type: 'subscribe_preview', camera_id: camId, enabled: true });
  };

  const handlePinSubmit = async (pin: string) => {
    api.setPin(pin);
    try {
      const [s, evs] = await Promise.all([api.getState(), api.listEvents()]);
      setState(s);
      setEvents(evs);
      setAuthNeeded(false);
      setAuthError('');
      notify('LAN PIN verified');
    } catch {
      setAuthError('Invalid PIN code. Please check OBS Pro Replay Settings.');
    }
  };

  const isRecording = state.engine_state === 'RECORDING';

  return (
    <div className="app-shell">
      <header className="top-nav">
        <div className="brand-group">
          <span className="brand-title">OBS PRO REPLAY</span>
          <button
            type="button"
            className={`btn btn-sm ${isRecording ? 'btn-danger' : ''}`}
            onClick={() =>
              void (isRecording ? api.stopRecording() : api.startRecording())
                .then(() => bootstrap())
                .catch((e) => notify(e instanceof Error ? e.message : 'Failed', true))
            }
          >
            {isRecording ? '● REC' : '○ IDLE'}
          </button>
          <span className="master-tc mono">{state.master_timecode}</span>
        </div>

        <nav className="view-switcher" aria-label="Console Perspectives">
          <button
            type="button"
            className={`nav-tab ${view === 'operator' ? 'active' : ''}`}
            onClick={() => setView('operator')}
          >
            Operator
          </button>
          <button
            type="button"
            className={`nav-tab ${view === 'logger' ? 'active' : ''}`}
            onClick={() => setView('logger')}
          >
            Logger
          </button>
          <button
            type="button"
            className={`nav-tab ${view === 'touch' ? 'active' : ''}`}
            onClick={() => setView('touch')}
          >
            Touch Deck
          </button>
        </nav>

        <div className="status-group">
          <span className="mono status-chip">
            Disk {state.telemetry.disk_free_gb.toFixed(1)} GB · GPU {Math.round(state.telemetry.gpu_load_percent)}%
          </span>
          <span className={`pill ${connected ? 'ws-live' : 'ws-offline'}`}>
            {connected ? 'WS LIVE' : 'OFFLINE'}
          </span>
        </div>
      </header>

      {bufferWarning && (
        <div className="warning-strip">
          ⚠ {bufferWarning.message} ({bufferWarning.disk_free_gb.toFixed(1)} GB free)
        </div>
      )}

      {state.dirty_session_available && (
        <div className="recovery-strip">
          <span>⚠ Unclean shutdown detected on previous session.</span>
          <button
            type="button"
            className="btn btn-xs btn-warning"
            onClick={() =>
              void api
                .restoreDirtySession()
                .then((res) => {
                  notify(`Recovered ${res.restored_events} events`);
                  return bootstrap();
                })
                .catch((e) => notify(e instanceof Error ? e.message : 'Recovery failed', true))
            }
          >
            Restore Previous Session
          </button>
        </div>
      )}

      <main className="main-stage">
        {view === 'operator' && (
          <OperatorView
            api={api}
            state={state}
            events={events}
            previewFrame={previewFrame}
            previewCameraId={previewCameraId}
            onSelectPreviewCamera={handleSelectPreviewCamera}
            onNotify={notify}
            onRefreshEvents={refreshEvents}
          />
        )}
        {view === 'logger' && (
          <LoggerView
            api={api}
            state={state}
            events={events}
            onNotify={notify}
            onRefreshEvents={refreshEvents}
          />
        )}
        {view === 'touch' && (
          <TouchDeckView
            api={api}
            state={state}
            events={events}
            onNotify={notify}
            onRefreshEvents={refreshEvents}
          />
        )}
      </main>

      {toast && <div className={`toast ${toast.isError ? 'toast-error' : 'toast-info'}`}>{toast.text}</div>}

      <PinAuthModal visible={authNeeded} errorText={authError} onSubmitPin={(pin) => void handlePinSubmit(pin)} />
    </div>
  );
};

export default App;
