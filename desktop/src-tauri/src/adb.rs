use serde::Serialize;
use std::io::Read;
use std::path::{Path, PathBuf};
use std::process::{Command, Stdio};
use std::time::{Duration, Instant};

use crate::settings::is_valid_private_ipv4_str;

const QUEST_ACTIVITY: &str = "dev.uta.vellum/android.app.NativeActivity";
const HOST_PROPERTY: &str = "debug.vellum.host";
const PORT_PROPERTY: &str = "debug.vellum.port";
const ADB_TIMEOUT: Duration = Duration::from_secs(10);

#[derive(Debug, Clone, Serialize)]
#[serde(rename_all = "camelCase")]
pub struct QuestConnectResult {
    pub serial: String,
    pub model: String,
    pub message: String,
}

fn is_adb_executable_file(path: &Path) -> bool {
    let Some(name) = path.file_name().and_then(|n| n.to_str()) else {
        return false;
    };
    #[cfg(target_os = "windows")]
    if !name.eq_ignore_ascii_case("adb.exe") {
        return false;
    }
    #[cfg(not(target_os = "windows"))]
    if name != "adb" {
        return false;
    }

    let Ok(meta) = std::fs::metadata(path) else {
        return false;
    };
    if !meta.is_file() {
        return false;
    }
    #[cfg(not(target_os = "windows"))]
    {
        use std::os::unix::fs::PermissionsExt;
        if (meta.permissions().mode() & 0o111) == 0 {
            return false;
        }
    }
    true
}

pub fn resolve_adb_path(explicit_path: &str) -> Result<PathBuf, String> {
    if !explicit_path.trim().is_empty() {
        let p = PathBuf::from(explicit_path.trim());
        if is_adb_executable_file(&p) {
            return Ok(p);
        }
        return Err(format!(
            "指定された adb 実行ファイルが不正または見つかりません: {}",
            p.display()
        ));
    }

    let bin_name = if cfg!(target_os = "windows") {
        "adb.exe"
    } else {
        "adb"
    };

    if let Some(path_var) = std::env::var_os("PATH") {
        for dir in std::env::split_paths(&path_var) {
            let candidate = dir.join(bin_name);
            if is_adb_executable_file(&candidate) {
                return Ok(candidate);
            }
        }
    }

    let mut fallbacks: Vec<PathBuf> = Vec::new();
    #[cfg(target_os = "windows")]
    {
        fallbacks.push(PathBuf::from(r"C:\ADB\adb.exe"));
        if let Some(local) = std::env::var_os("LOCALAPPDATA") {
            fallbacks.push(
                PathBuf::from(local)
                    .join("Android")
                    .join("Sdk")
                    .join("platform-tools")
                    .join("adb.exe"),
            );
        }
    }
    #[cfg(target_os = "macos")]
    {
        if let Some(home) = std::env::var_os("HOME") {
            fallbacks.push(
                PathBuf::from(home)
                    .join("Library")
                    .join("Android")
                    .join("sdk")
                    .join("platform-tools")
                    .join("adb"),
            );
        }
        fallbacks.push(PathBuf::from("/opt/homebrew/bin/adb"));
        fallbacks.push(PathBuf::from("/usr/local/bin/adb"));
    }

    for candidate in fallbacks {
        if is_adb_executable_file(&candidate) {
            return Ok(candidate);
        }
    }

    Err("adb が見つかりませんでした。詳細設定で adb のパスを指定してください".to_string())
}

pub struct ParsedDevices {
    pub ready: Vec<String>,
    pub has_unauthorized: bool,
}

pub fn parse_adb_devices_detailed(output: &str) -> ParsedDevices {
    let mut ready = Vec::new();
    let mut has_unauthorized = false;
    for line in output.lines() {
        let trimmed = line.trim();
        if trimmed.is_empty()
            || trimmed.starts_with("List of devices")
            || trimmed.starts_with('*')
        {
            continue;
        }
        let mut parts = trimmed.split_whitespace();
        let Some(serial) = parts.next() else {
            continue;
        };
        let Some(state) = parts.next() else {
            continue;
        };
        if state == "device" {
            ready.push(serial.to_string());
        } else if state == "unauthorized" {
            has_unauthorized = true;
        }
    }
    ParsedDevices {
        ready,
        has_unauthorized,
    }
}

