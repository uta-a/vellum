use serde::{Deserialize, Serialize};
use serde_json::{json, Value};
use std::collections::HashMap;
use std::io::{BufRead, BufReader, Write};
use std::path::PathBuf;
use std::process::{Child, ChildStdin, Command, Stdio};
use std::sync::atomic::{AtomicBool, AtomicI64, AtomicU64, Ordering};
use std::sync::{mpsc, Arc, Mutex};
use std::time::Duration;
use tauri::{AppHandle, Emitter};

#[derive(Debug, Clone, Serialize, Deserialize)]
#[serde(rename_all = "camelCase")]
pub struct HostInfo {
    pub os: String,
    pub host: String,
}

#[derive(Debug, Clone, Serialize, Deserialize)]
#[serde(rename_all = "camelCase")]
pub struct MonitorInfo {
    pub index: i32,
    pub device_name: String,
    pub key: String,
    pub width: i32,
    pub height: i32,
    pub primary: bool,
}

#[derive(Debug, Clone, Serialize, Deserialize)]
#[serde(rename_all = "camelCase")]
pub struct EngineStats {
    pub running: bool,
    pub connected: bool,
    pub source_failed: bool,
    pub mode: String,
    pub fps: f64,
    pub kibps: f64,
    pub rtt_ms: f64,
    pub total_latency_ms: f64,
    pub encode_latency_ms: f64,
    pub idle: bool,
}

#[derive(Debug, Clone, Deserialize)]
#[serde(rename_all = "camelCase")]
pub struct StartSessionParams {
    pub monitors: Vec<i32>,
    pub video_mode: bool,
    pub bitrate_mbps: u32,
    pub bind_address: String,
    pub port: u16,
    pub capture_cursor: bool,
    #[serde(default)]
    pub audio_enabled: bool,
}

type PendingMap = Arc<Mutex<HashMap<i64, mpsc::Sender<Result<Value, String>>>>>;

struct RunningProcess {
    generation: u64,
    child: Child,
    stdin: ChildStdin,
    pending: PendingMap,
}

pub struct EngineClient {
    proc: Arc<Mutex<Option<RunningProcess>>>,
    next_id: AtomicI64,
    next_gen: AtomicU64,
    shutting_down: Arc<AtomicBool>,
}

impl EngineClient {
    pub fn new() -> Self {
        Self {
            proc: Arc::new(Mutex::new(None)),
            next_id: AtomicI64::new(1),
            next_gen: AtomicU64::new(1),
            shutting_down: Arc::new(AtomicBool::new(false)),
        }
    }

    pub fn resolve_server_binary() -> Result<PathBuf, String> {
        if let Ok(env_path) = std::env::var("VELLUM_SERVER_PATH") {
            let p = PathBuf::from(env_path);
            if p.is_file() {
                return Ok(p);
            }
        }

        let bin = if cfg!(target_os = "windows") {
            "vellum-server.exe"
        } else {
            "vellum-server"
        };

        let mut candidates: Vec<PathBuf> = Vec::new();
        if let Ok(exe) = std::env::current_exe() {
            if let Some(dir) = exe.parent() {
                candidates.push(dir.join(bin));
                // macOS .app バンドル内 (Contents/MacOS/../Resources/vellum-server)
                candidates.push(dir.join("..").join("Resources").join(bin));
                // dev: desktop/src-tauri/target/{debug,release}/vellum-desktop.exe
                for up in [2usize, 3, 4, 5] {
                    let mut base = dir.to_path_buf();
                    for _ in 0..up {
                        base.pop();
                    }
                    candidates.push(base.join("pc").join("build").join("Release").join(bin));
                    candidates.push(base.join("pc").join("build").join(bin));
                }
            }
        }
        if let Ok(cwd) = std::env::current_dir() {
            candidates.push(cwd.join("pc").join("build").join("Release").join(bin));
            candidates.push(cwd.join("..").join("pc").join("build").join("Release").join(bin));
            candidates.push(cwd.join("pc").join("build").join(bin));
            candidates.push(cwd.join("..").join("pc").join("build").join(bin));
        }

        for c in candidates {
            if c.is_file() {
                return Ok(c);
            }
        }

        Err(format!(
            "{bin} が見つかりませんでした。先に pc/ をビルドするか VELLUM_SERVER_PATH を設定してください"
        ))
    }

