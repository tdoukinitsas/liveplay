// =====================================================================
// types/remote.ts
// ---------------------------------------------------------------------
// The Remote pane: a raster of controls for a mixer or any other event
// connection, laid out by the operator for the screen it is used on (a
// phone in the hand, a tablet on the desk).
//
// The layout is part of the show, as `remote` on the project root, and the
// SERVER owns it: it cleans every save (server/include/liveplay/core/
// remote_controls.hpp), fires the buttons and moves the faders, so a
// phone that drops off the network mid-press can't leave half a cue sent.
// =====================================================================

export type RemoteControlKind = 'action' | 'level' | 'label';

/** One thing a button does, in order: an action on a connection, or a preset. */
export interface RemoteStep {
  connectionId: string;
  /** The plugin's action id; empty when `presetId` supplies it. */
  action: string;
  presetId?: string;
  options: Record<string, unknown>;
}

/** A control's cell on the raster: column/row of its top-left, and its span. */
export interface RemoteCell {
  x: number;
  y: number;
  w: number;
  h: number;
}

export interface RemoteControl extends RemoteCell {
  id: string;
  kind: RemoteControlKind;
  label: string;
  /** "#rrggbb"; absent = the theme's. */
  color?: string;
  /** action only: a Material Symbols name. */
  icon?: string;
  /** action only. */
  steps?: RemoteStep[];
  /** level only: which connection, which of its plugin's levels, and where. */
  connectionId?: string;
  level?: string;
  options?: Record<string, unknown>;
}

export interface RemoteLayout {
  /** How many columns the raster has, whatever the screen (2–12). */
  columns: number;
  controls: RemoteControl[];
}

/** What the server accepts (header.remoteLimits). */
export interface RemoteLimits {
  minColumns: number;
  maxColumns: number;
  maxRows: number;
  maxRowSpan: number;
  maxControls: number;
  maxSteps: number;
  maxLabelBytes: number;
}

export const DEFAULT_REMOTE_LIMITS: RemoteLimits = {
  minColumns: 2,
  maxColumns: 12,
  maxRows: 64,
  maxRowSpan: 8,
  maxControls: 256,
  maxSteps: 16,
  maxLabelBytes: 64,
};

export const emptyRemoteLayout = (): RemoteLayout => ({ columns: 4, controls: [] });

/** A fader's state as the server last heard it; either half may be unknown. */
export interface RemoteLevelValue {
  db?: number;
  muted?: boolean;
}

/**
 * doc_patch `remote_levels`. `levels` are changes, unless `full` says this is
 * every level at once (the answer to remote_watch). `offline`, when present,
 * is the whole set of connections that stopped answering, with why. `acks` are
 * the moves these levels include (utils/remoteMoves.ts).
 */
export interface RemoteLevelsPatch {
  op: 'remote_levels';
  levels?: Record<string, RemoteLevelValue>;
  offline?: Record<string, string>;
  failed?: Record<string, string>;
  acks?: Record<string, Record<string, number>>;
  full?: boolean;
}
