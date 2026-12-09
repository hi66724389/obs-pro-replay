import type { CompanionVariableDefinitions, CompanionVariableValues } from '@companion-module/base';
import type { ReplayEvent, ReplayState } from './types.js';

export function getVariableDefinitions(): CompanionVariableDefinitions {
  return {
    engine_state: { name: 'Engine State (IDLE / ARMED / RECORDING / DRAINING)' },
    master_timecode: { name: 'Master Clock SMPTE Timecode' },
    active_bank: { name: 'Active Event Bank (1-20)' },
    linked_mode: { name: 'A/B Linked Mode (true/false)' },
    channel_a_speed: { name: 'Channel A Playback Speed (%)' },
    channel_b_speed: { name: 'Channel B Playback Speed (%)' },
    channel_a_speed_raw: { name: 'Channel A Playback Speed (decimal)' },
    channel_b_speed_raw: { name: 'Channel B Playback Speed (decimal)' },
    channel_a_camera: { name: 'Channel A Active Camera (CAM1-CAM8)' },
    channel_b_camera: { name: 'Channel B Active Camera (CAM1-CAM8)' },
    channel_a_state: { name: 'Channel A Transport State' },
    channel_b_state: { name: 'Channel B Transport State' },
    channel_a_timecode: { name: 'Channel A Playhead Timecode' },
    channel_b_timecode: { name: 'Channel B Playhead Timecode' },
    channel_a_on_air: { name: 'Channel A On-Air Tally (true/false)' },
    channel_b_on_air: { name: 'Channel B On-Air Tally (true/false)' },
    on_air: { name: 'Any Replay Channel On-Air (true/false)' },
    selected_event_id: { name: 'Selected Event ID' },
    selected_event_title: { name: 'Selected Event Title' },
    selected_event_played: { name: 'Selected Event Played Flag (true/false)' },
    remaining_seconds: { name: 'Active / Selected Clip Remaining Seconds' },
    buffer_duration_sec: { name: 'Available Ring Buffer Duration (seconds)' },
    disk_free_gb: { name: 'Buffer Disk Free Space (GB)' },
    estimated_remaining_minutes: { name: 'Estimated Remaining Recording Time (min)' },
  };
}

function formatSpeedPercent(speed: number): string {
  return `${Math.round(speed * 100)}%`;
}

function formatCameraLabel(cameraId: number): string {
  return `CAM${cameraId}`;
}

export function resolveSelectedEvent(
  state: ReplayState | null,
  events: ReplayEvent[],
  selectedEventId: string,
): ReplayEvent | null {
  if (selectedEventId) {
    const found = events.find((e) => e.event_id === selectedEventId);
    if (found) {
      return found;
    }
  }
  const activeId = state?.channel_a?.active_event_id || state?.tally?.channel_a_event_id || '';
  if (activeId) {
    const found = events.find((e) => e.event_id === activeId);
    if (found) {
      return found;
    }
  }
  return events.length > 0 ? events[events.length - 1] : null;
}

export function computeRemainingSeconds(
  state: ReplayState | null,
  events: ReplayEvent[],
  selectedEventId: string,
): number {
  const activeEventId = state?.channel_a?.active_event_id || selectedEventId;
  const targetEvent =
    events.find((e) => e.event_id === activeEventId) ?? resolveSelectedEvent(state, events, selectedEventId);

  if (!targetEvent) {
    return 0;
  }

  const chA = state?.channel_a;
  if (chA && chA.has_frame && chA.current_pts_ns >= targetEvent.in_pts_ns && chA.current_pts_ns <= targetEvent.out_pts_ns) {
    const remainingPtsSec = Math.max(0, (targetEvent.out_pts_ns - chA.current_pts_ns) / 1_000_000_000);
    const speed = chA.speed > 0 ? chA.speed : 1.0;
    return remainingPtsSec / speed;
  }

  return Math.max(0, targetEvent.duration_sec);
}

export function computeVariableValues(
  state: ReplayState | null,
  events: ReplayEvent[],
  selectedEventId: string,
): CompanionVariableValues {
  const selectedEv = resolveSelectedEvent(state, events, selectedEventId);
  const remainingSec = computeRemainingSeconds(state, events, selectedEventId);

  const chA = state?.channel_a;
  const chB = state?.channel_b;
  const onAirA = Boolean(state?.tally?.output_a_on_air || chA?.on_air);
  const onAirB = Boolean(state?.tally?.output_b_on_air || chB?.on_air);

  return {
    engine_state: state?.engine_state ?? 'IDLE',
    master_timecode: state?.master_timecode ?? '00:00:00:00',
    active_bank: state?.active_bank ?? 1,
    linked_mode: state?.linked_mode ? 'true' : 'false',
    channel_a_speed: formatSpeedPercent(chA?.speed ?? 1.0),
    channel_b_speed: formatSpeedPercent(chB?.speed ?? 1.0),
    channel_a_speed_raw: (chA?.speed ?? 1.0).toFixed(2),
    channel_b_speed_raw: (chB?.speed ?? 1.0).toFixed(2),
    channel_a_camera: formatCameraLabel(chA?.active_camera_id ?? 1),
    channel_b_camera: formatCameraLabel(chB?.active_camera_id ?? 2),
    channel_a_state: chA?.state ?? 'STOPPED',
    channel_b_state: chB?.state ?? 'STOPPED',
    channel_a_timecode: chA?.current_timecode ?? '00:00:00:00',
    channel_b_timecode: chB?.current_timecode ?? '00:00:00:00',
    channel_a_on_air: onAirA ? 'true' : 'false',
    channel_b_on_air: onAirB ? 'true' : 'false',
    on_air: onAirA || onAirB ? 'true' : 'false',
    selected_event_id: selectedEv?.event_id ?? '',
    selected_event_title: selectedEv?.title ?? 'No Event',
    selected_event_played: selectedEv?.played ? 'true' : 'false',
    remaining_seconds: remainingSec.toFixed(1),
    buffer_duration_sec: (state?.buffer?.duration_sec ?? 0).toFixed(1),
    disk_free_gb: (state?.telemetry?.disk_free_gb ?? 0).toFixed(1),
    estimated_remaining_minutes: (state?.telemetry?.estimated_remaining_minutes ?? 0).toFixed(0),
  };
}
