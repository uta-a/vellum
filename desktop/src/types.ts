export interface MonitorInfo {
  index: number;
  deviceName: string;
  key: string;
  width: number;
  height: number;
  primary: boolean;
}

export interface EngineStats {
  running: boolean;
  connected: boolean;
  sourceFailed: boolean;
  mode: string;
  fps: number;
  kibps: number;
  rttMs: number;
  totalLatencyMs: number;
  encodeLatencyMs: number;
  idle: boolean;
}

export interface HostInfo {
  os: string;
  host: string;
}

export interface LanAddress {
  address: string;
  adapterName: string;
}

export type QualityPresetId = "text" | "balanced" | "high" | "lossless" | "custom";

export type ConnectionMode = "usb" | "wifi";

export interface AppSettings {
  selectedMonitorKeys: string[];
  videoMode: boolean;
  videoBitrateMbps: number;
  captureCursor: boolean;
  audioEnabled: boolean;
  connectionMode: ConnectionMode;
  wifiBindAddress: string;
  port: number;
  adbPath: string;
  theme: "dark" | "light";
}

export interface LogEntry {
  id: number;
  time: string;
  level: "info" | "error" | "warn";
  line: string;
}

export interface QuestConnectResult {
  serial: string;
  model: string;
  message: string;
}

export const DEFAULT_SETTINGS: AppSettings = {
  selectedMonitorKeys: [],
  videoMode: true,
  videoBitrateMbps: 50,
  captureCursor: true,
  audioEnabled: false,
  connectionMode: "usb",
  wifiBindAddress: "",
  port: 9631,
  adbPath: "",
  theme: "dark",
};

export const EMPTY_STATS: EngineStats = {
  running: false,
  connected: false,
  sourceFailed: false,
  mode: "",
  fps: 0,
  kibps: 0,
  rttMs: -1,
  totalLatencyMs: -1,
  encodeLatencyMs: -1,
  idle: false,
};
