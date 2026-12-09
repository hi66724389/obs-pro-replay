import {
  combineRgb,
  type CompanionPresetDefinitions,
  type CompanionPresetSection,
} from '@companion-module/base';
import {
  COLOR_ANGLE_ACTIVE_BG,
  COLOR_PLAYED_DIM_BG,
  COLOR_PLAYED_DIM_FG,
  COLOR_SPEED_HIGHLIGHT_BG,
  COLOR_TALLY_GREEN,
  COLOR_TALLY_RED,
  COLOR_WHITE,
} from './feedbacks.js';
import type { ObsProReplayInstanceTypes } from './types.js';

export interface PresetBundle {
  structure: CompanionPresetSection<ObsProReplayInstanceTypes>[];
  presets: CompanionPresetDefinitions<ObsProReplayInstanceTypes>;
}

export function getPresetBundle(): PresetBundle {
  const presets: CompanionPresetDefinitions<ObsProReplayInstanceTypes> = {
    tally_a: {
      type: 'simple',
      name: 'Channel A On-Air Tally',
      style: {
        text: 'OUT A\\n$(obs-pro-replay:channel_a_camera)\\n$(obs-pro-replay:channel_a_speed)',
        size: '14',
        color: COLOR_WHITE,
        bgcolor: COLOR_TALLY_GREEN,
      },
      steps: [
        {
          down: [{ actionId: 'channel_transport', options: { channel: 'A', action: 'toggle_play_pause' } }],
          up: [],
        },
      ],
      feedbacks: [
        {
          feedbackId: 'tally_on_air',
          options: { channel: 'A', on_air_bg: COLOR_TALLY_RED, preview_bg: COLOR_TALLY_GREEN },
        },
      ],
    },
    play_selected: {
      type: 'simple',
      name: 'Play Selected Event',
      style: {
        text: 'PLAY\\n$(obs-pro-replay:selected_event_title)\\n$(obs-pro-replay:remaining_seconds)s',
        size: 'auto',
        color: COLOR_WHITE,
        bgcolor: combineRgb(30, 58, 138),
      },
      steps: [
        {
          down: [{ actionId: 'play_event', options: { target: 'selected', channel: 'A', use_stinger: true } }],
          up: [],
        },
      ],
      feedbacks: [
        {
          feedbackId: 'event_played_dim',
          options: { event_id: '' },
          style: { bgcolor: COLOR_PLAYED_DIM_BG, color: COLOR_PLAYED_DIM_FG },
        },
      ],
    },
  };

  const quickMarkIds: string[] = [];
  for (const sec of [5, 10, 15, 20]) {
    const id = `quick_mark_${sec}s`;
    quickMarkIds.push(id);
    presets[id] = {
      type: 'simple',
      name: `Quick Mark ${sec}s`,
      style: {
        text: `MARK\\n-${sec}s`,
        size: '18',
        color: COLOR_WHITE,
        bgcolor: combineRgb(180, 83, 9),
      },
      steps: [
        {
          down: [{ actionId: 'quick_mark', options: { duration_sec: sec, source: 'live', title: '' } }],
          up: [],
        },
      ],
      feedbacks: [],
    };
  }

  const speedIds: string[] = [];
  for (const [label, speed] of [
    ['25%', 0.25],
    ['33%', 0.33],
    ['50%', 0.5],
    ['75%', 0.75],
    ['100%', 1.0],
  ] as const) {
    const id = `speed_a_${Math.round(speed * 100)}`;
    speedIds.push(id);
    presets[id] = {
      type: 'simple',
      name: `Channel A Speed ${label}`,
      style: {
        text: `SPD A\\n${label}`,
        size: '14',
        color: COLOR_WHITE,
        bgcolor: combineRgb(30, 41, 59),
      },
      steps: [
        {
          down: [{ actionId: 'set_speed', options: { channel: 'A', speed } }],
          up: [],
        },
      ],
      feedbacks: [
        {
          feedbackId: 'speed_active_highlight',
          options: { channel: 'A', speed },
          style: { bgcolor: COLOR_SPEED_HIGHLIGHT_BG, color: COLOR_WHITE },
        },
      ],
    };
  }

  const angleIds: string[] = [];
  for (let cam = 1; cam <= 8; cam++) {
    const id = `angle_a_${cam}`;
    angleIds.push(id);
    presets[id] = {
      type: 'simple',
      name: `Channel A CAM${cam}`,
      style: {
        text: `OUT A\\nCAM ${cam}`,
        size: '14',
        color: COLOR_WHITE,
        bgcolor: combineRgb(15, 23, 42),
      },
      steps: [
        {
          down: [{ actionId: 'switch_angle', options: { channel: 'A', camera_id: cam } }],
          up: [],
        },
      ],
      feedbacks: [
        {
          feedbackId: 'angle_active_highlight',
          options: { channel: 'A', camera_id: cam },
          style: { bgcolor: COLOR_ANGLE_ACTIVE_BG, color: COLOR_WHITE },
        },
      ],
    };
  }

  const structure: CompanionPresetSection<ObsProReplayInstanceTypes>[] = [
    { id: 'tally_events', name: 'Tally & Events', definitions: ['tally_a', 'play_selected'] },
    { id: 'marking', name: 'Quick Marking', definitions: quickMarkIds },
    { id: 'speed', name: 'Playback Speed', definitions: speedIds },
    { id: 'angles', name: 'Camera Angles (CAM1-CAM8)', definitions: angleIds },
  ];

  return { structure, presets };
}
