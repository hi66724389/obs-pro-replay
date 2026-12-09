import { fireEvent, render, screen, within } from '@testing-library/react';
import { describe, expect, it, vi } from 'vitest';
import type { ReplayApiClient } from '../api/client';
import type { ReplayEvent, ReplayState } from '../types/replay';
import { LoggerView } from '../views/LoggerView';
import { OperatorView } from '../views/OperatorView';
import { TouchDeckView } from '../views/TouchDeckView';

function makeState(): ReplayState {
  return {
    engine_state: 'RECORDING',
    session_id: 'sess-1',
    master_pts_ns: 10_000_000_000,
    master_timecode: '00:00:10:00',
    fps: 60,
    active_bank: 1,
    linked_mode: false,
    pending_mark: { active: false, in_pts_ns: 0, in_timecode: '' },
    buffer: { valid: true, earliest_pts_ns: 0, latest_pts_ns: 20_000_000_000, duration_sec: 20 },
    channel_a: {
      channel: 'A',
      state: 'PAUSED',
      active_camera_id: 1,
      speed: 0.5,
      has_frame: true,
      current_pts_ns: 8_000_000_000,
      current_timecode: '00:00:08:00',
      on_air: false,
      active_event_id: '',
    },
    channel_b: {
      channel: 'B',
      state: 'STOPPED',
      active_camera_id: 2,
      speed: 1.0,
      has_frame: true,
      current_pts_ns: 8_000_000_000,
      current_timecode: '00:00:08:00',
      on_air: false,
      active_event_id: '',
    },
    tally: {
      output_a_on_air: false,
      output_b_on_air: false,
      protection_enabled: true,
      program_scene_name: 'Live',
      channel_a_event_id: '',
      channel_b_event_id: '',
    },
    telemetry: {
      disk_free_gb: 120.5,
      disk_total_gb: 500,
      estimated_remaining_minutes: 250,
      gpu_load_percent: 32,
      buffer_warning: false,
    },
    cameras: [],
  };
}

function makeEvents(): ReplayEvent[] {
  return [
    {
      event_id: 'ev-1',
      session_id: 'sess-1',
      bank_index: 1,
      title: 'Top Corner Goal',
      in_pts_ns: 2_000_000_000,
      out_pts_ns: 7_000_000_000,
      duration_sec: 5.0,
      in_timecode: '00:00:02:00',
      out_timecode: '00:00:07:00',
      angles_mask: 0x0f,
      angles: [1, 2, 3, 4],
      tags: ['goal'],
      starred: true,
      played: false,
      pinned: true,
      on_air: false,
      thumbnail_path: '',
      created_at_ms: 1,
      updated_at_ms: 1,
    },
  ];
}

function makeMockApi(): ReplayApiClient {
  const ev = makeEvents()[0];
  return {
    setPin: vi.fn(),
    getPin: vi.fn(() => ''),
    getState: vi.fn(async () => makeState()),
    startRecording: vi.fn(async () => {}),
    stopRecording: vi.fn(async () => {}),
    setActiveBank: vi.fn(async () => {}),
    markIn: vi.fn(async () => {}),
    markOut: vi.fn(async () => ev),
    quickMark: vi.fn(async () => ev),
    channelTransport: vi.fn(async () => {}),
    setChannelSpeed: vi.fn(async () => {}),
    setChannelAngle: vi.fn(async () => {}),
    listEvents: vi.fn(async () => [ev]),
    playEvent: vi.fn(async () => {}),
    patchEvent: vi.fn(async () => ev),
    deleteEvent: vi.fn(async () => {}),
    exportEvent: vi.fn(async () => ({ ok: true })),
    restoreDirtySession: vi.fn(async () => ({ ok: true, restored_events: 1 })),
    connectWebSocket: vi.fn(() => ({ send: vi.fn(), close: vi.fn() })),
  };
}

describe('OBS Pro Replay Three-View Web UI', () => {
  it('OperatorView renders 20 Event Banks, scrub bar, Live/Position toggle, and Play On-Air/Delete controls', () => {
    const api = makeMockApi();
    render(
      <OperatorView
        api={api}
        state={makeState()}
        events={makeEvents()}
        previewFrame={null}
        previewCameraId={1}
        onSelectPreviewCamera={vi.fn()}
        onNotify={vi.fn()}
        onRefreshEvents={vi.fn(async () => {})}
      />,
    );

    const tabs = screen.getAllByRole('tab');
    expect(tabs).toHaveLength(20);
    expect(screen.getByTestId('zoomable-scrub-bar')).toBeInTheDocument();
    const markModeGroup = screen.getByRole('group', { name: 'Mark Source Mode' });
    expect(within(markModeGroup).getByText('LIVE')).toBeInTheDocument();
    expect(within(markModeGroup).getByText('POSITION BAR')).toBeInTheDocument();
    expect(screen.getByText('Play On-Air')).toBeInTheDocument();
    expect(screen.getByText('Delete')).toBeInTheDocument();

    fireEvent.click(screen.getByText('-10s'));
    expect(api.quickMark).toHaveBeenCalledWith(
      expect.objectContaining({ duration_sec: 10, source: 'live', bank_index: 1 }),
    );
  });

  it('LoggerView permits Quick Mark / metadata editing and strictly hides Play On-Air and Delete buttons', () => {
    const api = makeMockApi();
    render(
      <LoggerView
        api={api}
        state={makeState()}
        events={makeEvents()}
        onNotify={vi.fn()}
        onRefreshEvents={vi.fn(async () => {})}
      />,
    );

    expect(screen.getByText('Quick -5s')).toBeInTheDocument();
    expect(screen.getByText('Edit Title / Tags')).toBeInTheDocument();
    expect(screen.queryByText(/Play On-Air/i)).not.toBeInTheDocument();
    expect(screen.queryByText(/^Delete$/i)).not.toBeInTheDocument();

    fireEvent.click(screen.getByText('Quick -5s'));
    expect(api.quickMark).toHaveBeenCalledWith(
      expect.objectContaining({ duration_sec: 5, source: 'live', bank_index: 1 }),
    );
  });

  it('TouchDeckView renders large touch pads and Virtual T-Bar slow-motion fader', () => {
    const api = makeMockApi();
    render(
      <TouchDeckView
        api={api}
        state={makeState()}
        events={makeEvents()}
        onNotify={vi.fn()}
        onRefreshEvents={vi.fn(async () => {})}
      />,
    );

    expect(screen.getByTestId('virtual-tbar')).toBeInTheDocument();
    const slider = screen.getByLabelText('Virtual T-Bar Speed');
    fireEvent.change(slider, { target: { value: '0.25' } });
    expect(api.setChannelSpeed).toHaveBeenCalledWith('A', 0.25);

    fireEvent.click(screen.getByText('CAM 3'));
    expect(api.setChannelAngle).toHaveBeenCalledWith('A', 3);
  });
});
