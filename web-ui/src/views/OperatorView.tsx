import React, { useMemo, useState } from 'react';
import type { ReplayApiClient } from '../api/client';
import { ZoomableScrubBar } from '../components/ZoomableScrubBar';
import type {
  ChannelId,
  MarkSourceMode,
  ProxyPreviewFrame,
  ReplayEvent,
  ReplayState,
} from '../types/replay';

export interface OperatorViewProps {
  api: ReplayApiClient;
  state: ReplayState;
  events: ReplayEvent[];
  previewFrame: ProxyPreviewFrame | null;
  previewCameraId: number;
  onSelectPreviewCamera: (camId: number) => void;
  onNotify: (msg: string, isError?: boolean) => void;
  onRefreshEvents: () => Promise<void>;
}

const BANKS = Array.from({ length: 20 }, (_, idx) => idx + 1);
const CAMERAS = [1, 2, 3, 4, 5, 6, 7, 8];
const SPEED_PRESETS = [0.25, 0.5, 0.75, 1.0];

export const OperatorView: React.FC<OperatorViewProps> = ({
  api,
  state,
  events,
  previewFrame,
  previewCameraId,
  onSelectPreviewCamera,
  onNotify,
  onRefreshEvents,
}) => {
  const [selectedBank, setSelectedBank] = useState<number>(state.active_bank || 1);
  const [markSource, setMarkSource] = useState<MarkSourceMode>('live');
  const [activeChannel, setActiveChannel] = useState<ChannelId>('A');
  const [keyword, setKeyword] = useState<string>('');
  const [tagFilter, setTagFilter] = useState<string>('');
  const [starredOnly, setStarredOnly] = useState<boolean>(false);
  const [anglesMask, setAnglesMask] = useState<number>(0x0f); // CAM1..CAM4 default
  const [editingEventId, setEditingEventId] = useState<string | null>(null);
  const [editTitle, setEditTitle] = useState<string>('');
  const [editTags, setEditTags] = useState<string>('');

  const activeChSnap = activeChannel === 'A' ? state.channel_a : state.channel_b;

  const toggleCameraBit = (camId: number) => {
    const bit = 1 << (camId - 1);
    setAnglesMask((prev) => {
      const next = prev ^ bit;
      return next === 0 ? bit : next;
    });
  };

  const bankCounts = useMemo(() => {
    const counts: Record<number, number> = {};
    for (const ev of events) {
      counts[ev.bank_index] = (counts[ev.bank_index] ?? 0) + 1;
    }
    return counts;
  }, [events]);

  const filteredEvents = useMemo(() => {
    const kw = keyword.trim().toLowerCase();
    const tf = tagFilter.trim().toLowerCase();
    return events.filter((ev) => {
      if (ev.bank_index !== selectedBank) return false;
      if (starredOnly && !ev.starred) return false;
      if (kw) {
        const inTitle = ev.title.toLowerCase().includes(kw);
        const inTags = ev.tags.some((t) => t.toLowerCase().includes(kw));
        if (!inTitle && !inTags) return false;
      }
      if (tf && !ev.tags.some((t) => t.toLowerCase() === tf)) {
        return false;
      }
      return true;
    });
  }, [events, selectedBank, keyword, tagFilter, starredOnly]);

  const runAction = async (fn: () => Promise<unknown>, successMsg?: string) => {
    try {
      await fn();
      if (successMsg) onNotify(successMsg);
    } catch (err) {
      onNotify(err instanceof Error ? err.message : 'Action failed', true);
    }
  };

  const handleSelectBank = (bank: number) => {
    setSelectedBank(bank);
    void runAction(() => api.setActiveBank(bank));
  };

  const previewSrc = previewFrame
    ? `data:${previewFrame.mime_type};base64,${previewFrame.data_base64}`
    : null;

  return (
    <div className="operator-grid" data-testid="operator-view">
      {/* Left Column: Proxy Preview + A/B Channels + Speed & Scrub Bar */}
      <section className="panel preview-transport-panel">
        <div className="preview-stage">
          <div className="preview-overlay-top">
            <span className="pill mono">PREVIEW CAM {previewCameraId}</span>
            <span className={`pill tally-pill ${state.tally.output_a_on_air ? 'on-air' : ''}`}>
              OUT A: {state.tally.output_a_on_air ? 'ON-AIR' : 'OFF-AIR'}
            </span>
            <span className={`pill tally-pill ${state.tally.output_b_on_air ? 'on-air' : ''}`}>
              OUT B: {state.tally.output_b_on_air ? 'ON-AIR' : 'OFF-AIR'}
            </span>
          </div>

          {previewSrc ? (
            <img className="preview-image" src={previewSrc} alt={`Proxy Preview CAM ${previewCameraId}`} />
          ) : (
            <div className="preview-placeholder">
              <div className="mono preview-tc-large">{state.master_timecode}</div>
              <div className="muted">Waiting for Low-Latency Proxy Preview Stream...</div>
            </div>
          )}

          <div className="preview-cam-strip">
            {CAMERAS.map((cam) => (
              <button
                key={cam}
                type="button"
                className={`btn btn-xs ${previewCameraId === cam ? 'btn-accent' : ''}`}
                onClick={() => onSelectPreviewCamera(cam)}
              >
                CAM {cam}
              </button>
            ))}
          </div>
        </div>

        {/* Dual Mode Marking: Live vs Position Bar + Mark In/Out/-5/-10/-20 */}
        <div className="control-card">
          <div className="card-header">
            <span>MARKING DECK</span>
            <div className="segmented-toggle" role="group" aria-label="Mark Source Mode">
              <button
                type="button"
                className={`seg-btn ${markSource === 'live' ? 'active' : ''}`}
                onClick={() => setMarkSource('live')}
              >
                LIVE
              </button>
              <button
                type="button"
                className={`seg-btn ${markSource === 'playhead' ? 'active' : ''}`}
                onClick={() => setMarkSource('playhead')}
              >
                POSITION BAR
              </button>
            </div>
          </div>

          <div className="mark-buttons-row">
            <button
              type="button"
              className={`btn ${state.pending_mark.active ? 'btn-warning' : 'btn-primary'}`}
              onClick={() =>
                void runAction(
                  () => api.markIn({ source: markSource, bank_index: selectedBank, angles_mask: anglesMask }),
                  `Mark In (${markSource.toUpperCase()})`,
                )
              }
            >
              MARK IN {state.pending_mark.active ? `(${state.pending_mark.in_timecode})` : ''}
            </button>
            <button
              type="button"
              className="btn btn-success"
              onClick={() =>
                void runAction(async () => {
                  await api.markOut({ source: markSource });
                  await onRefreshEvents();
                }, 'Event Marked Out')
              }
            >
              MARK OUT
            </button>
            {[5, 10, 15, 20].map((sec) => (
              <button
                key={sec}
                type="button"
                className="btn btn-quick"
                onClick={() =>
                  void runAction(async () => {
                    await api.quickMark({
                      duration_sec: sec,
                      source: markSource,
                      bank_index: selectedBank,
                      angles_mask: anglesMask,
                    });
                    await onRefreshEvents();
                  }, `Quick Mark -${sec}s`)
                }
              >
                -{sec}s
              </button>
            ))}
          </div>
        </div>

        {/* A/B Dual Channel + Camera Switcher + Slow-Mo Speed */}
        <div className="control-card">
          <div className="card-header">
            <div className="channel-selector">
              <button
                type="button"
                className={`btn btn-sm ${activeChannel === 'A' ? 'btn-accent' : ''}`}
                onClick={() => setActiveChannel('A')}
              >
                CH A · CAM{state.channel_a.active_camera_id} · {state.channel_a.speed.toFixed(2)}x
              </button>
              <button
                type="button"
                className={`btn btn-sm ${activeChannel === 'B' ? 'btn-accent' : ''}`}
                onClick={() => setActiveChannel('B')}
              >
                CH B · CAM{state.channel_b.active_camera_id} · {state.channel_b.speed.toFixed(2)}x
              </button>
            </div>
            <button
              type="button"
              className={`btn btn-sm ${state.linked_mode ? 'btn-warning' : ''}`}
              onClick={() =>
                void runAction(() =>
                  api.channelTransport(activeChannel, { action: 'linked', linked: !state.linked_mode }),
                )
              }
            >
              {state.linked_mode ? 'LINKED A|B ON' : 'LINK A|B OFF'}
            </button>
          </div>

          <div className="angle-grid">
            {CAMERAS.map((cam) => (
              <button
                key={cam}
                type="button"
                className={`btn btn-sm ${activeChSnap.active_camera_id === cam ? 'btn-danger' : ''}`}
                onClick={() => void runAction(() => api.setChannelAngle(activeChannel, cam))}
              >
                CAM {cam}
              </button>
            ))}
          </div>

          <div className="transport-speed-row">
            <button
              type="button"
              className="btn btn-sm"
              onClick={() => void runAction(() => api.channelTransport(activeChannel, { action: 'step', delta: -1 }))}
            >
              -1F
            </button>
            <button
              type="button"
              className="btn btn-sm btn-primary"
              onClick={() =>
                void runAction(() =>
                  api.channelTransport(activeChannel, {
                    action: activeChSnap.state === 'PLAYING' ? 'pause' : 'play',
                  }),
                )
              }
            >
              {activeChSnap.state === 'PLAYING' ? 'PAUSE' : 'PLAY'}
            </button>
            <button
              type="button"
              className="btn btn-sm"
              onClick={() => void runAction(() => api.channelTransport(activeChannel, { action: 'step', delta: 1 }))}
            >
              +1F
            </button>
            <button
              type="button"
              className="btn btn-sm"
              onClick={() =>
                void runAction(() => api.channelTransport(activeChannel, { action: 'rollback', seconds: 5 }))
              }
            >
              ↺ -5s
            </button>
            <button
              type="button"
              className="btn btn-sm"
              onClick={() => void runAction(() => api.channelTransport(activeChannel, { action: 'goto_live' }))}
            >
              LIVE
            </button>

            <div className="speed-presets">
              {SPEED_PRESETS.map((sp) => (
                <button
                  key={sp}
                  type="button"
                  className={`btn btn-xs ${Math.abs(activeChSnap.speed - sp) < 0.03 ? 'btn-accent' : ''}`}
                  onClick={() => void runAction(() => api.setChannelSpeed(activeChannel, sp))}
                >
                  {sp}x
                </button>
              ))}
              <input
                aria-label="Fine Playback Speed"
                type="range"
                min={0.25}
                max={1.0}
                step={0.05}
                value={activeChSnap.speed}
                onChange={(e) => void runAction(() => api.setChannelSpeed(activeChannel, Number(e.target.value)))}
              />
            </div>
          </div>
        </div>

        {/* Zoomable Timeline Scrub Bar */}
        <ZoomableScrubBar
          buffer={state.buffer}
          playheadPtsNs={activeChSnap.current_pts_ns}
          playheadTimecode={activeChSnap.current_timecode}
          pendingMark={state.pending_mark}
          events={filteredEvents}
          onSeek={(ptsNs) => void runAction(() => api.channelTransport(activeChannel, { action: 'seek', pts_ns: ptsNs }))}
        />
      </section>

      {/* Right Column: 20 Event Banks + Filters + Angle Checkbox Matrix + Event Table */}
      <section className="panel events-panel">
        <div className="bank-strip" role="tablist" aria-label="20 Event Banks">
          {BANKS.map((bank) => (
            <button
              key={bank}
              type="button"
              role="tab"
              aria-selected={selectedBank === bank}
              className={`bank-tab ${selectedBank === bank ? 'active' : ''}`}
              onClick={() => handleSelectBank(bank)}
            >
              <span>B{bank}</span>
              {bankCounts[bank] ? <small>{bankCounts[bank]}</small> : null}
            </button>
          ))}
        </div>

        <div className="filter-bar">
          <input
            type="search"
            className="text-input"
            placeholder="Search title / tags..."
            value={keyword}
            onChange={(e) => setKeyword(e.target.value)}
          />
          <input
            type="text"
            className="text-input tag-input"
            placeholder="Tag filter"
            value={tagFilter}
            onChange={(e) => setTagFilter(e.target.value)}
          />
          <label className="checkbox-pill">
            <input type="checkbox" checked={starredOnly} onChange={(e) => setStarredOnly(e.target.checked)} />
            ★ Starred
          </label>
        </div>

        <div className="angle-matrix" aria-label="Camera Angles Matrix">
          <span className="muted">Mark Angles:</span>
          {CAMERAS.map((cam) => {
            const checked = (anglesMask & (1 << (cam - 1))) !== 0;
            return (
              <label key={cam} className={`angle-checkbox ${checked ? 'checked' : ''}`}>
                <input
                  type="checkbox"
                  checked={checked}
                  onChange={() => toggleCameraBit(cam)}
                />
                C{cam}
              </label>
            );
          })}
        </div>

        <div className="event-list">
          {filteredEvents.length === 0 ? (
            <div className="empty-state">No events in Bank {selectedBank}. Use Mark In/Out or Quick Mark.</div>
          ) : (
            filteredEvents.map((ev) => {
              const isEditing = editingEventId === ev.event_id;
              return (
                <div key={ev.event_id} className={`event-row ${ev.on_air ? 'on-air-row' : ''}`}>
                  <div className="event-row-main">
                    <div className="event-meta">
                      <button
                        type="button"
                        className={`star-btn ${ev.starred ? 'starred' : ''}`}
                        title="Toggle Star"
                        onClick={() =>
                          void runAction(async () => {
                            await api.patchEvent(ev.event_id, { starred: !ev.starred });
                            await onRefreshEvents();
                          })
                        }
                      >
                        {ev.starred ? '★' : '☆'}
                      </button>
                      {isEditing ? (
                        <div className="inline-edit">
                          <input
                            className="text-input"
                            value={editTitle}
                            onChange={(e) => setEditTitle(e.target.value)}
                          />
                          <input
                            className="text-input"
                            placeholder="comma tags"
                            value={editTags}
                            onChange={(e) => setEditTags(e.target.value)}
                          />
                          <button
                            type="button"
                            className="btn btn-xs btn-success"
                            onClick={() =>
                              void runAction(async () => {
                                const tags = editTags
                                  .split(',')
                                  .map((t) => t.trim())
                                  .filter(Boolean);
                                await api.patchEvent(ev.event_id, { title: editTitle, tags });
                                setEditingEventId(null);
                                await onRefreshEvents();
                              }, 'Event updated')
                            }
                          >
                            Save
                          </button>
                        </div>
                      ) : (
                        <div>
                          <div className="event-title">
                            {ev.title}
                            {ev.on_air && <span className="pill tally-pill on-air">ON-AIR</span>}
                            {ev.played && <span className="pill played-pill">PLAYED</span>}
                          </div>
                          <div className="event-sub mono">
                            {ev.in_timecode} → {ev.out_timecode} ({ev.duration_sec.toFixed(1)}s) · C
                            {ev.angles.join(',')}
                          </div>
                          {ev.tags.length > 0 && (
                            <div className="tag-list">
                              {ev.tags.map((t) => (
                                <span key={t} className="tag-chip">
                                  #{t}
                                </span>
                              ))}
                            </div>
                          )}
                        </div>
                      )}
                    </div>

                    <div className="event-actions">
                      <button
                        type="button"
                        className="btn btn-xs btn-primary"
                        onClick={() =>
                          void runAction(
                            () => api.playEvent(ev.event_id, { channel: activeChannel }),
                            `Playing ${ev.title} on CH ${activeChannel}`,
                          )
                        }
                      >
                        Play On-Air
                      </button>
                      <button
                        type="button"
                        className="btn btn-xs"
                        onClick={() => {
                          setEditingEventId(ev.event_id);
                          setEditTitle(ev.title);
                          setEditTags(ev.tags.join(', '));
                        }}
                      >
                        Edit
                      </button>
                      <button
                        type="button"
                        className="btn btn-xs"
                        onClick={() =>
                          void runAction(
                            () => api.exportEvent({ event_id: ev.event_id, container: 'mov' }),
                            `Export queued for ${ev.title}`,
                          )
                        }
                      >
                        Export
                      </button>
                      <button
                        type="button"
                        className="btn btn-xs btn-danger"
                        disabled={ev.on_air}
                        title={ev.on_air ? 'Protected: Event is ON-AIR' : 'Delete Event'}
                        onClick={() =>
                          void runAction(async () => {
                            await api.deleteEvent(ev.event_id);
                            await onRefreshEvents();
                          }, 'Event deleted')
                        }
                      >
                        Delete
                      </button>
                    </div>
                  </div>
                </div>
              );
            })
          )}
        </div>
      </section>
    </div>
  );
};
