export interface JoinCredentials {
  signalingUrl: string;
  token: string;
  iceServers?: RTCIceServer[];
  generation?: number;
}

export interface Options {
  getJoinCredentials(input: { callId: string; signal: AbortSignal }): Promise<JoinCredentials>;
}

export interface CaptureOptions {
  microphone?: boolean | MediaTrackConstraints;
  camera?: boolean | MediaTrackConstraints;
}

export type CameraProcessor = (
  input: MediaStreamTrack,
  context: { signal: AbortSignal; onError(error: Error): void }
) => MediaStreamTrack | Promise<MediaStreamTrack>;

export interface JoinOptions extends CaptureOptions {
  callId: string;
  stream?: MediaStream;
  cameraProcessor?: CameraProcessor | null;
  iceTransportPolicy?: RTCIceTransportPolicy;
}

export interface Capabilities {
  secureContext: boolean;
  webrtc: boolean;
  capture: boolean;
  screenCapture: boolean;
  cameraPolicy: boolean | null;
  microphonePolicy: boolean | null;
  displayPolicy: boolean | null;
}

export type Status = "connecting" | "connected" | "reconnecting" | "failed" | "left";

export interface Participant {
  id: string;
  audio: boolean;
  camera: boolean;
  screen: boolean;
  connected: boolean;
}

export interface Tile {
  participantId: string;
  height: number;
  pinned?: boolean;
}

export interface Subscription {
  mid: string;
  kind: "audio" | "camera" | "screen";
  participantId: string | null;
}

export interface Diagnostics {
  state: Status;
  ice?: RTCIceConnectionState;
  reconnects: number;
  firstConnectMs?: number;
  media: Record<string, string | number>[];
  candidatePair: { local?: string; remote?: string; protocol?: string; rtt?: number } | null;
}

export interface RoomEvents {
  status: CustomEvent<Status>;
  participants: Event;
  "participant-joined": CustomEvent<Participant>;
  "participant-left": CustomEvent<Participant>;
  "participant-updated": CustomEvent<Participant>;
  track: CustomEvent<Subscription & { track: MediaStreamTrack | null }>;
  "tracks-cleared": Event;
  "local-track": Event;
  speaker: CustomEvent<string | null>;
  screen: CustomEvent<boolean>;
  devices: Event;
  generation: CustomEvent<number>;
  error: CustomEvent<Error & { code?: string }>;
  capability: CustomEvent<string>;
}

export interface Room extends EventTarget {
  readonly callId: string;
  readonly status: Status;
  readonly participants: ReadonlyMap<string, Participant>;
  readonly subscriptions: ReadonlyMap<string, Subscription>;
  readonly remoteTracks: ReadonlyMap<string, MediaStreamTrack>;
  readonly localStream: MediaStream;
  readonly speaker: string | null;
  readonly generation: number;
  readonly permissions: number;
  addEventListener<K extends keyof RoomEvents>(
    type: K, listener: (event: RoomEvents[K]) => void, options?: boolean | AddEventListenerOptions
  ): void;
  addEventListener(type: string, listener: EventListenerOrEventListenerObject | null, options?: boolean | AddEventListenerOptions): void;
  setMicrophone(enabled: boolean, deviceId?: string): Promise<void>;
  setCamera(enabled: boolean, deviceId?: string): Promise<void>;
  setCameraProcessor(processor: CameraProcessor | null): Promise<void>;
  startScreenShare(options?: { mode?: "detail" | "motion" }): Promise<void>;
  stopScreenShare(): Promise<void>;
  setVisibleTiles(tiles: Tile[], options?: { hidden?: boolean }): void;
  diagnostics(): Promise<Diagnostics>;
  leave(): void;
}

export function preflight(): Capabilities;
export function preview(options?: CaptureOptions): Promise<MediaStream>;
export function mount(container: Element, options: { room: Room }): () => void;
export function createVideocalls(options: Options): {
  preflight: typeof preflight;
  preview: typeof preview;
  mount: typeof mount;
  join(options: JoinOptions): Promise<Room>;
};