    fn ensure_started(&self, app: &AppHandle) -> Result<PendingMap, String> {
        if self.shutting_down.load(Ordering::Acquire) {
            return Err("アプリ終了処理中のためエンジンを起動できません".to_string());
        }

        let mut guard = self
            .proc
            .lock()
            .map_err(|_| "engine mutex poisoned".to_string())?;
        if let Some(ref mut rp) = *guard {
            match rp.child.try_wait() {
                Ok(None) => return Ok(Arc::clone(&rp.pending)),
                Ok(Some(_)) => {}
                Err(_) => {
                    let _ = rp.child.kill();
                    let _ = rp.child.wait();
                }
            }
        }
        *guard = None;

        let bin = Self::resolve_server_binary()?;
        let mut cmd = Command::new(&bin);
        cmd.arg("--ipc")
            .stdin(Stdio::piped())
            .stdout(Stdio::piped())
            .stderr(Stdio::piped());
        #[cfg(target_os = "windows")]
        {
            use std::os::windows::process::CommandExt;
            const CREATE_NO_WINDOW: u32 = 0x08000000;
            cmd.creation_flags(CREATE_NO_WINDOW);
        }

        let mut child = cmd
            .spawn()
            .map_err(|e| format!("{} の起動に失敗しました: {e}", bin.display()))?;
        let stdin = child
            .stdin
            .take()
            .ok_or_else(|| "engine stdin pipe unavailable".to_string())?;
        let stdout = child
            .stdout
            .take()
            .ok_or_else(|| "engine stdout pipe unavailable".to_string())?;
        let stderr = child.stderr.take();

        let generation = self.next_gen.fetch_add(1, Ordering::Relaxed);
        let pending: PendingMap = Arc::new(Mutex::new(HashMap::new()));
        *guard = Some(RunningProcess {
            generation,
            child,
            stdin,
            pending: Arc::clone(&pending),
        });
        drop(guard);

        // stderr 読み取りスレッド（起動失敗やクラッシュの理由を診断ログへ流す）
        if let Some(stderr_pipe) = stderr {
            let app_err = app.clone();
            std::thread::spawn(move || {
                let reader = BufReader::new(stderr_pipe);
                for line in reader.lines().map_while(Result::ok) {
                    if !line.trim().is_empty() {
                        let _ = app_err.emit(
                            "engine:log",
                            json!({ "level": "error", "line": line }),
                        );
                    }
                }
            });
        }

        let pending_reader = Arc::clone(&pending);
        let proc_ref = Arc::clone(&self.proc);
        let shutting_down = Arc::clone(&self.shutting_down);
        let app_handle = app.clone();
        std::thread::spawn(move || {
            let reader = BufReader::new(stdout);
            for line_res in reader.lines() {
                let Ok(line) = line_res else {
                    break;
                };
                if line.trim().is_empty() {
                    continue;
                }
                let Ok(val) = serde_json::from_str::<Value>(&line) else {
                    continue;
                };

                if let Some(event_name) = val.get("event").and_then(|v| v.as_str()) {
                    match event_name {
                        "ready" => {
                            let _ = app_handle.emit(
                                "engine:ready",
                                json!({
                                    "os": val.get("os").and_then(|v| v.as_str()).unwrap_or("unknown"),
                                    "host": val.get("host").and_then(|v| v.as_str()).unwrap_or(""),
                                }),
                            );
                        }
                        "state" => {
                            let _ = app_handle.emit(
                                "engine:state",
                                json!({
                                    "running": val.get("running").and_then(|v| v.as_bool()).unwrap_or(false),
                                    "connected": val.get("connected").and_then(|v| v.as_bool()).unwrap_or(false),
                                    "sourceFailed": val.get("sourceFailed").and_then(|v| v.as_bool()).unwrap_or(false),
                                }),
                            );
                        }
                        "stats" => {
                            if let Some(data) = val.get("data") {
                                let _ = app_handle.emit("engine:stats", data);
                            }
                        }
                        "log" => {
                            let _ = app_handle.emit(
                                "engine:log",
                                json!({
                                    "level": val.get("level").and_then(|v| v.as_str()).unwrap_or("info"),
                                    "line": val.get("line").and_then(|v| v.as_str()).unwrap_or(""),
                                }),
                            );
                        }
                        _ => {}
                    }
                    continue;
                }

                if let Some(id) = val.get("id").and_then(|v| v.as_i64()) {
                    let tx = pending_reader
                        .lock()
                        .ok()
                        .and_then(|mut map| map.remove(&id));
                    if let Some(tx) = tx {
                        let ok = val.get("ok").and_then(|v| v.as_bool()).unwrap_or(false);
                        if ok {
                            let data = val.get("data").cloned().unwrap_or(Value::Null);
                            let _ = tx.send(Ok(data));
                        } else {
                            let err = val
                                .get("error")
                                .and_then(|v| v.as_str())
                                .unwrap_or("engine error")
                                .to_string();
                            let _ = tx.send(Err(err));
                        }
                    }
                }
            }

            // この世代の待機中リクエストだけをすべてエラーで起こす（次世代には触れない）
            if let Ok(mut map) = pending_reader.lock() {
                for (_, tx) in map.drain() {
                    let _ = tx.send(Err("vellum-server プロセスが終了しました".to_string()));
                }
            }

            // 予期しない終了ならプロセスを回収し、UI の状態を安全側へ戻す
            let mut removed_current = false;
            if let Ok(mut guard) = proc_ref.lock() {
                if guard.as_ref().map(|rp| rp.generation) == Some(generation) {
                    if let Some(mut rp) = guard.take() {
                        let _ = rp.child.wait();
                    }
                    removed_current = true;
                }
            }
            if removed_current && !shutting_down.load(Ordering::Acquire) {
                let _ = app_handle.emit(
                    "engine:state",
                    json!({ "running": false, "connected": false, "sourceFailed": true }),
                );
                let _ = app_handle.emit(
                    "engine:log",
                    json!({ "level": "error", "line": "vellum-server が予期せず終了しました" }),
                );
            }
        });

        Ok(pending)
    }

