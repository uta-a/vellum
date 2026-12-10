import { useCallback, useEffect, useMemo, useRef, useState } from "react";
import {
  ChevronDown,
  ChevronRight,
  Copy,
  Headphones,
  Monitor,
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
  return m.primary ? `${cleaned} (主)` : cleaned;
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
      <header className="topbar">
        <div className="brand">
          <div className="brand-mark" aria-hidden="true">
            <svg width="20" height="20" viewBox="0 0 24 24" fill="none">
              <path
                d="M3.5 7.5C8.5 5.2 15.5 5.2 20.5 7.5V16.5C15.5 14.4 8.5 14.4 3.5 16.5V7.5Z"
                stroke="currentColor"
                strokeWidth="1.8"
                strokeLinejoin="round"
              />
              <path
                d="M7.5 11.2H16.5"
                stroke="var(--accent)"
                strokeWidth="1.8"
                strokeLinecap="round"
              />
            </svg>
          </div>
          <span className="brand-name">Vellum</span>
          <span className="host-badge">
            {hostInfo.os === "macos" ? "macOS" : "Windows"}
            {hostInfo.host ? ` / ${hostInfo.host}` : ""}
          </span>
        </div>

        <div className="topbar-actions">
          <button
            className="icon-btn"
            title="テーマを切り替え"
            onClick={() =>
              setSettings((p) => ({ ...p, theme: p.theme === "dark" ? "light" : "dark" }))
            }
          >
            {settings.theme === "dark" ? <Sun size={15} /> : <Moon size={15} />}
          </button>
          <button
            className="icon-btn"
            title="詳細設定"
            onClick={() => setSettingsOpen(true)}
          >
            <Settings size={15} />
          </button>
        </div>
      </header>

      <main className="main-body">
        {/* 1. Connection Stage */}
        <section className="stage">
          <div className="stage-top">
            <div className="status-group">
              <span className={`status-dot ${statusKind}`} />
              <div>
                <h1 className="status-heading">{statusHeading}</h1>
                <p className="status-sub">{statusSub}</p>
              </div>
            </div>
            <span className={`transport-pill ${stats.connected ? "active" : ""}`}>
              {settings.connectionMode === "usb" ? "USB" : "Wi-Fi"}
            </span>
          </div>

          <div className="action-row">
            <button
              className={`btn-primary ${stats.running ? "stop" : ""}`}
              disabled={busy || monitors.length === 0}
              onClick={handleStartStop}
            >
              {stats.running ? <Square size={14} /> : <Play size={14} />}
              {stats.running ? "配信を停止" : "配信を開始"}
            </button>
            <button
              className="btn-secondary"
              disabled={questBusy}
              onClick={handleQuestConnect}
              title="adb 経由で Quest 3S の Vellum を起動して接続"
            >
              Quest 起動
            </button>
          </div>

          {stats.running && (
            <div className="telemetry-grid">
              <div className="metric-cell">
                <span className="metric-label">FPS</span>
                <span className="metric-value">
                  {stats.connected ? stats.fps.toFixed(0) : "—"}
                </span>
              </div>
              <div className="metric-cell">
                <span className="metric-label">遅延</span>
                <span className="metric-value">
                  {stats.totalLatencyMs >= 0 ? (
                    <>
                      {stats.totalLatencyMs.toFixed(1)}
                      <span className="metric-unit">ms</span>
                    </>
                  ) : (
                    "—"
                  )}
                </span>
              </div>
              <div className="metric-cell">
                <span className="metric-label">帯域</span>
                <span className="metric-value">
                  {stats.connected ? (
                    <>
                      {mbps.toFixed(1)}
                      <span className="metric-unit">Mbps</span>
                    </>
                  ) : (
                    "—"
                  )}
                </span>
              </div>
              <div className="metric-cell">
                <span className="metric-label">RTT</span>
                <span className="metric-value">
                  {stats.rttMs >= 0 ? (
                    <>
                      {stats.rttMs.toFixed(1)}
                      <span className="metric-unit">ms</span>
                    </>
                  ) : (
                    "—"
                  )}
                </span>
              </div>
            </div>
          )}

          {banner && (
            <div className={`notice-banner ${banner.kind}`}>
              <span>{banner.text}</span>
              <button className="icon-btn" onClick={() => setBanner(null)} aria-label="閉じる">
                <X size={13} />
              </button>
            </div>
          )}
        </section>

        {/* 2. Displays */}
        <section className="section">
          <div className="section-header">
            <span className="section-title">配信するディスプレイ</span>
            <div style={{ display: "flex", alignItems: "center", gap: 6 }}>
              <span className="section-meta">
                {selectedMonitorIndices.length} / {MAX_SCREENS}
              </span>
              <button className="icon-btn" onClick={refreshHardware} title="モニタを再検出">
                <RefreshCw size={13} />
              </button>
            </div>
          </div>

          <div className="displays-grid">
            {monitors.map((m) => {
              const id = m.key || m.deviceName;
              const order = settings.selectedMonitorKeys.indexOf(id);
              const selected = order >= 0;
              return (
                <button
                  key={id}
                  className={`display-tile ${selected ? "selected" : ""}`}
                  onClick={() => toggleMonitor(m)}
                  disabled={stats.running}
                  title={
                    stats.running
                      ? "配信停止後にディスプレイ構成を変更できます"
                      : `${m.deviceName} (${m.width}x${m.height})`
                  }
                >
                  <div className="display-screen-frame">
                    <Monitor size={18} strokeWidth={1.6} />
                    {selected && <span className="order-badge">{order + 1}</span>}
                  </div>
                  <div>
                    <div className="display-name">{shortMonitorName(m)}</div>
                    <div className="display-res">
                      {m.width}×{m.height}
                    </div>
                  </div>
                </button>
              );
            })}
          </div>
        </section>

        {/* 3. Quality, Transport & Audio */}
        <section className="section">
          <div className="section-header">
            <span className="section-title">画質プリセット</span>
            <span className="section-meta">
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
                className={`seg-btn ${activePreset === id ? "active" : ""}`}
                onClick={() => applyPreset(id)}
                disabled={stats.running}
              >
                {label}
              </button>
            ))}
          </div>

          <div className="control-row">
            <div className="control-label">
              <strong>接続経路</strong>
              <span>USB は低遅延・高帯域、Wi-Fi は LAN 自動探索対応</span>
            </div>
          </div>

          <div className="segmented two-col" style={{ marginTop: 8 }}>
            <button
              className={`seg-btn ${settings.connectionMode === "usb" ? "active" : ""}`}
              onClick={() => setSettings((p) => ({ ...p, connectionMode: "usb" }))}
              disabled={stats.running}
            >
              <Usb size={13} style={{ verticalAlign: "-2px", marginRight: 5 }} />
              USB
            </button>
            <button
              className={`seg-btn ${settings.connectionMode === "wifi" ? "active" : ""}`}
              onClick={() => setSettings((p) => ({ ...p, connectionMode: "wifi" }))}
              disabled={stats.running}
            >
              <Wifi size={13} style={{ verticalAlign: "-2px", marginRight: 5 }} />
              Wi-Fi
            </button>
          </div>

          {settings.connectionMode === "wifi" && (
            <select
              className="field-select"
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
              <strong>
                <Headphones size={13} style={{ verticalAlign: "-2px", marginRight: 5 }} />
                音声転送（PC → Quest）
              </strong>
              <span>システム音声を 48kHz 低遅延で Quest へ送信</span>
            </div>
            <button
              role="switch"
              aria-checked={settings.audioEnabled}
              className={`switch ${settings.audioEnabled ? "on" : ""}`}
              onClick={() => setSettings((p) => ({ ...p, audioEnabled: !p.audioEnabled }))}
              disabled={stats.running}
            >
              <span className="switch-knob" />
            </button>
          </div>
        </section>

        {/* 4. Diagnostics Drawer */}
        <div>
          <button className="drawer-toggle" onClick={() => setDrawerOpen((v) => !v)}>
            <span style={{ display: "inline-flex", alignItems: "center", gap: 6 }}>
              {drawerOpen ? <ChevronDown size={14} /> : <ChevronRight size={14} />}
              診断・ログ
            </span>
            <span className="section-meta">
              {stats.encodeLatencyMs >= 0 ? `enc ${stats.encodeLatencyMs.toFixed(1)}ms` : `${logs.length} 件`}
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
                <button className="text-btn" onClick={handleQuestDisconnect} disabled={questBusy}>
                  adb reverse 解除
                </button>
                <button className="text-btn" onClick={() => setLogs([])}>
                  <Trash2 size={12} />
                  消去
                </button>
                <button className="text-btn" onClick={copyDiagnostics}>
                  <Copy size={12} />
                  診断をコピー
                </button>
              </div>
            </div>
          )}
        </div>
      </main>

      {/* Settings Slide-Over */}
      {settingsOpen && (
        <div className="settings-overlay">
          <div className="topbar">
            <span className="brand-name">詳細設定</span>
            <button className="icon-btn" onClick={() => setSettingsOpen(false)} aria-label="閉じる">
              <X size={16} />
            </button>
          </div>

          <div className="settings-body">
            <div className="field-group">
              <label>カスタムビットレート（HEVC）</label>
              <div className="range-row">
                <input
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
                <span className="range-value">{settings.videoBitrateMbps} Mbps</span>
              </div>
            </div>

            <div className="control-row" style={{ marginTop: 0 }}>
              <div className="control-label">
                <strong>マウスカーソルを含める</strong>
                <span>オフにすると画面キャプチャにカーソルを描き込みません</span>
              </div>
              <button
                role="switch"
                aria-checked={settings.captureCursor}
                className={`switch ${settings.captureCursor ? "on" : ""}`}
                disabled={stats.running}
                onClick={() => setSettings((p) => ({ ...p, captureCursor: !p.captureCursor }))}
              >
                <span className="switch-knob" />
              </button>
            </div>

            <div className="field-group">
              <label>QVDP TCP ポート</label>
              <input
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
              <label>adb 実行ファイル（空なら自動検出）</label>
              <input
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
