import React, { useMemo, useRef, useState } from 'react';
import type { BufferBoundsState, PendingMarkState, ReplayEvent } from '../types/replay';

interface ZoomableScrubBarProps {
  buffer: BufferBoundsState;
  playheadPtsNs: number;
  playheadTimecode: string;
  pendingMark: PendingMarkState;
  events: ReplayEvent[];
  onSeek: (ptsNs: number) => void;
}

export const ZoomableScrubBar: React.FC<ZoomableScrubBarProps> = ({
  buffer,
  playheadPtsNs,
  playheadTimecode,
  pendingMark,
  events,
  onSeek,
}) => {
  const [zoom, setZoom] = useState<number>(1);
  const [panRatio, setPanRatio] = useState<number>(1); // 1 = anchored to live edge
  const trackRef = useRef<HTMLDivElement | null>(null);
  const draggingRef = useRef<boolean>(false);

  const totalSpanNs = Math.max(1_000_000_000, buffer.latest_pts_ns - buffer.earliest_pts_ns);
  const visibleSpanNs = totalSpanNs / zoom;
  const maxStartOffsetNs = Math.max(0, totalSpanNs - visibleSpanNs);
  const windowStartNs = buffer.earliest_pts_ns + maxStartOffsetNs * panRatio;
  const windowEndNs = windowStartNs + visibleSpanNs;

  const toPercent = (ptsNs: number): number => {
    const ratio = (ptsNs - windowStartNs) / Math.max(1, visibleSpanNs);
    return Math.max(0, Math.min(100, ratio * 100));
  };

  const seekFromClientX = (clientX: number) => {
    const el = trackRef.current;
    if (!el) return;
    const rect = el.getBoundingClientRect();
    const frac = Math.max(0, Math.min(1, (clientX - rect.left) / Math.max(1, rect.width)));
    const targetPts = Math.round(windowStartNs + frac * visibleSpanNs);
    onSeek(targetPts);
  };

  const visibleEvents = useMemo(
    () => events.filter((ev) => ev.out_pts_ns >= windowStartNs && ev.in_pts_ns <= windowEndNs),
    [events, windowStartNs, windowEndNs],
  );

  const playheadPct = toPercent(playheadPtsNs || buffer.latest_pts_ns);
  const pendingPct = pendingMark.active ? toPercent(pendingMark.in_pts_ns) : null;

  return (
    <div className="scrub-container" data-testid="zoomable-scrub-bar">
      <div className="scrub-header">
        <span className="scrub-title">
          TIMELINE SCRUB BAR · <strong className="mono">{playheadTimecode}</strong>
        </span>
        <div className="scrub-zoom-controls">
          <label className="zoom-label">
            Zoom {zoom.toFixed(1)}x
            <input
              aria-label="Timeline Zoom"
              type="range"
              min={1}
              max={16}
              step={0.5}
              value={zoom}
              onChange={(e) => setZoom(Number(e.target.value))}
            />
          </label>
          {zoom > 1 && (
            <label className="zoom-label">
              Pan
              <input
                aria-label="Timeline Pan"
                type="range"
                min={0}
                max={1}
                step={0.01}
                value={panRatio}
                onChange={(e) => setPanRatio(Number(e.target.value))}
              />
            </label>
          )}
          <span className="scrub-span mono">
            Window: {(visibleSpanNs / 1_000_000_000).toFixed(1)}s / {(totalSpanNs / 1_000_000_000).toFixed(1)}s
          </span>
        </div>
      </div>

      <div
        ref={trackRef}
        className="scrub-track"
        role="slider"
        aria-label="Replay Timeline Position"
        aria-valuemin={buffer.earliest_pts_ns}
        aria-valuemax={buffer.latest_pts_ns}
        aria-valuenow={playheadPtsNs}
        tabIndex={0}
        onPointerDown={(e) => {
          draggingRef.current = true;
          seekFromClientX(e.clientX);
        }}
        onPointerMove={(e) => {
          if (draggingRef.current) {
            seekFromClientX(e.clientX);
          }
        }}
        onPointerUp={() => {
          draggingRef.current = false;
        }}
        onPointerLeave={() => {
          draggingRef.current = false;
        }}
      >
        {/* Marked event segments */}
        {visibleEvents.map((ev) => {
          const left = toPercent(ev.in_pts_ns);
          const right = toPercent(ev.out_pts_ns);
          const width = Math.max(1.2, right - left);
          return (
            <div
              key={ev.event_id}
              className={`scrub-event-segment ${ev.on_air ? 'on-air' : ''}`}
              style={{ left: `${left}%`, width: `${width}%` }}
              title={`${ev.title} (${ev.in_timecode} - ${ev.out_timecode})`}
            />
          );
        })}

        {/* Pending Mark In marker */}
        {pendingPct !== null && (
          <div className="scrub-mark-in" style={{ left: `${pendingPct}%` }} title={`Mark In: ${pendingMark.in_timecode}`}>
            <span>IN</span>
          </div>
        )}

        {/* Playhead needle */}
        <div className="scrub-playhead" style={{ left: `${playheadPct}%` }}>
          <div className="scrub-playhead-cap" />
        </div>
      </div>
    </div>
  );
};
