import type {
  CompanionActionSchemaWithoutResult,
  CompanionActionSchemaWithResult,
  CompanionFeedbackSchema,
  CompanionOptionValues,
  CompanionVariableValues,
  InstanceTypes,
  JsonValue,
} from '@companion-module/base';

export type ChannelId = 'A' | 'B';
export type MarkSourceMode = 'live' | 'playhead';

export interface ModuleConfig {
  [key: string]: string | number | boolean;
  host: string;
  port: number;
  pin: string;
  authToken: string;
  reconnectIntervalMs: number;
}

export interface ObsProReplayInstanceTypes extends InstanceTypes {
  config: ModuleConfig;
  secrets: undefined;
  actions: Record<
    string,
    | CompanionActionSchemaWithoutResult<CompanionOptionValues>
    | CompanionActionSchemaWithResult<CompanionOptionValues, JsonValue>
  >;
  feedbacks: Record<string, CompanionFeedbackSchema<CompanionOptionValues>>;
  variables: CompanionVariableValues;
}

export interface CameraInfo {
  camera_id: number;
  camera_name: string;
  obs_source_name: string;
  sync_offset_ms: number;
  enabled: boolean;
}

export interface ChannelSnapshot {
  channel: ChannelId;
  channel_name?: string;
  state: 'STOPPED' | 'PAUSED' | 'PLAYING' | string;
  active_camera_id: number;
  speed: number;
  has_frame: boolean;
  current_pts_ns: number;
  current_timecode: string;
  on_air: boolean;
  active_event_id: string;
}

export interface TallyState {
  output_a_on_air: boolean;
  output_b_on_air: boolean;
  protection_enabled: boolean;
  program_scene_name: string;
  channel_a_event_id: string;
  channel_b_event_id: string;
}

export interface PendingMarkState {
  active: boolean;
  in_pts_ns: number;
  in_timecode: string;
  bank_index?: number;
  angles_mask?: number;
}

export interface BufferBoundsState {
  valid: boolean;
  earliest_pts_ns: number;
  latest_pts_ns: number;
  duration_sec: number;
}

export interface TelemetryState {
  disk_free_gb: number;
  disk_total_gb: number;
  estimated_remaining_minutes: number;
  gpu_load_percent: number;
  buffer_warning: boolean;
}

export interface ReplayState {
  engine_state: string;
  session_id: string;
  master_pts_ns: number;
  master_timecode: string;
  fps: number;
  active_bank: number;
  linked_mode: boolean;
  pending_mark: PendingMarkState;
  buffer: BufferBoundsState;
  channel_a: ChannelSnapshot;
  channel_b: ChannelSnapshot;
  tally: TallyState;
  telemetry: TelemetryState;
  cameras: CameraInfo[];
  auth_required?: boolean;
  dirty_session_available?: boolean;
}

export interface ReplayEvent {
  event_id: string;
  session_id: string;
  bank_index: number;
  title: string;
  in_pts_ns: number;
  out_pts_ns: number;
  duration_sec: number;
  in_timecode: string;
  out_timecode: string;
  angles_mask: number;
  angles: number[];
  tags: string[];
  starred: boolean;
  played: boolean;
  pinned: boolean;
  on_air: boolean;
  thumbnail_path: string;
  created_at_ms: number;
  updated_at_ms: number;
}

export type WsIncomingMessage =
  | ({ type: 'timecode_tick' } & Partial<ReplayState>)
  | { type: 'state_snapshot'; data: ReplayState }
  | { type: 'event_added'; event: ReplayEvent }
  | { type: 'event_updated'; event: ReplayEvent }
  | { type: 'event_deleted'; event_id: string }
  | { type: 'tally_changed'; tally: TallyState }
  | { type: 'buffer_warning'; level: string; message: string; disk_free_gb: number }
  | { type: 'pong' };
