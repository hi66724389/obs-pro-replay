import React, { useRef, useState } from 'react';
import type { ReplayApiClient } from '../api/client';
import type { ChannelId, ReplayEvent, ReplayState } from '../types/replay';

export interface TouchDeckViewProps {
  api: ReplayApiClient;
  state: ReplayState;
  events: ReplayEvent[];
  onNotify: (msg: string, isError?: boolean) => void;
  onRefreshEvents: () => Promise<void>;
}

const CAMERAS = [1, 2, 3, 4, 5, 6, 7, 8];

export const TouchDeckView: React.FC<TouchDeckViewProps> = ({
  api,
  state,
  events,
  onNotify,
  onRefreshEvents,
}) => {
  const [channel, setChannel] = useState<ChannelId>('A');
  const chSnap = channel === 'A' ? state.channel_a : state.channel_b;
  const [tbarSpeed, setTbarSpeed] = useState<number>(chSnap.speed || 1.0);
  const faderTrackRef = useRef<HTMLDivElement | null>(null);
  const draggingRef = useRef<boolean>(false);

  const runAction = async (fn: () => Promise<unknown>, successMsg?: string) => {
    try {
      await fn();
      if (successMsg) onNotify(successMsg);
    } catch (err) {
      onNotify(err instanceof Error ? err.message : 'Touch action failed', true);
    }
  };

  const applySpeed = (speed: number) => {
    const clamped = Math.round(Math.max(0.25, Math.min(1.0, speed)) * 100) / 100;
    setTbarSpeed(clamped);
    void runAction(() => api.setChannelSpeed(channel, clamped));
  };

  const updateFaderFromClientY = (clientY: number) => {
    const el = faderTrackRef.current;
    if (!el) return;
    const rect = el.getBoundingClientRect();
    const fracFromBottom = 1 - Math.max(0, Math.min(1, (clientY - rect.top) / Math.max(1, rect.height)));
    const mappedSpeed = 0.25 + fracFromBottom * 0.75;
    applySpeed(mappedSpeed);
  };

  const handlePlayLast = () => {
    const lastEvent = events[events.length - 1];
    if (!lastEvent) {
      onNotify('No event available to play', true);
      return;
    }
    void runAction(
      () => api.playEvent(lastEvent.event_id, { channel, speed: tbarSpeed }),
      `Playing ${lastEvent.title} on CH ${channel}`,
    );
  };

  const handlePct = ((tbarSpeed - 0.25) / 0.75) * 100;

  return (
    <div className="touch-deck-layout" data-testid="touch-deck-view">
      {/* Left: Big Touch Action Pads */}
      <div className="touch-pads-area">
        <div className="touch-channel-bar">
          <button
            type="button"
            className={`touch-btn ${channel === 'A' ? 'btn-accent' : ''} ${state.tally.output_a_on_air ? 'tally-glow' : ''}`}
            onClick={() => setChannel('A')}
          >
            CH A {state.tally.output_a_on_air ? '● ON-AIR' : ''}
          </button>
          <button
            type="button"
            className={`touch-btn ${channel === 'B' ? 'btn-accent' : ''} ${state.tally.output_b_on_air ? 'tally-glow' : ''}`}
            onClick={() => setChannel('B')}
          >
            CH B {state.tally.output_b_on_air ? '● ON-AIR' : ''}
          </button>
          <div className="touch-tc mono">{state.master_timecode}</div>
        </div>

        <div className="touch-grid-4">
          {[5, 10, 15, 20].map((sec) => (
            <button
              key={sec}
              type="button"
              className="touch-pad btn-quick"
              onClick={() =>
                void runAction(async () => {
                  await api.quickMark({ duration_sec: sec, source: 'live', bank_index: state.active_bank });
                  await onRefreshEvents();
                }, `Marked -${sec}s`)
              }
            >
              <span className="pad-main">-{sec}s</span>
              <span className="pad-sub">QUICK MARK</span>
            </button>
          ))}
        </div>

        <div className="touch-grid-4">
          <button
            type="button"
            className={`touch-pad ${state.pending_mark.active ? 'btn-warning' : 'btn-primary'}`}
            onClick={() =>
              void runAction(
                () => api.markIn({ source: 'live', bank_index: state.active_bank }),
                'Mark In',
              )
            }
          >
            <span className="pad-main">MARK IN</span>
            <span className="pad-sub">{state.pending_mark.active ? state.pending_mark.in_timecode : 'LIVE'}</span>
          </button>
          <button
            type="button"
            className="touch-pad btn-success"
            onClick={() =>
              void runAction(async () => {
                await api.markOut({ source: 'live' });
                await onRefreshEvents();
              }, 'Mark Out')
            }
          >
            <span className="pad-main">MARK OUT</span>
            <span className="pad-sub">SAVE EVENT</span>
          </button>
          <button type="button" className="touch-pad btn-danger" onClick={handlePlayLast}>
            <span className="pad-main">▶ PLAY LAST</span>
            <span className="pad-sub">CH {channel}</span>
          </button>
          <button
            type="button"
            className="touch-pad btn-primary"
            onClick={() =>
              void runAction(() =>
                api.channelTransport(channel, { action: chSnap.state === 'PLAYING' ? 'pause' : 'play' }),
              )
            }
          >
            <span className="pad-main">{chSnap.state === 'PLAYING' ? '❚❚ PAUSE' : '▶ PLAY'}</span>
            <span className="pad-sub">{chSnap.state}</span>
          </button>
        </div>

        <div className="touch-grid-4">
          {CAMERAS.map((cam) => (
            <button
              key={cam}
              type="button"
              className={`touch-pad cam-pad ${chSnap.active_camera_id === cam ? 'active-cam' : ''}`}
              onClick={() => void runAction(() => api.setChannelAngle(channel, cam))}
            >
              <span className="pad-main">CAM {cam}</span>
              <span className="pad-sub">{chSnap.active_camera_id === cam ? 'ACTIVE' : 'CUT'}</span>
            </button>
          ))}
        </div>
      </div>

      {/* Right: Virtual T-Bar Slow-Motion Fader */}
      <aside className="panel tbar-panel" data-testid="virtual-tbar">
        <div className="tbar-header">
          <span>VIRTUAL T-BAR</span>
          <strong className="mono tbar-readout">{Math.round(tbarSpeed * 100)}%</strong>
        </div>

        <div className="tbar-body">
          <div
            ref={faderTrackRef}
            className="tbar-track"
            onPointerDown={(e) => {
              draggingRef.current = true;
              updateFaderFromClientY(e.clientY);
            }}
            onPointerMove={(e) => {
              if (draggingRef.current) {
                updateFaderFromClientY(e.clientY);
              }
            }}
            onPointerUp={() => {
              draggingRef.current = false;
            }}
            onPointerLeave={() => {
              draggingRef.current = false;
            }}
          >
            <div className="tbar-fill" style={{ height: `${handlePct}%` }} />
            <div className="tbar-handle" style={{ bottom: `calc(${handlePct}% - 18px)` }}>
              <span className="mono">{tbarSpeed.toFixed(2)}x</span>
            </div>
          </div>

          <input
            aria-label="Virtual T-Bar Speed"
            className="tbar-accessible-slider"
            type="range"
            min={0.25}
            max={1.0}
            step={0.05}
            value={tbarSpeed}
            onChange={(e) => applySpeed(Number(e.target.value))}
          />

          <div className="tbar-presets">
            {[1.0, 0.75, 0.5, 0.25].map((sp) => (
              <button
                key={sp}
                type="button"
                className={`btn ${Math.abs(tbarSpeed - sp) < 0.03 ? 'btn-accent' : ''}`}
                onClick={() => applySpeed(sp)}
              >
                {sp.toFixed(2)}x
              </button>
            ))}
          </div>
        </div>
      </aside>
    </div>
  );
};