pub fn select_quest_device(devices: &[(String, String)]) -> Result<(String, String), String> {
    let quests: Vec<&(String, String)> = devices
        .iter()
        .filter(|(_, model)| model.contains("Quest"))
        .collect();
    match quests.len() {
        0 => Err("Quest が見つかりません（USB 接続と USB デバッグ許可を確認してください）".to_string()),
        1 => Ok(quests[0].clone()),
        n => Err(format!("Quest が {n} 台接続されているため 1 台に絞れません")),
    }
}

fn run_adb(adb_path: &Path, args: &[String]) -> Result<String, String> {
    let mut cmd = Command::new(adb_path);
    cmd.args(args).stdout(Stdio::piped()).stderr(Stdio::piped());
    #[cfg(target_os = "windows")]
    {
        use std::os::windows::process::CommandExt;
        const CREATE_NO_WINDOW: u32 = 0x08000000;
        cmd.creation_flags(CREATE_NO_WINDOW);
    }

    let mut child = cmd
        .spawn()
        .map_err(|e| format!("adb の起動に失敗しました: {e}"))?;

    let stdout_pipe = child.stdout.take();
    let stderr_pipe = child.stderr.take();
    let out_handle = std::thread::spawn(move || {
        let mut buf = Vec::new();
        if let Some(mut p) = stdout_pipe {
            let _ = p.read_to_end(&mut buf);
        }
        String::from_utf8_lossy(&buf).to_string()
    });
    let err_handle = std::thread::spawn(move || {
        let mut buf = Vec::new();
        if let Some(mut p) = stderr_pipe {
            let _ = p.read_to_end(&mut buf);
        }
        String::from_utf8_lossy(&buf).to_string()
    });

    let start = Instant::now();
    let status = loop {
        match child.try_wait() {
            Ok(Some(st)) => break st,
            Ok(None) => {
                if start.elapsed() >= ADB_TIMEOUT {
                    let _ = child.kill();
                    let _ = child.wait();
                    let _ = out_handle.join();
                    let _ = err_handle.join();
                    return Err(format!("adb コマンドがタイムアウトしました ({})", args.join(" ")));
                }
                std::thread::sleep(Duration::from_millis(25));
            }
            Err(e) => {
                let _ = child.kill();
                let _ = child.wait();
                return Err(format!("adb の待機に失敗しました: {e}"));
            }
        }
    };

    let stdout = out_handle.join().unwrap_or_default();
    let stderr = err_handle.join().unwrap_or_default();
    if !status.success() {
        let detail = if !stderr.trim().is_empty() {
            stderr.trim().to_string()
        } else {
            stdout.trim().to_string()
        };
        return Err(format!("adb コマンド失敗 ({}): {}", args.join(" "), detail));
    }
    Ok(stdout)
}

fn find_single_quest(adb_path: &Path) -> Result<(String, String), String> {
    let out = run_adb(adb_path, &["devices".to_string()])?;
    let parsed = parse_adb_devices_detailed(&out);
    if parsed.ready.is_empty() {
        if parsed.has_unauthorized {
            return Err("Quest の画面で「USB デバッグを許可」を選択してください".to_string());
        }
        return Err("USB で接続された Android 機器が見つかりません".to_string());
    }
    let mut pairs = Vec::with_capacity(parsed.ready.len());
    for serial in parsed.ready {
        let args = vec![
            "-s".to_string(),
            serial.clone(),
            "shell".to_string(),
            "getprop".to_string(),
            "ro.product.model".to_string(),
        ];
        let model = run_adb(adb_path, &args)
            .map(|s| s.trim().to_string())
            .unwrap_or_default();
        pairs.push((serial, model));
    }
    select_quest_device(&pairs)
}

