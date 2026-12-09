import { EventEmitter } from 'node:events';
import { describe, expect, it, vi } from 'vitest';
import { getActionDefinitions } from '../src/actions.js';
import { ObsProReplayClient, ReplayApiError, type MinimalWebSocket } from '../src/client.js';
import { normalizeConfig } from '../src/config.js';
import {
  COLOR_TALLY_GREEN,
  COLOR_TALLY_RED,
  getFeedbackDefinitions,
} from '../src/feedbacks.js';
import { getPresetBundle } from '../src/presets.js';
import type { ReplayEvent, ReplayState } from '../src/types.js';
import { computeVariableValues, getVariableDefinitions } from '../src/variables.js';

class MockWebSocket extends EventEmitter implements MinimalWebSocket {
  readyState = 1;
  sent: string[] = [];
  closed = false;

  send(data: string): void {
    this.sent.push(data);
  }

  close(): void {
    this.closed = true;
    this.readyState = 3;
  }
}

function makeSampleState(overrides: Partial<ReplayState> = {}): ReplayState {
  return {
    engine_state: 'RECORDING',
    session_id: 'sess_match_01',
    master_pts_ns: 30_000_000_000,
    master_timecode: '00:00:30:00',
    fps: 60,
    active_bank: 2,
    linked_mode: false,
    pending_mark: { active: false, in_pts_ns: 0, in_timecode: '00:00:00:00' },
    buffer: {
      valid: true,
      earliest_pts_ns: 0,
      latest_pts_ns: 120_000_000_000,
      duration_sec: 120.0,
    },
    channel_a: {
      channel: 'A',
      state: 'PLAYING',
      active_camera_id: 3,
      speed: 0.5,
      has_frame: true,
      current_pts_ns: 14_000_000_000,
      current_timecode: '00:00:14:00',
      on_air: true,
      active_event_id: 'ev_goal_1',
    },
    channel_b: {
      channel: 'B',
      state: 'PAUSED',
      active_camera_id: 2,
      speed: 0.75,
      has_frame: true,
      current_pts_ns: 10_000_000_000,
      current_timecode: '00:00:10:00',
      on_air: false,
      active_event_id: '',
    },
    tally: {
      output_a_on_air: true,
      output_b_on_air: false,
      protection_enabled: true,
      program_scene_name: 'Replay Scene',
      channel_a_event_id: 'ev_goal_1',
      channel_b_event_id: '',
    },
    telemetry: {
      disk_free_gb: 245.6,
      disk_total_gb: 1000,
      estimated_remaining_minutes: 480,
      gpu_load_percent: 38,
      buffer_warning: false,
    },
    cameras: [],
    ...overrides,
  };
}

function makeSampleEvent(overrides: Partial<ReplayEvent> = {}): ReplayEvent {
  return {
    event_id: 'ev_goal_1',
    session_id: 'sess_match_01',
    bank_index: 1,
    title: 'Team A Ace Clutch',
    in_pts_ns: 10_000_000_000,
    out_pts_ns: 18_000_000_000,
    duration_sec: 8.0,
    in_timecode: '00:00:10:00',
    out_timecode: '00:00:18:00',
    angles_mask: 0x0f,
    angles: [1, 2, 3, 4],
    tags: ['Ace'],
    starred: true,
    played: false,
    pinned: true,
    on_air: true,
    thumbnail_path: '',
    created_at_ms: 1000,
    updated_at_ms: 1000,
    ...overrides,
  };
}