    pub fn request(&self, app: &AppHandle, mut payload: Value) -> Result<Value, String> {
        let pending = self.ensure_started(app)?;
        let id = self.next_id.fetch_add(1, Ordering::Relaxed);
        if let Some(obj) = payload.as_object_mut() {
            obj.insert("id".to_string(), json!(id));
        }

        let (tx, rx) = mpsc::channel();
        {
            let mut map = pending
                .lock()
                .map_err(|_| "pending mutex poisoned".to_string())?;
            map.insert(id, tx);
        }

        let write_result = (|| -> Result<(), String> {
            let mut guard = self
                .proc
                .lock()
                .map_err(|_| "engine mutex poisoned".to_string())?;
            let rp = guard
                .as_mut()
                .ok_or_else(|| "engine is not running".to_string())?;
            let line = serde_json::to_string(&payload)
                .map_err(|e| format!("serialize ipc command failed: {e}"))?;
            writeln!(rp.stdin, "{line}")
                .and_then(|_| rp.stdin.flush())
                .map_err(|e| format!("failed to write to engine stdin: {e}"))
        })();

        if let Err(e) = write_result {
            if let Ok(mut map) = pending.lock() {
                map.remove(&id);
            }
            return Err(e);
        }

        match rx.recv_timeout(Duration::from_secs(10)) {
            Ok(res) => res,
            Err(_) => {
                if let Ok(mut map) = pending.lock() {
                    map.remove(&id);
                }
                Err("エンジン応答がタイムアウトしました".to_string())
            }
        }
    }

    pub fn shutdown(&self) {
        self.shutting_down.store(true, Ordering::Release);
        if let Ok(mut guard) = self.proc.lock() {
            if let Some(mut rp) = guard.take() {
                let id = self.next_id.fetch_add(1, Ordering::Relaxed);
                let _ = writeln!(rp.stdin, "{{\"id\":{id},\"cmd\":\"shutdown\"}}");
                let _ = rp.stdin.flush();
                drop(rp.stdin);
                for _ in 0..20 {
                    if let Ok(Some(_)) = rp.child.try_wait() {
                        return;
                    }
                    std::thread::sleep(Duration::from_millis(50));
                }
                let _ = rp.child.kill();
                let _ = rp.child.wait();
            }
        }
    }
}

impl Drop for EngineClient {
    fn drop(&mut self) {
        self.shutdown();
    }
}