pub fn connect_quest_device(
    connection_mode: &str,
    wifi_host: &str,
    port: u16,
    explicit_adb_path: &str,
) -> Result<QuestConnectResult, String> {
    if port == 0 {
        return Err("ポート番号は 1〜65535 の範囲で指定してください".to_string());
    }
    let adb = resolve_adb_path(explicit_adb_path)?;
    let (serial, model) = find_single_quest(&adb)?;

    let port_spec = format!("tcp:{port}");
    if connection_mode == "usb" {
        run_adb(
            &adb,
            &[
                "-s".into(),
                serial.clone(),
                "reverse".into(),
                port_spec.clone(),
                port_spec,
            ],
        )?;
        run_adb(
            &adb,
            &[
                "-s".into(),
                serial.clone(),
                "shell".into(),
                "setprop".into(),
                HOST_PROPERTY.into(),
                "127.0.0.1".into(),
            ],
        )?;
        run_adb(
            &adb,
            &[
                "-s".into(),
                serial.clone(),
                "shell".into(),
                "setprop".into(),
                PORT_PROPERTY.into(),
                port.to_string(),
            ],
        )?;
    } else if connection_mode == "wifi" {
        if !is_valid_private_ipv4_str(wifi_host) {
            return Err("Wi-Fi 接続先のプライベート IPv4 アドレスを選択してください".to_string());
        }
        run_adb(
            &adb,
            &[
                "-s".into(),
                serial.clone(),
                "shell".into(),
                "setprop".into(),
                HOST_PROPERTY.into(),
                wifi_host.to_string(),
            ],
        )?;
        run_adb(
            &adb,
            &[
                "-s".into(),
                serial.clone(),
                "shell".into(),
                "setprop".into(),
                PORT_PROPERTY.into(),
                port.to_string(),
            ],
        )?;
    } else {
        return Err(format!("未対応の接続方式です: {connection_mode}"));
    }

    run_adb(
        &adb,
        &[
            "-s".into(),
            serial.clone(),
            "shell".into(),
            "am".into(),
            "start".into(),
            "-n".into(),
            QUEST_ACTIVITY.into(),
        ],
    )?;

    let msg = if connection_mode == "usb" {
        format!("USB (127.0.0.1:{port}) で Vellum を起動しました")
    } else {
        format!("Wi-Fi ({wifi_host}:{port}) を設定し Vellum を起動しました")
    };

    Ok(QuestConnectResult {
        serial,
        model,
        message: msg,
    })
}

pub fn disconnect_quest_device(port: u16, explicit_adb_path: &str) -> Result<String, String> {
    if port == 0 {
        return Err("ポート番号は 1〜65535 の範囲で指定してください".to_string());
    }
    let adb = resolve_adb_path(explicit_adb_path)?;
    let (serial, model) = find_single_quest(&adb)?;
    let port_spec = format!("tcp:{port}");
    run_adb(
        &adb,
        &[
            "-s".into(),
            serial,
            "reverse".into(),
            "--remove".into(),
            port_spec,
        ],
    )?;
    Ok(format!("{model} の adb reverse (tcp:{port}) を解除しました"))
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn parse_devices_filters_non_ready_and_detects_unauthorized() {
        let out = "List of devices attached\nAAA111\tdevice\nBBB222\tunauthorized\nCCC333\toffline\nDDD444\tdevice\n";
        let parsed = parse_adb_devices_detailed(out);
        assert_eq!(parsed.ready, vec!["AAA111", "DDD444"]);
        assert!(parsed.has_unauthorized);
    }

    #[test]
    fn select_quest_requires_exact_one() {
        let one = vec![
            ("A".into(), "Pixel 8".into()),
            ("B".into(), "Quest 3S".into()),
        ];
        assert_eq!(select_quest_device(&one).unwrap().0, "B");

        let none = vec![("A".into(), "Pixel 8".into())];
        assert!(select_quest_device(&none).is_err());

        let two = vec![
            ("A".into(), "Quest 3".into()),
            ("B".into(), "Quest 3S".into()),
        ];
        assert!(select_quest_device(&two).is_err());
    }

    #[test]
    fn rejects_non_adb_executable_name() {
        assert!(!is_adb_executable_file(Path::new(r"C:\Windows\System32\cmd.exe")));
        assert!(!is_adb_executable_file(Path::new("/bin/sh")));
    }
}