describe('OBS Pro Replay Companion Module', () => {
  it('authenticates REST & WebSocket requests with LAN PIN and handles 401 auth errors', async () => {
    const calls: Array<{ url: string; method?: string; headers?: Record<string, string>; body?: string }> = [];
    const fetchFn = vi.fn(async (input: string, init?: RequestInit) => {
      calls.push({
        url: input,
        method: init?.method,
        headers: (init?.headers ?? {}) as Record<string, string>,
        body: typeof init?.body === 'string' ? init.body : undefined,
      });
      if (input.endsWith('/api/v1/state')) {
        return new Response(JSON.stringify(makeSampleState()), { status: 200 });
      }
      if (input.endsWith('/api/v1/events')) {
        return new Response(JSON.stringify({ events: [makeSampleEvent()] }), { status: 200 });
      }
      return new Response(JSON.stringify({ error: 'unauthorized', message: 'Invalid PIN' }), { status: 401 });
    });

    let wsUrlSeen = '';
    let wsHeadersSeen: Record<string, string> = {};
    const mockWs = new MockWebSocket();

    const cfg = normalizeConfig({
      host: '192.168.1.50',
      port: 8990,
      pin: '2468',
      authToken: 'secret-tok',
    });

    const client = new ObsProReplayClient(cfg, {
      fetchFn,
      wsFactory: (url, headers) => {
        wsUrlSeen = url;
        wsHeadersSeen = headers;
        return mockWs;
      },
    });

    const authErrors: string[] = [];
    client.on('authError', (m: string) => authErrors.push(m));

    client.connect();
    expect(wsUrlSeen).toBe('ws://192.168.1.50:8990/ws?pin=2468&token=secret-tok');
    expect(wsHeadersSeen['X-Replay-Pin']).toBe('2468');
    expect(wsHeadersSeen['X-Api-Token']).toBe('secret-tok');

    await client.fetchState();
    expect(calls[0].headers?.['X-Replay-Pin']).toBe('2468');
    expect(calls[0].headers?.['Authorization']).toBe('Bearer secret-tok');

    await expect(client.requestJson('POST', '/api/v1/recording/start')).rejects.toBeInstanceOf(ReplayApiError);
    expect(authErrors).toEqual(['Invalid PIN']);

    client.disconnect();
  });

  it('computes all required variables accurately (speeds, selected clip, remaining sec, camera, buffer, on_air)', () => {
    const defs = getVariableDefinitions();
    expect(defs.channel_a_speed).toBeDefined();
    expect(defs.channel_b_speed).toBeDefined();
    expect(defs.selected_event_title).toBeDefined();
    expect(defs.remaining_seconds).toBeDefined();
    expect(defs.channel_a_camera).toBeDefined();
    expect(defs.channel_b_camera).toBeDefined();
    expect(defs.buffer_duration_sec).toBeDefined();
    expect(defs.on_air).toBeDefined();

    // Event is 10s..18s, current playhead is at 14s (4s of media left), playing at 0.5x => 8.0s wall remaining
    const vars = computeVariableValues(makeSampleState(), [makeSampleEvent()], 'ev_goal_1');
    expect(vars.channel_a_speed).toBe('50%');
    expect(vars.channel_b_speed).toBe('75%');
    expect(vars.channel_a_camera).toBe('CAM3');
    expect(vars.channel_b_camera).toBe('CAM2');
    expect(vars.selected_event_title).toBe('Team A Ace Clutch');
    expect(vars.remaining_seconds).toBe('8.0');
    expect(vars.buffer_duration_sec).toBe('120.0');
    expect(vars.on_air).toBe('true');
    expect(vars.channel_a_on_air).toBe('true');
    expect(vars.channel_b_on_air).toBe('false');
  });

  it('evaluates Red/Green Tally, Played Clip Dimming, and Speed Highlight feedbacks', () => {
    const client = new ObsProReplayClient(normalizeConfig({}));
    client.handleIncomingWsMessage({ type: 'state_snapshot', data: makeSampleState() });
    client.handleIncomingWsMessage({ type: 'event_added', event: makeSampleEvent({ played: false }) });

    const feedbacks = getFeedbackDefinitions(client);
    const dummyCtx = {} as never;

    // Channel A is ON-AIR -> Red; Channel B is Preview -> Green
    const tallyFb = feedbacks.tally_on_air;
    if (!tallyFb || tallyFb.type !== 'advanced') {
      throw new Error('Expected advanced tally_on_air feedback');
    }
    const tallyA = tallyFb.callback(
      {
        id: 'fb1',
        feedbackId: 'tally_on_air',
        type: 'advanced',
        controlId: 'c1',
        options: { channel: 'A', on_air_bg: COLOR_TALLY_RED, preview_bg: COLOR_TALLY_GREEN },
        previousOptions: null,
      },
      dummyCtx,
    );
    expect(tallyA).toMatchObject({ bgcolor: COLOR_TALLY_RED });

    const tallyB = tallyFb.callback(
      {
        id: 'fb2',
        feedbackId: 'tally_on_air',
        type: 'advanced',
        controlId: 'c2',
        options: { channel: 'B', on_air_bg: COLOR_TALLY_RED, preview_bg: COLOR_TALLY_GREEN },
        previousOptions: null,
      },
      dummyCtx,
    );
    expect(tallyB).toMatchObject({ bgcolor: COLOR_TALLY_GREEN });

    // Played clip dimming starts false, flips true after event_updated with played=true
    const playedFb = feedbacks.event_played_dim;
    if (!playedFb || playedFb.type !== 'boolean') {
      throw new Error('Expected boolean event_played_dim feedback');
    }
    const playedBefore = playedFb.callback(
      {
        id: 'fb3',
        feedbackId: 'event_played_dim',
        type: 'boolean',
        controlId: 'c3',
        options: { event_id: '' },
        previousOptions: null,
      },
      dummyCtx,
    );
    expect(playedBefore).toBe(false);

    client.handleIncomingWsMessage({ type: 'event_updated', event: makeSampleEvent({ played: true }) });
    const playedAfter = playedFb.callback(
      {
        id: 'fb4',
        feedbackId: 'event_played_dim',
        type: 'boolean',
        controlId: 'c3',
        options: { event_id: '' },
        previousOptions: null,
      },
      dummyCtx,
    );
    expect(playedAfter).toBe(true);

    // Speed highlight matches 0.50x on Channel A, not 1.00x
    const speedFb = feedbacks.speed_active_highlight;
    if (!speedFb || speedFb.type !== 'boolean') {
      throw new Error('Expected boolean speed_active_highlight feedback');
    }
    const spd50 = speedFb.callback(
      {
        id: 'fb5',
        feedbackId: 'speed_active_highlight',
        type: 'boolean',
        controlId: 'c4',
        options: { channel: 'A', speed: 0.5 },
        previousOptions: null,
      },
      dummyCtx,
    );
    const spd100 = speedFb.callback(
      {
        id: 'fb6',
        feedbackId: 'speed_active_highlight',
        type: 'boolean',
        controlId: 'c5',
        options: { channel: 'A', speed: 1.0 },
        previousOptions: null,
      },
      dummyCtx,
    );
    expect(spd50).toBe(true);
    expect(spd100).toBe(false);
  });

  it('dispatches Companion actions to the expected REST endpoints', async () => {
    const requests: Array<{ url: string; method: string; body?: unknown }> = [];
    const fetchFn = vi.fn(async (input: string, init?: RequestInit) => {
      requests.push({
        url: input,
        method: init?.method ?? 'GET',
        body: typeof init?.body === 'string' ? JSON.parse(init.body) : undefined,
      });
      return new Response(JSON.stringify({ ok: true }), { status: 200 });
    });

    const client = new ObsProReplayClient(normalizeConfig({ host: '127.0.0.1', port: 8990 }), { fetchFn });
    client.handleIncomingWsMessage({ type: 'state_snapshot', data: makeSampleState() });
    client.handleIncomingWsMessage({ type: 'event_added', event: makeSampleEvent({ event_id: 'ev_1' }) });
    client.handleIncomingWsMessage({ type: 'event_added', event: makeSampleEvent({ event_id: 'ev_2' }) });

    const actions = getActionDefinitions(client);
    const dummyCtx = {} as never;

    await actions.quick_mark!.callback(
      { id: 'a1', actionId: 'quick_mark', controlId: 'c1', options: { duration_sec: 15, source: 'live', title: 'Goal' } },
      dummyCtx,
    );
    await actions.switch_angle!.callback(
      { id: 'a2', actionId: 'switch_angle', controlId: 'c2', options: { channel: 'B', camera_id: 6 } },
      dummyCtx,
    );
    await actions.set_speed!.callback(
      { id: 'a3', actionId: 'set_speed', controlId: 'c3', options: { channel: 'A', speed: 0.33 } },
      dummyCtx,
    );
    await actions.channel_transport!.callback(
      { id: 'a4', actionId: 'channel_transport', controlId: 'c4', options: { channel: 'A', action: 'rollback', seconds: 5 } },
      dummyCtx,
    );
    await actions.play_event!.callback(
      { id: 'a5', actionId: 'play_event', controlId: 'c5', options: { target: 'selected', channel: 'A', use_stinger: true } },
      dummyCtx,
    );

    expect(requests).toEqual([
      {
        url: 'http://127.0.0.1:8990/api/v1/mark/quick',
        method: 'POST',
        body: { duration_sec: 15, source: 'live', title: 'Goal' },
      },
      {
        url: 'http://127.0.0.1:8990/api/v1/channel/B/angle',
        method: 'POST',
        body: { camera_id: 6 },
      },
      {
        url: 'http://127.0.0.1:8990/api/v1/channel/A/speed',
        method: 'POST',
        body: { speed: 0.33 },
      },
      {
        url: 'http://127.0.0.1:8990/api/v1/channel/A/transport',
        method: 'POST',
        body: { action: 'rollback', seconds: 5, from_live_edge: true, auto_play: true },
      },
      {
        url: 'http://127.0.0.1:8990/api/v1/events/ev_2/play',
        method: 'POST',
        body: { channel: 'A', use_stinger: true },
      },
    ]);

    // Presets sanity check
    const { structure, presets } = getPresetBundle();
    expect(structure.length).toBeGreaterThanOrEqual(4);
    expect(presets.tally_a).toBeDefined();
    expect(presets.quick_mark_10s).toBeDefined();
    expect(presets.angle_a_8).toBeDefined();
  });

  it('handles WebSocket tally_changed, event_deleted, event selection stepping, and extra feedbacks', async () => {
    const requests: Array<{ url: string; method: string; body?: unknown }> = [];
    const fetchFn = vi.fn(async (input: string, init?: RequestInit) => {
      requests.push({
        url: input,
        method: init?.method ?? 'GET',
        body: typeof init?.body === 'string' ? JSON.parse(init.body) : undefined,
      });
      return new Response(JSON.stringify({ ok: true }), { status: 200 });
    });

    const client = new ObsProReplayClient(normalizeConfig({}), { fetchFn });
    client.handleIncomingWsMessage({ type: 'state_snapshot', data: makeSampleState({ linked_mode: true }) });
    client.handleIncomingWsMessage({ type: 'event_added', event: makeSampleEvent({ event_id: 'ev_a', title: 'First' }) });
    client.handleIncomingWsMessage({ type: 'event_added', event: makeSampleEvent({ event_id: 'ev_b', title: 'Second' }) });

    const feedbacks = getFeedbackDefinitions(client);
    const actions = getActionDefinitions(client);
    const dummyCtx = {} as never;

    // Select previous event -> wraps from ev_b to ev_a
    await actions.select_event_step!.callback(
      { id: 's1', actionId: 'select_event_step', controlId: 'c1', options: { direction: 'prev' } },
      dummyCtx,
    );
    expect(client.getSelectedEventId()).toBe('ev_a');

    // Delete ev_a via WS -> selection falls back to ev_b
    client.handleIncomingWsMessage({ type: 'event_deleted', event_id: 'ev_a' });
    expect(client.getSelectedEventId()).toBe('ev_b');

    // Tally flip via WS -> Channel A goes off-air, Channel B goes ON-AIR
    client.handleIncomingWsMessage({
      type: 'tally_changed',
      tally: {
        output_a_on_air: false,
        output_b_on_air: true,
        protection_enabled: true,
        program_scene_name: 'Replay B',
        channel_a_event_id: '',
        channel_b_event_id: 'ev_b',
      },
    });
    const vars = computeVariableValues(client.getStateSnapshot(), client.getEventsSnapshot(), client.getSelectedEventId());
    expect(vars.channel_a_on_air).toBe('false');
    expect(vars.channel_b_on_air).toBe('true');
    expect(vars.on_air).toBe('true');

    // Angle, recording, and linked mode feedbacks
    const angleFb = feedbacks.angle_active_highlight;
    const recFb = feedbacks.recording_active;
    const linkFb = feedbacks.linked_mode_active;
    if (!angleFb || angleFb.type !== 'boolean' || !recFb || recFb.type !== 'boolean' || !linkFb || linkFb.type !== 'boolean') {
      throw new Error('Expected boolean feedbacks');
    }
    expect(
      angleFb.callback(
        { id: 'f1', feedbackId: 'angle_active_highlight', type: 'boolean', controlId: 'c1', options: { channel: 'A', camera_id: 3 }, previousOptions: null },
        dummyCtx,
      ),
    ).toBe(true);
    expect(
      recFb.callback(
        { id: 'f2', feedbackId: 'recording_active', type: 'boolean', controlId: 'c2', options: {}, previousOptions: null },
        dummyCtx,
      ),
    ).toBe(true);
    expect(
      linkFb.callback(
        { id: 'f3', feedbackId: 'linked_mode_active', type: 'boolean', controlId: 'c3', options: {}, previousOptions: null },
        dummyCtx,
      ),
    ).toBe(true);

    await actions.recording_toggle!.callback({ id: 'a1', actionId: 'recording_toggle', controlId: 'c1', options: {} }, dummyCtx);
    await actions.toggle_linked_mode!.callback({ id: 'a2', actionId: 'toggle_linked_mode', controlId: 'c2', options: {} }, dummyCtx);
    await actions.set_bank!.callback({ id: 'a3', actionId: 'set_bank', controlId: 'c3', options: { bank: 5 } }, dummyCtx);

    expect(requests).toEqual([
      { url: 'http://127.0.0.1:8990/api/v1/recording/stop', method: 'POST', body: undefined },
      { url: 'http://127.0.0.1:8990/api/v1/channel/A/transport', method: 'POST', body: { action: 'linked', linked: false } },
      { url: 'http://127.0.0.1:8990/api/v1/banks/5', method: 'POST', body: undefined },
    ]);
  });
});
