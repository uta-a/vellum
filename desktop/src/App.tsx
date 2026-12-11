import { useCallback, useEffect, useMemo, useRef, useState } from "react";
import {
  ChevronDown,
  ChevronRight,
  Copy,
  Headphones,
  Moon,
  Play,
  RefreshCw,
  Settings,
  Square,
  Sun,
  Trash2,
  Usb,
  Wifi,
  X,
} from "lucide-react";
import {
  connectQuest,
  disconnectQuest,
  engineGetStats,
  engineListMonitors,
  enginePing,
  engineStart,
  engineStop,
  listLanAddresses,
  loadSettings,
  saveSettings,
  subscribeEngineEvents,
} from "./api";
import {
  DEFAULT_SETTINGS,
  EMPTY_STATS,
  type AppSettings,
  type EngineStats,
  type HostInfo,
  type LanAddress,
  type LogEntry,
  type MonitorInfo,
  type QualityPresetId,
} from "./types";

const MAX_SCREENS = 3;
const MAX_LOGS = 400;

function nowStamp(): string {
  const d = new Date();
  return d.toTimeString().slice(0, 8);
}

function detectPreset(videoMode: boolean, bitrate: number): QualityPresetId {
  if (!videoMode) return "lossless";
  if (bitrate === 60) return "text";
  if (bitrate === 50) return "balanced";
  if (bitrate === 100) return "high";
  return "custom";
}

function shortMonitorName(m: MonitorInfo): string {
  const cleaned = m.deviceName.replace(/^\\\\\.\\/, "");
  return m.primary ? `${cleaned}（主）` : cleaned;
}

function previewBoxSize(width: number, height: number): { width: number; height: number } {
  const safeW = Math.max(1, width);
  const safeH = Math.max(1, height);
  const maxW = 92;
  const maxH = 56;
  const scale = Math.min(maxW / safeW, maxH / safeH);
  return {
    width: Math.max(36, Math.round(safeW * scale)),
    height: Math.max(32, Math.round(safeH * scale)),
  };
}

