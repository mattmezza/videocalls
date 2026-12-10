import type { CameraProcessor } from "./videocalls.mjs";

export type BackgroundOptions = { assetsUrl?: string | URL } & (
  | { mode: "blur"; strength?: "standard" | "portrait" }
  | { mode: "image"; image: Blob | string | URL }
);

export function supportsBackgroundEffects(): boolean;
export function createBackgroundProcessor(options: BackgroundOptions): CameraProcessor;
