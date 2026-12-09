import { combineRgb, type CompanionFeedbackDefinitions } from '@companion-module/base';
import type { ObsProReplayClient } from './client.js';
import { resolveSelectedEvent } from './variables.js';

export const COLOR_TALLY_RED = combineRgb(220, 38, 38);
export const COLOR_TALLY_GREEN = combineRgb(22, 163, 74);
export const COLOR_PLAYED_DIM_BG = combineRgb(51, 65, 85);
export const COLOR_PLAYED_DIM_FG = combineRgb(148, 163, 184);
export const COLOR_SPEED_HIGHLIGHT_BG = combineRgb(217, 119, 6);
export const COLOR_ANGLE_ACTIVE_BG = combineRgb(37, 99, 235);
export const COLOR_LINKED_BG = combineRgb(8, 145, 178);
export const COLOR_WHITE = combineRgb(255, 255, 255);

export function getFeedbackDefinitions(client: ObsProReplayClient): CompanionFeedbackDefinitions {
  return {
    tally_on_air: {
      type: 'advanced',
      name: 'Tally Indicator (Red ON-AIR / Green Preview)',
      description: 'Lights button Red when Replay Channel is ON-AIR in OBS Program, or Green when Preview/Ready',
      affectedProperties: ['bgcolor', 'color'],
      options: [
        {
          type: 'dropdown',
          id: 'channel',
          label: 'Channel',
          default: 'A',
          choices: [
            { id: 'A', label: 'Channel A' },
            { id: 'B', label: 'Channel B' },
            { id: 'ANY', label: 'Either A or B' },
          ],
        },
        {
          type: 'colorpicker',
          id: 'on_air_bg',
          label: 'ON-AIR Background Color',
          default: COLOR_TALLY_RED,
        },
        {
          type: 'colorpicker',
          id: 'preview_bg',
          label: 'Preview/Ready Background Color',
          default: COLOR_TALLY_GREEN,
        },
      ],
      callback: (feedback) => {
        const state = client.getStateSnapshot();
        const ch = String(feedback.options.channel ?? 'A');
        const onAirA = Boolean(state?.tally?.output_a_on_air || state?.channel_a?.on_air);
        const onAirB = Boolean(state?.tally?.output_b_on_air || state?.channel_b?.on_air);

        let isOnAir = false;
        if (ch === 'B') {
          isOnAir = onAirB;
        } else if (ch === 'ANY') {
          isOnAir = onAirA || onAirB;
        } else {
          isOnAir = onAirA;
        }

        const onAirBg = Number(feedback.options.on_air_bg ?? COLOR_TALLY_RED);
        const previewBg = Number(feedback.options.preview_bg ?? COLOR_TALLY_GREEN);

        return {
          bgcolor: isOnAir ? onAirBg : previewBg,
          color: COLOR_WHITE,
        };
      },
    },

    event_played_dim: {
      type: 'boolean',
      name: 'Event Played (Dimmed Gray)',
      description: 'Dims the button when the selected or specified replay clip has already been played on air',
      defaultStyle: {
        bgcolor: COLOR_PLAYED_DIM_BG,
        color: COLOR_PLAYED_DIM_FG,
      },
      options: [
        {
          type: 'textinput',
          id: 'event_id',
          label: 'Event ID (leave blank to track currently selected event)',
          default: '',
        },
      ],
      callback: (feedback) => {
        const state = client.getStateSnapshot();
        const events = client.getEventsSnapshot();
        const requestedId = String(feedback.options.event_id ?? '').trim();
        const ev = requestedId
          ? events.find((e) => e.event_id === requestedId) ?? null
          : resolveSelectedEvent(state, events, client.getSelectedEventId());
        return Boolean(ev?.played);
      },
    },

    speed_active_highlight: {
      type: 'boolean',
      name: 'Playback Speed Active Highlight',
      description: 'Highlights button when channel playback speed matches the target speed preset',
      defaultStyle: {
        bgcolor: COLOR_SPEED_HIGHLIGHT_BG,
        color: COLOR_WHITE,
      },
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
          label: 'Target Speed',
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
      callback: (feedback) => {
        const state = client.getStateSnapshot();
        if (!state) {
          return false;
        }
        const ch = String(feedback.options.channel ?? 'A');
        const currentSpeed = ch === 'B' ? state.channel_b.speed : state.channel_a.speed;
        const target = Number(feedback.options.speed ?? 1.0);
        return Math.abs(currentSpeed - target) <= 0.02;
      },
    },

    angle_active_highlight: {
      type: 'boolean',
      name: 'Active Camera Angle Highlight',
      description: 'Highlights button when the chosen camera angle (1-8) is active on the channel',
      defaultStyle: {
        bgcolor: COLOR_ANGLE_ACTIVE_BG,
        color: COLOR_WHITE,
      },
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
      callback: (feedback) => {
        const state = client.getStateSnapshot();
        if (!state) {
          return false;
        }
        const ch = String(feedback.options.channel ?? 'A');
        const activeCam = ch === 'B' ? state.channel_b.active_camera_id : state.channel_a.active_camera_id;
        return activeCam === Number(feedback.options.camera_id ?? 1);
      },
    },

    recording_active: {
      type: 'boolean',
      name: 'Recording Active',
      description: 'Highlights button when the replay ring buffer is actively recording',
      defaultStyle: {
        bgcolor: COLOR_TALLY_RED,
        color: COLOR_WHITE,
      },
      options: [],
      callback: () => {
        const state = client.getStateSnapshot();
        return state?.engine_state === 'RECORDING';
      },
    },

    linked_mode_active: {
      type: 'boolean',
      name: 'A/B Linked Mode Active',
      description: 'Highlights button when Channel A and Channel B transport are linked',
      defaultStyle: {
        bgcolor: COLOR_LINKED_BG,
        color: COLOR_WHITE,
      },
      options: [],
      callback: () => Boolean(client.getStateSnapshot()?.linked_mode),
    },
  };
}
