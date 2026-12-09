import type { CompanionActionDefinitions } from '@companion-module/base';
import type { ObsProReplayClient } from './client.js';
import type { ChannelId, MarkSourceMode } from './types.js';
import { resolveSelectedEvent } from './variables.js';

function asChannel(val: unknown): ChannelId {
  return String(val ?? 'A').toUpperCase() === 'B' ? 'B' : 'A';
}

function asMarkSource(val: unknown): MarkSourceMode {
  return String(val ?? 'live').toLowerCase() === 'playhead' ? 'playhead' : 'live';
}

export function getActionDefinitions(
  client: ObsProReplayClient,
  onUiRefresh?: () => void,
): CompanionActionDefinitions {
  return {
    recording_toggle: {
      name: 'Recording: Start / Stop Toggle',
      options: [],
      callback: async () => {
        const st = client.getStateSnapshot()?.engine_state ?? 'IDLE';
        if (st === 'RECORDING') {
          await client.stopRecording();
        } else {
          await client.startRecording();
        }
      },
    },

    recording_start: {
      name: 'Recording: Start Buffer',
      options: [],
      callback: async () => {
        await client.startRecording();
      },
    },

    recording_stop: {
      name: 'Recording: Stop Buffer',
      options: [],
      callback: async () => {
        await client.stopRecording();
      },
    },

    mark_in: {
      name: 'Mark: Mark In',
      options: [
        {
          type: 'dropdown',
          id: 'source',
          label: 'Mark Source',
          default: 'live',
          choices: [
            { id: 'live', label: 'Live Edge' },
            { id: 'playhead', label: 'Playhead Position' },
          ],
        },
      ],
      callback: async (action) => {
        await client.markIn(asMarkSource(action.options.source));
      },
    },

    mark_out: {
      name: 'Mark: Mark Out (Create Event)',
      options: [
        {
          type: 'dropdown',
          id: 'source',
          label: 'Mark Source',
          default: 'live',
          choices: [
            { id: 'live', label: 'Live Edge' },
            { id: 'playhead', label: 'Playhead Position' },
          ],
        },
        {
          type: 'textinput',
          id: 'title',
          label: 'Optional Event Title',
          default: '',
        },
      ],
      callback: async (action) => {
        const title = String(action.options.title ?? '').trim();
        await client.markOut(asMarkSource(action.options.source), title || undefined);
      },
    },

    quick_mark: {
      name: 'Mark: Quick Mark (5 / 10 / 15 / 20s)',
      options: [
        {
          type: 'number',
          id: 'duration_sec',
          label: 'Duration (seconds)',
          min: 1,
          max: 300,
          default: 10,
        },
        {
          type: 'dropdown',
          id: 'source',
          label: 'Mark Source',
          default: 'live',
          choices: [
            { id: 'live', label: 'Live Edge' },
            { id: 'playhead', label: 'Playhead Position' },
          ],
        },
        {
          type: 'textinput',
          id: 'title',
          label: 'Optional Title',
          default: '',
        },
      ],
      callback: async (action) => {
        const durationSec = Math.max(1, Number(action.options.duration_sec ?? 10));
        const title = String(action.options.title ?? '').trim();
        await client.quickMark(durationSec, asMarkSource(action.options.source), title || undefined);
      },
    },

    channel_transport: {
      name: 'Transport: Play / Pause / Stop / Rollback / Step / Live',
      options: [
        {
          type: 'dropdown',
          id: 'channel',
          label: 'Channel',
          default: 'A',
          choices: [
            { id: 'A', label: 'Channel A' },
            { id: 'B', label: 'Channel B' },
          ],
        },
        {
          type: 'dropdown',
          id: 'action',
          label: 'Transport Action',
          default: 'play',
          choices: [
            { id: 'play', label: 'Play' },
            { id: 'pause', label: 'Pause' },
            { id: 'toggle_play_pause', label: 'Play / Pause Toggle' },
            { id: 'stop', label: 'Stop' },
            { id: 'rollback', label: 'Rollback (-N seconds)' },
            { id: 'step', label: 'Frame Step (+/- frames)' },
            { id: 'goto_live', label: 'Jump to Live' },
          ],
        },
        {
          type: 'number',
          id: 'seconds',
          label: 'Rollback Seconds (for Rollback)',
          min: 1,
          max: 300,
          default: 5,
        },
        {
          type: 'number',
          id: 'delta',
          label: 'Frame Delta (for Frame Step)',
          min: -120,
          max: 120,
          default: 1,
        },
      ],
      callback: async (action) => {
        const ch = asChannel(action.options.channel);
        const rawAct = String(action.options.action ?? 'play');

        if (rawAct === 'toggle_play_pause') {
          const st = client.getStateSnapshot();
          const curState = ch === 'B' ? st?.channel_b?.state : st?.channel_a?.state;
          await client.channelTransport(ch, { action: curState === 'PLAYING' ? 'pause' : 'play' });
          return;
        }

        if (rawAct === 'rollback') {
          await client.channelTransport(ch, {
            action: 'rollback',
            seconds: Number(action.options.seconds ?? 5),
            from_live_edge: true,
            auto_play: true,
          });
          return;
        }

        if (rawAct === 'step') {
          await client.channelTransport(ch, {
            action: 'step',
            delta: Number(action.options.delta ?? 1),
          });
          return;
        }

        if (rawAct === 'play' || rawAct === 'pause' || rawAct === 'stop' || rawAct === 'goto_live') {
          await client.channelTransport(ch, { action: rawAct });
        }
      },
    },

    toggle_linked_mode: {
      name: 'Transport: Toggle A/B Linked Mode',
      options: [],
      callback: async () => {
        const next = !Boolean(client.getStateSnapshot()?.linked_mode);
        await client.channelTransport('A', { action: 'linked', linked: next });
      },
    },

    set_speed: {
      name: 'Speed: Set Channel Playback Speed',
      options: [
        {
          type: 'dropdown',
          id: 'channel',
          label: 'Channel',
          default: 'A',
          choices: [
            { id: 'A', label: 'Channel A' },
            { id: 'B', label: 'Channel B' },
          ],
        },
        {
          type: 'dropdown',
          id: 'speed',
          label: 'Speed',
          default: 0.5,
          choices: [
            { id: 0.25, label: '25% (0.25x)' },
            { id: 0.33, label: '33% (0.33x)' },
            { id: 0.5, label: '50% (0.50x)' },
            { id: 0.75, label: '75% (0.75x)' },
            { id: 1.0, label: '100% (1.00x)' },
          ],
        },
      ],
      callback: async (action) => {
        const ch = asChannel(action.options.channel);
        const speed = Number(action.options.speed ?? 1.0);
        await client.setSpeed(ch, speed);
      },
    },

    switch_angle: {
      name: 'Camera: Switch Channel Angle (CAM1-CAM8)',
      options: [
        {
          type: 'dropdown',
          id: 'channel',
          label: 'Channel',
          default: 'A',
          choices: [
            { id: 'A', label: 'Channel A' },
            { id: 'B', label: 'Channel B' },
          ],
        },
        {
          type: 'number',
          id: 'camera_id',
          label: 'Camera ID (1-8)',
          min: 1,
          max: 8,
          default: 1,
        },
      ],
      callback: async (action) => {
        const ch = asChannel(action.options.channel);
        const cam = Math.min(8, Math.max(1, Math.round(Number(action.options.camera_id ?? 1))));
        await client.switchAngle(ch, cam);
      },
    },

    play_event: {
      name: 'Events: Play Event (Selected / Last / Specific ID)',
      options: [
        {
          type: 'dropdown',
          id: 'target',
          label: 'Target Event',
          default: 'selected',
          choices: [
            { id: 'selected', label: 'Selected Event' },
            { id: 'last', label: 'Last Event' },
            { id: 'id', label: 'Specific Event ID' },
          ],
        },
        {
          type: 'textinput',
          id: 'event_id',
          label: 'Specific Event ID (when target is Specific Event ID)',
          default: '',
        },
        {
          type: 'dropdown',
          id: 'channel',
          label: 'Channel',
          default: 'A',
          choices: [
            { id: 'A', label: 'Channel A' },
            { id: 'B', label: 'Channel B' },
          ],
        },
        {
          type: 'checkbox',
          id: 'use_stinger',
          label: 'Trigger Intro Stinger Transition',
          default: false,
        },
      ],
      callback: async (action) => {
        const target = String(action.options.target ?? 'selected');
        const ch = asChannel(action.options.channel);
        const useStinger = Boolean(action.options.use_stinger);
        const events = client.getEventsSnapshot();

        let eventId = '';
        if (target === 'id') {
          eventId = String(action.options.event_id ?? '').trim();
        } else if (target === 'last') {
          eventId = events.length > 0 ? events[events.length - 1].event_id : '';
        } else {
          const ev = resolveSelectedEvent(client.getStateSnapshot(), events, client.getSelectedEventId());
          eventId = ev?.event_id ?? '';
        }

        if (!eventId) {
          return;
        }
        await client.playEvent(eventId, { channel: ch, use_stinger: useStinger });
      },
    },

    select_event_step: {
      name: 'Events: Select Next / Previous Event',
      options: [
        {
          type: 'dropdown',
          id: 'direction',
          label: 'Direction',
          default: 'next',
          choices: [
            { id: 'next', label: 'Next Event' },
            { id: 'prev', label: 'Previous Event' },
          ],
        },
      ],
      callback: async (action) => {
        const delta = String(action.options.direction ?? 'next') === 'prev' ? -1 : 1;
        client.stepSelectedEvent(delta);
        onUiRefresh?.();
      },
    },

    set_bank: {
      name: 'Banks: Select Active Event Bank (1-20)',
      options: [
        {
          type: 'number',
          id: 'bank',
          label: 'Bank Number (1-20)',
          min: 1,
          max: 20,
          default: 1,
        },
      ],
      callback: async (action) => {
        const bank = Math.min(20, Math.max(1, Math.round(Number(action.options.bank ?? 1))));
        await client.setActiveBank(bank);
      },
    },
  };
}
