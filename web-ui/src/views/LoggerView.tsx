import React, { useMemo, useState } from 'react';
import type { ReplayApiClient } from '../api/client';
import type { MarkSourceMode, ReplayEvent, ReplayState } from '../types/replay';

export interface LoggerViewProps {
  api: ReplayApiClient;
  state: ReplayState;
  events: ReplayEvent[];
  onNotify: (msg: string, isError?: boolean) => void;
  onRefreshEvents: () => Promise<void>;
}

const BANKS = Array.from({ length: 20 }, (_, idx) => idx + 1);
const QUICK_TAGS = ['Goal', 'Kill', 'Ace', 'Save', 'Foul', 'Highlight', 'SlowMo', 'Review'];

/// Assistant / Logger View:
/// Permits Quick Mark, Mark In/Out, and editing Title / Tags / Star ONLY.
/// Strictly hides Play On-Air and Delete controls to protect live broadcast output.
export const LoggerView: React.FC<LoggerViewProps> = ({
  api,
  state,
  events,
  onNotify,
  onRefreshEvents,
}) => {
  const [selectedBank, setSelectedBank] = useState<number>(state.active_bank || 1);
  const [markSource, setMarkSource] = useState<MarkSourceMode>('live');
  const [draftTitle, setDraftTitle] = useState<string>('');
  const [selectedTags, setSelectedTags] = useState<string[]>([]);
  const [editingId, setEditingId] = useState<string | null>(null);
  const [editTitle, setEditTitle] = useState<string>('');
  const [editTags, setEditTags] = useState<string>('');

  const toggleDraftTag = (tag: string) => {
    setSelectedTags((prev) => (prev.includes(tag) ? prev.filter((t) => t !== tag) : [...prev, tag]));
  };

  const bankEvents = useMemo(
    () => events.filter((ev) => ev.bank_index === selectedBank),
    [events, selectedBank],
  );

  const runAction = async (fn: () => Promise<unknown>, successMsg?: string) => {
    try {
      await fn();
      if (successMsg) onNotify(successMsg);
    } catch (err) {
      onNotify(err instanceof Error ? err.message : 'Logger action failed', true);
    }
  };

  return (
    <div className="logger-layout" data-testid="logger-view">
      <section className="panel logger-marking-panel">
        <div className="card-header">
          <div>
            <h2>Assistant Logger Station</h2>
            <p className="muted">Safe logging mode — On-Air Playback & Delete controls are locked out.</p>
          </div>
          <div className="mono logger-tc">{state.master_timecode}</div>
        </div>

        <div className="logger-controls-grid">
          <label className="field-group">
            <span>Target Bank (1–20)</span>
            <select
              aria-label="Logger Bank"
              className="text-input"
              value={selectedBank}
              onChange={(e) => setSelectedBank(Number(e.target.value))}
            >
              {BANKS.map((b) => (
                <option key={b} value={b}>
                  Bank {b}
                </option>
              ))}
            </select>
          </label>

          <div className="field-group">
            <span>Mark Reference</span>
            <div className="segmented-toggle">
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

          <label className="field-group span-2">
            <span>Next Clip Title</span>
            <input
              type="text"
              className="text-input"
              placeholder="e.g. Round 12 Clutch 1v3"
              value={draftTitle}
              onChange={(e) => setDraftTitle(e.target.value)}
            />
          </label>
        </div>

        <div className="quick-tags-row">
          {QUICK_TAGS.map((tag) => (
            <button
              key={tag}
              type="button"
              className={`tag-toggle-btn ${selectedTags.includes(tag) ? 'active' : ''}`}
              onClick={() => toggleDraftTag(tag)}
            >
              #{tag}
            </button>
          ))}
        </div>

        <div className="mark-buttons-row">
          <button
            type="button"
            className={`btn btn-lg ${state.pending_mark.active ? 'btn-warning' : 'btn-primary'}`}
            onClick={() =>
              void runAction(
                () => api.markIn({ source: markSource, bank_index: selectedBank }),
                'Logger Mark In set',
              )
            }
          >
            MARK IN {state.pending_mark.active ? `(${state.pending_mark.in_timecode})` : ''}
          </button>
          <button
            type="button"
            className="btn btn-lg btn-success"
            onClick={() =>
              void runAction(async () => {
                await api.markOut({
                  source: markSource,
                  title: draftTitle.trim() || undefined,
                  tags: selectedTags,
                });
                setDraftTitle('');
                setSelectedTags([]);
                await onRefreshEvents();
              }, 'Clip logged')
            }
          >
            MARK OUT
          </button>
          {[5, 10, 15, 20].map((sec) => (
            <button
              key={sec}
              type="button"
              className="btn btn-lg btn-quick"
              onClick={() =>
                void runAction(async () => {
                  await api.quickMark({
                    duration_sec: sec,
                    source: markSource,
                    bank_index: selectedBank,
                    title: draftTitle.trim() || undefined,
                    tags: selectedTags,
                  });
                  setDraftTitle('');
                  await onRefreshEvents();
                }, `Quick Mark -${sec}s logged`)
              }
            >
              Quick -{sec}s
            </button>
          ))}
        </div>
      </section>

      <section className="panel logger-events-panel">
        <div className="card-header">
          <span>Logged Clips — Bank {selectedBank} ({bankEvents.length})</span>
        </div>

        <div className="event-list">
          {bankEvents.length === 0 ? (
            <div className="empty-state">No clips logged in Bank {selectedBank} yet.</div>
          ) : (
            bankEvents.map((ev) => {
              const isEditing = editingId === ev.event_id;
              return (
                <div key={ev.event_id} className="event-row">
                  <div className="event-row-main">
                    <div className="event-meta">
                      <button
                        type="button"
                        className={`star-btn ${ev.starred ? 'starred' : ''}`}
                        aria-label={`Star ${ev.title}`}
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
                            aria-label="Edit Title"
                            className="text-input"
                            value={editTitle}
                            onChange={(e) => setEditTitle(e.target.value)}
                          />
                          <input
                            aria-label="Edit Tags"
                            className="text-input"
                            placeholder="tag1, tag2"
                            value={editTags}
                            onChange={(e) => setEditTags(e.target.value)}
                          />
                          <button
                            type="button"
                            className="btn btn-xs btn-success"
                            onClick={() =>
                              void runAction(async () => {
                                const parsedTags = editTags
                                  .split(',')
                                  .map((t) => t.trim())
                                  .filter(Boolean);
                                await api.patchEvent(ev.event_id, {
                                  title: editTitle,
                                  tags: parsedTags,
                                });
                                setEditingId(null);
                                await onRefreshEvents();
                              }, 'Metadata saved')
                            }
                          >
                            Save
                          </button>
                        </div>
                      ) : (
                        <div>
                          <div className="event-title">{ev.title}</div>
                          <div className="event-sub mono">
                            {ev.in_timecode} → {ev.out_timecode} ({ev.duration_sec.toFixed(1)}s)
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
                        className="btn btn-xs"
                        onClick={() => {
                          setEditingId(ev.event_id);
                          setEditTitle(ev.title);
                          setEditTags(ev.tags.join(', '));
                        }}
                      >
                        Edit Title / Tags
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
