import {
  InstanceBase,
  InstanceStatus,
  type CompanionStaticUpgradeScript,
  type SomeCompanionConfigField,
} from '@companion-module/base';
import { getActionDefinitions } from './actions.js';
import { ObsProReplayClient } from './client.js';
import { getConfigFields, normalizeConfig } from './config.js';
import { getFeedbackDefinitions } from './feedbacks.js';
import { getPresetBundle } from './presets.js';
import type { ModuleConfig, ObsProReplayInstanceTypes } from './types.js';
import { computeVariableValues, getVariableDefinitions } from './variables.js';

export const UpgradeScripts: CompanionStaticUpgradeScript<ModuleConfig, undefined>[] = [];

export class ObsProReplayInstance extends InstanceBase<ObsProReplayInstanceTypes> {
  private config: ModuleConfig = normalizeConfig(undefined);
  private client: ObsProReplayClient | null = null;

  constructor(internal: unknown) {
    super(internal);
  }

  async init(config: ModuleConfig, _isFirstInit: boolean, _secrets: undefined): Promise<void> {
    this.config = normalizeConfig(config);
    this.setupClient();
    this.initDefinitions();
    this.connectClient();
  }

  async destroy(): Promise<void> {
    this.client?.disconnect();
    this.client?.removeAllListeners();
    this.client = null;
  }

  async configUpdated(config: ModuleConfig, _secrets: undefined): Promise<void> {
    this.config = normalizeConfig(config);
    this.client?.disconnect();
    this.client?.updateConfig(this.config);
    this.connectClient();
  }

  getConfigFields(): SomeCompanionConfigField[] {
    return getConfigFields();
  }

  private setupClient(): void {
    this.client?.disconnect();
    this.client?.removeAllListeners();

    const client = new ObsProReplayClient(this.config);
    this.client = client;

    client.on('connected', () => {
      this.updateStatus(InstanceStatus.Ok);
      this.refreshVariablesAndFeedbacks();
    });

    client.on('disconnected', () => {
      this.updateStatus(InstanceStatus.Disconnected, 'Reconnecting to OBS Pro Replay...');
    });

    client.on('authError', (msg: string) => {
      this.updateStatus(InstanceStatus.AuthenticationFailure, msg);
    });

    client.on('socketError', (err: Error) => {
      this.log('warn', `WebSocket error: ${err.message}`);
    });

    client.on('stateUpdated', () => {
      this.refreshVariablesAndFeedbacks();
    });

    client.on('eventsUpdated', () => {
      this.refreshVariablesAndFeedbacks();
    });

    client.on('selectionChanged', () => {
      this.refreshVariablesAndFeedbacks();
    });

    client.on('tallyChanged', () => {
      this.refreshVariablesAndFeedbacks();
    });
  }

  private initDefinitions(): void {
    if (!this.client) {
      return;
    }
    this.setVariableDefinitions(getVariableDefinitions());
    this.setActionDefinitions(
      getActionDefinitions(this.client, () => {
        this.refreshVariablesAndFeedbacks();
      }),
    );
    this.setFeedbackDefinitions(getFeedbackDefinitions(this.client));
    const { structure, presets } = getPresetBundle();
    this.setPresetDefinitions(structure, presets);
    this.refreshVariablesAndFeedbacks();
  }

  private connectClient(): void {
    this.updateStatus(InstanceStatus.Connecting);
    this.client?.connect();
  }

  private refreshVariablesAndFeedbacks(): void {
    if (!this.client) {
      return;
    }
    const vars = computeVariableValues(
      this.client.getStateSnapshot(),
      this.client.getEventsSnapshot(),
      this.client.getSelectedEventId(),
    );
    this.setVariableValues(vars);
    this.checkFeedbacks(
      'tally_on_air',
      'event_played_dim',
      'speed_active_highlight',
      'angle_active_highlight',
      'recording_active',
      'linked_mode_active',
    );
  }
}

export default ObsProReplayInstance;