export function App() {
  const [settings, setSettings] = useState<AppSettings>(DEFAULT_SETTINGS);
  const [settingsLoaded, setSettingsLoaded] = useState(false);
  const [hostInfo, setHostInfo] = useState<HostInfo>({ os: "windows", host: "" });
  const [monitors, setMonitors] = useState<MonitorInfo[]>([]);
  const [lanAddresses, setLanAddresses] = useState<LanAddress[]>([]);
  const [stats, setStats] = useState<EngineStats>(EMPTY_STATS);
  const [logs, setLogs] = useState<LogEntry[]>([]);
  const [drawerOpen, setDrawerOpen] = useState(false);
  const [settingsOpen, setSettingsOpen] = useState(false);
  const [busy, setBusy] = useState(false);
  const [questBusy, setQuestBusy] = useState(false);
  const [portDraft, setPortDraft] = useState("9631");
  const [banner, setBanner] = useState<{ kind: "error" | "info"; text: string } | null>(null);
  const logIdRef = useRef(1);
  const headerRef = useRef<HTMLElement | null>(null);
  const mainRef = useRef<HTMLElement | null>(null);
  const settingsBtnRef = useRef<HTMLButtonElement | null>(null);
  const closeSettingsBtnRef = useRef<HTMLButtonElement | null>(null);
  const wasSettingsOpenRef = useRef(false);

  const appendLog = useCallback((level: "info" | "error" | "warn", line: string) => {
    if (!line.trim()) return;
    setLogs((prev) => {
      const next = [...prev, { id: logIdRef.current++, time: nowStamp(), level, line }];
      return next.length > MAX_LOGS ? next.slice(next.length - MAX_LOGS) : next;
    });
  }, []);

  const refreshHardware = useCallback(async () => {
    try {
      const [mons, addrs] = await Promise.all([engineListMonitors(), listLanAddresses()]);
      setMonitors(mons);
      setLanAddresses(addrs);
      setSettings((prev) => {
        let nextKeys = prev.selectedMonitorKeys.filter((k) =>
          mons.some((m) => m.key === k || m.deviceName === k)
        );
        if (nextKeys.length === 0 && mons.length > 0) {
          nextKeys = [mons[0].key || mons[0].deviceName];
        }
        let nextWifi = prev.wifiBindAddress;
        if (addrs.length === 0) {
          nextWifi = "";
        } else if (!addrs.some((a) => a.address === nextWifi)) {
          nextWifi = addrs[0].address;
        }
        return { ...prev, selectedMonitorKeys: nextKeys, wifiBindAddress: nextWifi };
      });
    } catch (err) {
      appendLog("error", `モニタ一覧の取得に失敗: ${String(err)}`);
    }
  }, [appendLog]);

  useEffect(() => {
    let cancelled = false;
    let unlisten: (() => void) | undefined;
    (async () => {
      try {
        const loaded = await loadSettings();
        if (cancelled) return;
        setSettings(loaded);
        setPortDraft(String(loaded.port));
        setSettingsLoaded(true);
      } catch (err) {
        if (cancelled) return;
        appendLog("warn", `設定の読み込みに失敗（既定値を使用）: ${String(err)}`);
        setSettingsLoaded(true);
      }

      const fn = await subscribeEngineEvents({
        onReady: (info) => {
          setHostInfo(info);
          appendLog("info", `engine ready (${info.os} / ${info.host})`);
        },
        onState: (state) => {
          setStats((prev) =>
            state.running
              ? {
                  ...prev,
                  running: true,
                  connected: state.connected,
                  sourceFailed: state.sourceFailed,
                }
              : {
                  ...EMPTY_STATS,
                  sourceFailed: state.sourceFailed,
                }
          );
        },
        onStats: (nextStats) => {
          setStats(nextStats);
        },
        onLog: (entry) => {
          appendLog(entry.level, entry.line);
        },
      });
      if (cancelled) {
        fn();
        return;
      }
      unlisten = fn;

      try {
        const [ping, curStats] = await Promise.all([enginePing(), engineGetStats()]);
        if (cancelled) return;
        setHostInfo(ping);
        setStats(curStats);
      } catch (err) {
        if (cancelled) return;
        appendLog("error", `エンジンに接続できません: ${String(err)}`);
        setBanner({ kind: "error", text: `エンジン起動エラー: ${String(err)}` });
      }

      if (!cancelled) {
        await refreshHardware();
      }
    })();

    return () => {
      cancelled = true;
      unlisten?.();
    };
  }, [appendLog, refreshHardware]);

  useEffect(() => {
    document.documentElement.dataset.theme = settings.theme;
  }, [settings.theme]);

  useEffect(() => {
    if (headerRef.current) headerRef.current.inert = settingsOpen;
    if (mainRef.current) mainRef.current.inert = settingsOpen;

    if (settingsOpen) {
      wasSettingsOpenRef.current = true;
      closeSettingsBtnRef.current?.focus();
    } else if (wasSettingsOpenRef.current) {
      wasSettingsOpenRef.current = false;
      settingsBtnRef.current?.focus();
    }

    if (!settingsOpen) return;
    const onKeyDown = (e: KeyboardEvent) => {
      if (e.key === "Escape") {
        setSettingsOpen(false);
      }
    };
    window.addEventListener("keydown", onKeyDown);
    return () => window.removeEventListener("keydown", onKeyDown);
  }, [settingsOpen]);

  useEffect(() => {
    if (!settingsLoaded) return;
    const timer = window.setTimeout(() => {
      saveSettings(settings).catch((err) => appendLog("warn", `設定の保存に失敗: ${String(err)}`));
    }, 250);
    return () => window.clearTimeout(timer);
  }, [settings, settingsLoaded, appendLog]);

  const selectedMonitorIndices = useMemo(() => {
    const out: number[] = [];
    for (const key of settings.selectedMonitorKeys) {
      const found = monitors.find((m) => m.key === key || m.deviceName === key);
      if (found && !out.includes(found.index)) {
        out.push(found.index);
      }
    }
    if (out.length === 0 && monitors.length > 0) {
      out.push(monitors[0].index);
    }
    return out;
  }, [monitors, settings.selectedMonitorKeys]);

  const toggleMonitor = (m: MonitorInfo) => {
    const id = m.key || m.deviceName;
    const exists = settings.selectedMonitorKeys.includes(id);
    if (!exists && settings.selectedMonitorKeys.length >= MAX_SCREENS) {
      setBanner({ kind: "info", text: `同時に配信できる画面は最大 ${MAX_SCREENS} 枚です` });
      return;
    }
    setSettings((prev) => {
      const has = prev.selectedMonitorKeys.includes(id);
      if (has) {
        if (prev.selectedMonitorKeys.length === 1) return prev;
        return {
          ...prev,
          selectedMonitorKeys: prev.selectedMonitorKeys.filter((k) => k !== id),
        };
      }
      if (prev.selectedMonitorKeys.length >= MAX_SCREENS) return prev;
      return {
        ...prev,
        selectedMonitorKeys: [...prev.selectedMonitorKeys, id],
      };
    });
  };

  const applyPreset = (preset: QualityPresetId) => {
    if (preset === "lossless") {
      setSettings((p) => ({ ...p, videoMode: false }));
    } else if (preset === "text") {
      setSettings((p) => ({ ...p, videoMode: true, videoBitrateMbps: 60 }));
    } else if (preset === "balanced") {
      setSettings((p) => ({ ...p, videoMode: true, videoBitrateMbps: 50 }));
    } else if (preset === "high") {
      setSettings((p) => ({ ...p, videoMode: true, videoBitrateMbps: 100 }));
    }
  };

  const handleStartStop = async () => {
    setBanner(null);
    setBusy(true);
    try {
      if (stats.running) {
        await engineStop();
        setStats(EMPTY_STATS);
      } else {
        const bindAddress =
          settings.connectionMode === "usb"
            ? "127.0.0.1"
            : settings.wifiBindAddress || lanAddresses[0]?.address || "";
        if (settings.connectionMode === "wifi" && !bindAddress) {
          throw new Error("Wi-Fi 待ち受けに使えるプライベート IPv4 アドレスが見つかりません");
        }
        await engineStart({
          monitors: selectedMonitorIndices,
          videoMode: settings.videoMode,
          bitrateMbps: settings.videoBitrateMbps,
          bindAddress,
          port: settings.port,
          captureCursor: settings.captureCursor,
          audioEnabled: settings.audioEnabled,
        });
      }
    } catch (err) {
      const msg = String(err);
      setBanner({ kind: "error", text: msg });
      appendLog("error", msg);
    } finally {
      setBusy(false);
    }
  };

  const handleQuestConnect = async () => {
    setBanner(null);
    setQuestBusy(true);
    try {
      const wifiHost = settings.wifiBindAddress || lanAddresses[0]?.address || "";
      const res = await connectQuest(
        settings.connectionMode,
        wifiHost,
        settings.port,
        settings.adbPath
      );
      setBanner({ kind: "info", text: `${res.model}: ${res.message}` });
      appendLog("info", `Quest接続: ${res.model} (${res.serial}) - ${res.message}`);
    } catch (err) {
      const msg = String(err);
      setBanner({ kind: "error", text: msg });
      appendLog("error", `Quest接続エラー: ${msg}`);
    } finally {
      setQuestBusy(false);
    }
  };

  const handleQuestDisconnect = async () => {
    setQuestBusy(true);
    try {
      const msg = await disconnectQuest(settings.port, settings.adbPath);
      appendLog("info", msg);
      setBanner({ kind: "info", text: msg });
    } catch (err) {
      appendLog("warn", String(err));
    } finally {
      setQuestBusy(false);
    }
  };

  const copyDiagnostics = async () => {
    const header = [
      `Vellum Diagnostics`,
      `Host: ${hostInfo.host} (${hostInfo.os})`,
      `State: running=${stats.running} connected=${stats.connected} mode=${stats.mode}`,
      `Metrics: fps=${stats.fps.toFixed(1)} lat=${stats.totalLatencyMs.toFixed(1)}ms rtt=${stats.rttMs.toFixed(1)}ms`,
      `---`,
    ].join("\n");
    const body = logs.map((l) => `[${l.time}] [${l.level}] ${l.line}`).join("\n");
    try {
      await navigator.clipboard.writeText(`${header}\n${body}`);
      setBanner({ kind: "info", text: "診断情報をクリップボードにコピーしました" });
    } catch (err) {
      setBanner({ kind: "error", text: `クリップボードへのコピーに失敗しました: ${String(err)}` });
    }
  };

  const activePreset = detectPreset(settings.videoMode, settings.videoBitrateMbps);
  const statusKind = stats.sourceFailed
    ? "error"
    : stats.connected
      ? "connected"
      : stats.running
        ? "waiting"
        : "idle";

  const statusHeading =
    statusKind === "connected"
      ? "Quest 3S に接続中"
      : statusKind === "waiting"
        ? "Quest の接続を待機中"
        : statusKind === "error"
          ? "画面ソースエラー"
          : "待機中";

  const statusSub =
    statusKind === "connected"
      ? `${selectedMonitorIndices.length} 画面を配信中 (${stats.mode === "video" ? "HEVC" : "可逆"})`
      : statusKind === "waiting"
        ? settings.connectionMode === "usb"
          ? `USB (127.0.0.1:${settings.port}) で待ち受け中`
          : `LAN 探索応答中 (${settings.wifiBindAddress || "LAN"}:${settings.port})`
        : "配信を開始すると Quest 3S から接続できます";

  const mbps = (stats.kibps * 8) / 1024;

  return (
    <div className="app-shell">
      <header className="topbar" ref={headerRef}>
        <div className="brand">
          <div className="brand-mark" aria-hidden="true">
            <svg width="20" height="20" viewBox="0 0 24 24" fill="none" aria-hidden="true">
              <path
                d="M3.5 7.5C8.5 5.2 15.5 5.2 20.5 7.5V16.5C15.5 14.4 8.5 14.4 3.5 16.5V7.5Z"
                stroke="currentColor"
                strokeWidth="1.8"
                strokeLinejoin="round"
              />
              <path
                d="M7.5 11.2H16.5"
                stroke="var(--color-accent)"
                strokeWidth="1.8"
                strokeLinecap="round"
              />
            </svg>
          </div>
          <span className="brand-name">Vellum</span>
          <span className="host-meta">
            {hostInfo.os === "macos" ? "macOS" : "Windows"}
            {hostInfo.host ? ` / ${hostInfo.host}` : ""}
          </span>
        </div>

        <div className="topbar-actions">
          <button
            type="button"
            className="icon-btn"
            aria-label="テーマを切り替え"
            title="テーマを切り替え"
            onClick={() =>
              setSettings((p) => ({ ...p, theme: p.theme === "dark" ? "light" : "dark" }))
            }
          >
            {settings.theme === "dark" ? (
              <Sun size={15} aria-hidden="true" />
            ) : (
              <Moon size={15} aria-hidden="true" />
            )}
          </button>
          <button
            ref={settingsBtnRef}
            type="button"
            className="icon-btn"
            aria-label="詳細設定"
            title="詳細設定"
            onClick={() => setSettingsOpen(true)}
          >
            <Settings size={15} aria-hidden="true" />
          </button>
        </div>
      </header>

      <main className="main-body" ref={mainRef}>
        {/* 1. Connection Stage */}
        <section className="stage">
          <div className="stage-top">
            <div className="status-group">
              <span className={`status-dot ${statusKind}`} aria-hidden="true" />
              <div>
                <h1 className="status-heading">{statusHeading}</h1>
                <p className="status-sub">{statusSub}</p>
              </div>
            </div>
            <span className={`transport-tag ${stats.connected ? "active" : ""}`}>
              {settings.connectionMode === "usb" ? "USB" : "Wi-Fi"}
            </span>
          </div>

          <div className="action-row">
            <button
              type="button"
              className={`btn-primary ${stats.running ? "stop" : ""}`}
              disabled={busy || monitors.length === 0}
              onClick={handleStartStop}
            >
              {stats.running ? (
                <Square size={14} aria-hidden="true" />
              ) : (
                <Play size={14} aria-hidden="true" />
              )}
              {stats.running ? "配信を停止" : "配信を開始"}
            </button>
            <button
              type="button"
              className="btn-line"
              disabled={questBusy}
              onClick={handleQuestConnect}
              title="adb 経由で Quest 3S の Vellum を起動して接続"
            >
              Quest 起動
            </button>
          </div>

          {stats.running && (
            <div className="telemetry-strip ticks" role="status" aria-live="polite">
              <div className="metric-cell">
                <span className="metric-label">FPS</span>
                <span className="metric-value num">
                  {stats.connected ? stats.fps.toFixed(0) : "-"}
                </span>
              </div>
              <div className="metric-cell">
                <span className="metric-label">遅延</span>
                <span className="metric-value num">
                  {stats.totalLatencyMs >= 0 ? (
                    <>
                      {stats.totalLatencyMs.toFixed(1)}
                      <span className="metric-unit">ms</span>
                    </>
                  ) : (
                    "-"
                  )}
                </span>
              </div>
              <div className="metric-cell">
                <span className="metric-label">帯域</span>
                <span className="metric-value num">
                  {stats.connected ? (
                    <>
                      {mbps.toFixed(1)}
                      <span className="metric-unit">Mbps</span>
                    </>
                  ) : (
                    "-"
                  )}
                </span>
              </div>
              <div className="metric-cell">
                <span className="metric-label">RTT</span>
                <span className="metric-value num">
                  {stats.rttMs >= 0 ? (
                    <>
                      {stats.rttMs.toFixed(1)}
                      <span className="metric-unit">ms</span>
                    </>
                  ) : (
                    "-"
                  )}
                </span>
              </div>
            </div>
          )}

          {banner && (
            <div className={`notice-banner ${banner.kind}`} role="status">
              <span>{banner.text}</span>
              <button
                type="button"
                className="icon-btn"
                onClick={() => setBanner(null)}
                aria-label="閉じる"
              >
                <X size={13} aria-hidden="true" />
              </button>
            </div>
          )}
        </section>

        {/* 2. Spatial Display Stage + Ruled Display List */}
        <section className="section">
          <div className="section-header">
            <h2 className="section-title">配信するディスプレイ</h2>
            <div className="section-aside">
              <span className="section-meta num">
                {selectedMonitorIndices.length} / {MAX_SCREENS}
              </span>
              <button
                type="button"
                className="icon-btn"
                onClick={refreshHardware}
                aria-label="モニタを再検出"
                title="モニタを再検出"
              >
                <RefreshCw size={13} aria-hidden="true" />
              </button>
            </div>
          </div>

          <div className="monitor-stage ticks">
            {monitors.length === 0 ? (
              <span className="stage-empty">ディスプレイを検出できません</span>
            ) : (
              monitors.map((m) => {
                const id = m.key || m.deviceName;
                const order = settings.selectedMonitorKeys.indexOf(id);
                const selected = order >= 0;
                const box = previewBoxSize(m.width, m.height);
                return (
                  <button
                    key={id}
                    type="button"
                    tabIndex={-1}
                    className={`monitor-outline ${selected ? "selected" : ""}`}
                    style={{ width: box.width, height: box.height }}
                    onClick={() => toggleMonitor(m)}
                    disabled={stats.running}
                    aria-pressed={selected}
                    title={
                      stats.running
                        ? "配信停止後にディスプレイ構成を変更できます"
                        : `${m.deviceName} (${m.width}×${m.height})`
                    }
                  >
                    <span className="monitor-order">{selected ? order + 1 : "-"}</span>
                    <span className="monitor-ratio">
                      {m.width >= m.height ? "横" : "縦"}
                    </span>
                  </button>
                );
              })
            )}
          </div>

          {monitors.length > 0 && (
            <div className="ruled-list">
              {monitors.map((m) => {
                const id = m.key || m.deviceName;
                const order = settings.selectedMonitorKeys.indexOf(id);
                const selected = order >= 0;
                return (
                  <button
                    key={`row-${id}`}
                    type="button"
                    className={`monitor-row ${selected ? "selected" : ""}`}
                    onClick={() => toggleMonitor(m)}
                    disabled={stats.running}
                    aria-pressed={selected}
                  >
                    <span className="monitor-row-left">
                      <span className="row-indicator">{selected ? order + 1 : "-"}</span>
                      <span className="monitor-row-name">{shortMonitorName(m)}</span>
                    </span>
                    <span className="monitor-row-res">
                      {m.width}×{m.height}
                    </span>
                  </button>
                );
              })}
            </div>
          )}
        </section>

        {/* 3. Quality, Transport & Audio */}
        <section className="section">
          <div className="section-header">
            <h2 className="section-title">画質プリセット</h2>
            <span className="section-meta num">
              {settings.videoMode ? `HEVC ${settings.videoBitrateMbps} Mbps` : "LZ4 可逆"}
            </span>
          </div>

          <div className="segmented">
            {(
              [
                ["text", "文字重視"],
                ["balanced", "バランス"],
                ["high", "高画質"],
                ["lossless", "可逆"],
              ] as const
            ).map(([id, label]) => (
              <button
                key={id}
                type="button"
                className={`seg-btn ${activePreset === id ? "active" : ""}`}
                aria-pressed={activePreset === id}
                onClick={() => applyPreset(id)}
                disabled={stats.running}
              >
                {label}
              </button>
            ))}
          </div>

          <div className="control-row">
            <div className="control-label">
              <span className="control-title">接続経路</span>
              <span className="control-desc">USB は低遅延・高帯域、Wi-Fi は LAN 自動探索対応</span>
            </div>
          </div>

          <div className="segmented two-col">
            <button
              type="button"
              className={`seg-btn ${settings.connectionMode === "usb" ? "active" : ""}`}
              aria-pressed={settings.connectionMode === "usb"}
              onClick={() => setSettings((p) => ({ ...p, connectionMode: "usb" }))}
              disabled={stats.running}
            >
              <Usb size={13} aria-hidden="true" />
              USB
            </button>
            <button
              type="button"
              className={`seg-btn ${settings.connectionMode === "wifi" ? "active" : ""}`}
              aria-pressed={settings.connectionMode === "wifi"}
              onClick={() => setSettings((p) => ({ ...p, connectionMode: "wifi" }))}
              disabled={stats.running}
            >
              <Wifi size={13} aria-hidden="true" />
              Wi-Fi
            </button>
          </div>

          {settings.connectionMode === "wifi" && (
            <select
              className="field-select"
              aria-label="Wi-Fi 待ち受けアドレス"
              value={settings.wifiBindAddress}
              disabled={stats.running}
              onChange={(e) => setSettings((p) => ({ ...p, wifiBindAddress: e.target.value }))}
            >
              {lanAddresses.length === 0 && (
                <option value="">プライベート IPv4 アドレスが見つかりません</option>
              )}
              {lanAddresses.map((a) => (
                <option key={a.address} value={a.address}>
                  {a.address} ({a.adapterName})
                </option>
              ))}
            </select>
          )}

          <div className="control-row">
            <div className="control-label">
              <span className="control-title">
                <Headphones size={13} aria-hidden="true" />
                音声転送（PC / Quest）
              </span>
              <span className="control-desc">システム音声を 48kHz 低遅延で Quest へ送信</span>
            </div>
            <button
              type="button"
              role="switch"
              aria-label="音声転送の切り替え"
              aria-checked={settings.audioEnabled}
              className={`switch ${settings.audioEnabled ? "on" : ""}`}
              onClick={() => setSettings((p) => ({ ...p, audioEnabled: !p.audioEnabled }))}
              disabled={stats.running}
            >
              <span className="switch-knob" />
            </button>
          </div>
        </section>

        {/* 4. Diagnostics Disclosure */}
        <section className="drawer-section">
          <button
            type="button"
            className="drawer-toggle"
            aria-expanded={drawerOpen}
            onClick={() => setDrawerOpen((v) => !v)}
          >
            <span className="drawer-label">
              {drawerOpen ? (
                <ChevronDown size={14} aria-hidden="true" />
              ) : (
                <ChevronRight size={14} aria-hidden="true" />
              )}
              診断・ログ
            </span>
            <span className="section-meta num">
              {stats.encodeLatencyMs >= 0
                ? `enc ${stats.encodeLatencyMs.toFixed(1)} ms`
                : `${logs.length} 件`}
            </span>
          </button>

          {drawerOpen && (
            <div className="drawer-body">
              <div className="log-console">
                {logs.length === 0 ? (
                  <div className="log-time">ログはまだありません</div>
                ) : (
                  logs.map((entry) => (
                    <div key={entry.id} className={`log-line ${entry.level}`}>
                      <span className="log-time">{entry.time}</span>
                      <span>{entry.line}</span>
                    </div>
                  ))
                )}
              </div>
              <div className="drawer-actions">
                <button
                  type="button"
                  className="text-btn"
                  onClick={handleQuestDisconnect}
                  disabled={questBusy}
                >
                  adb reverse 解除
                </button>
                <button type="button" className="text-btn" onClick={() => setLogs([])}>
                  <Trash2 size={12} aria-hidden="true" />
                  消去
                </button>
                <button type="button" className="text-btn" onClick={copyDiagnostics}>
                  <Copy size={12} aria-hidden="true" />
                  診断をコピー
                </button>
              </div>
            </div>
          )}
        </section>
      </main>

      {/* Settings Slide-Over */}
      {settingsOpen && (
        <div className="settings-overlay" role="dialog" aria-modal="true" aria-label="詳細設定">
          <div className="topbar">
            <h2 className="brand-name">詳細設定</h2>
            <button
              ref={closeSettingsBtnRef}
              type="button"
              className="icon-btn"
              onClick={() => setSettingsOpen(false)}
              aria-label="閉じる"
            >
              <X size={16} aria-hidden="true" />
            </button>
          </div>

          <div className="settings-body">
            <div className="field-group">
              <label className="field-label" htmlFor="bitrate-range">
                カスタムビットレート（HEVC）
              </label>
              <div className="range-row">
                <input
                  id="bitrate-range"
                  className="range-input"
                  type="range"
                  min={10}
                  max={250}
                  step={5}
                  disabled={stats.running}
                  value={settings.videoBitrateMbps}
                  onChange={(e) =>
                    setSettings((p) => ({
                      ...p,
                      videoMode: true,
                      videoBitrateMbps: Number(e.target.value),
                    }))
                  }
                />
                <span className="range-value num">{settings.videoBitrateMbps} Mbps</span>
              </div>
            </div>

            <div className="control-row bare">
              <div className="control-label">
                <span className="control-title">マウスカーソルを含める</span>
                <span className="control-desc">
                  オフにすると画面キャプチャにカーソルを描き込みません
                </span>
              </div>
              <button
                type="button"
                role="switch"
                aria-label="マウスカーソルを含める"
                aria-checked={settings.captureCursor}
                className={`switch ${settings.captureCursor ? "on" : ""}`}
                disabled={stats.running}
                onClick={() => setSettings((p) => ({ ...p, captureCursor: !p.captureCursor }))}
              >
                <span className="switch-knob" />
              </button>
            </div>

            <div className="field-group">
              <label className="field-label" htmlFor="port-input">
                QVDP ポート番号
              </label>
              <input
                id="port-input"
                className="field-input"
                type="text"
                inputMode="numeric"
                disabled={stats.running}
                value={portDraft}
                onChange={(e) => setPortDraft(e.target.value.replace(/[^0-9]/g, ""))}
                onBlur={() => {
                  const parsed = Number.parseInt(portDraft, 10);
                  const clamped = Number.isFinite(parsed)
                    ? Math.max(1, Math.min(65535, parsed))
                    : 9631;
                  setPortDraft(String(clamped));
                  setSettings((p) => ({ ...p, port: clamped }));
                }}
              />
            </div>

            <div className="field-group">
              <label className="field-label" htmlFor="adb-input">
                adb 実行ファイル（空なら自動検出）
              </label>
              <input
                id="adb-input"
                className="field-input"
                type="text"
                placeholder={hostInfo.os === "macos" ? "/opt/homebrew/bin/adb" : "C:\\ADB\\adb.exe"}
                value={settings.adbPath}
                onChange={(e) => setSettings((p) => ({ ...p, adbPath: e.target.value }))}
              />
            </div>
          </div>
        </div>
      )}
    </div>
  );
}
