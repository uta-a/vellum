import { invoke } from "@tauri-apps/api/core";
import { listen, type UnlistenFn } from "@tauri-apps/api/event";
import {
  DEFAULT_SETTINGS,
  EMPTY_STATS,
  type AppSettings,
  type EngineStats,
  type HostInfo,
  type LanAddress,
  type MonitorInfo,
  type QuestConnectResult,
} from "./types";

declare global {
  interface Window {
    __TAURI_INTERNALS__?: unknown;
  }
}

export function isTauriRuntime(): boolean {
  return typeof window !== "undefined" && Boolean(window.__TAURI_INTERNALS__);
}

export interface StartSessionParams {
  monitors: number[];
  videoMode: boolean;
  bitrateMbps: number;
  bindAddress: string;
  port: number;
  captureCursor: boolean;
  audioEnabled: boolean;
}

export async function enginePing(): Promise<HostInfo> {
  if (!isTauriRuntime()) {
    return { os: "windows", host: "PREVIEW-PC" };
  }
  return invoke<HostInfo>("engine_ping");
}

export async function engineListMonitors(): Promise<MonitorInfo[]> {
  if (!isTauriRuntime()) {
    return [
      {
        index: 0,
        deviceName: "\\\\.\\DISPLAY1",
        key: "preview-primary",
        width: 2560,
        height: 1440,
        primary: true,
      },
      {
        index: 1,
        deviceName: "\\\\.\\DISPLAY2",
        key: "preview-virtual",
        width: 1920,
        height: 1080,
        primary: false,
      },
    ];
  }
  return invoke<MonitorInfo[]>("engine_list_monitors");
}

export async function engineStart(params: StartSessionParams): Promise<void> {
  if (!isTauriRuntime()) return;
  await invoke("engine_start", { params });
}

export async function engineStop(): Promise<void> {
  if (!isTauriRuntime()) return;
  await invoke("engine_stop");
}

export async function engineGetStats(): Promise<EngineStats> {
  if (!isTauriRuntime()) return EMPTY_STATS;
  return invoke<EngineStats>("engine_get_stats");
}

export async function listLanAddresses(): Promise<LanAddress[]> {
  if (!isTauriRuntime()) {
    return [{ address: "192.168.1.24", adapterName: "Wi-Fi" }];
  }
  return invoke<LanAddress[]>("list_lan_addresses");
}

export async function loadSettings(): Promise<AppSettings> {
  if (!isTauriRuntime()) return DEFAULT_SETTINGS;
  return invoke<AppSettings>("load_settings");
}

export async function saveSettings(settings: AppSettings): Promise<void> {
  if (!isTauriRuntime()) return;
  await invoke("save_settings", { settings });
}

export async function connectQuest(
  connectionMode: "usb" | "wifi",
  wifiHost: string,
  port: number,
  adbPath: string
): Promise<QuestConnectResult> {
  if (!isTauriRuntime()) {
    return { serial: "PREVIEW", model: "Quest 3S", message: "Connected (preview)" };
  }
  return invoke<QuestConnectResult>("connect_quest", {
    connectionMode,
    wifiHost,
    port,
    adbPath,
  });
}

export async function disconnectQuest(port: number, adbPath: string): Promise<string> {
  if (!isTauriRuntime()) return "Disconnected (preview)";
  return invoke<string>("disconnect_quest", { port, adbPath });
}

export interface EngineEventHandlers {
  onReady?: (info: HostInfo) => void;
  onState?: (state: { running: boolean; connected: boolean; sourceFailed: boolean }) => void;
  onStats?: (stats: EngineStats) => void;
  onLog?: (log: { level: "info" | "error" | "warn"; line: string }) => void;
}

export async function subscribeEngineEvents(handlers: EngineEventHandlers): Promise<UnlistenFn> {
  if (!isTauriRuntime()) {
    return () => {};
  }
  const unlisteners: UnlistenFn[] = [];
  if (handlers.onReady) {
    unlisteners.push(await listen<HostInfo>("engine:ready", (e) => handlers.onReady?.(e.payload)));
  }
  if (handlers.onState) {
    unlisteners.push(
      await listen<{ running: boolean; connected: boolean; sourceFailed: boolean }>(
        "engine:state",
        (e) => handlers.onState?.(e.payload)
      )
    );
  }
  if (handlers.onStats) {
    unlisteners.push(
      await listen<EngineStats>("engine:stats", (e) => handlers.onStats?.(e.payload))
    );
  }
  if (handlers.onLog) {
    unlisteners.push(
      await listen<{ level: "info" | "error" | "warn"; line: string }>("engine:log", (e) =>
        handlers.onLog?.(e.payload)
      )
    );
  }
  return () => {
    for (const u of unlisteners) {
      u();
    }
  };
}
