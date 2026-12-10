use serde::{Deserialize, Serialize};
use std::collections::HashSet;
use std::fs;
use std::net::{IpAddr, Ipv4Addr};
use std::path::PathBuf;

#[derive(Debug, Clone, Serialize, Deserialize, PartialEq)]
#[serde(default, rename_all = "camelCase")]
pub struct AppSettings {
    pub selected_monitor_keys: Vec<String>,
    pub video_mode: bool,
    pub video_bitrate_mbps: u32,
    pub capture_cursor: bool,
    pub audio_enabled: bool,
    pub connection_mode: String, // "usb" | "wifi"
    pub wifi_bind_address: String,
    pub port: u16,
    pub adb_path: String,
    pub theme: String, // "dark" | "light"
}

impl Default for AppSettings {
    fn default() -> Self {
        Self {
            selected_monitor_keys: Vec::new(),
            video_mode: true,
            video_bitrate_mbps: 50,
            capture_cursor: true,
            audio_enabled: false,
            connection_mode: "usb".to_string(),
            wifi_bind_address: String::new(),
            port: 9631,
            adb_path: String::new(),
            theme: "dark".to_string(),
        }
    }
}

#[derive(Debug, Clone, Serialize, Deserialize)]
#[serde(rename_all = "camelCase")]
pub struct LanAddress {
    pub address: String,
    pub adapter_name: String,
}

pub fn is_private_ipv4(ip: Ipv4Addr) -> bool {
    let o = ip.octets();
    o[0] == 10
        || (o[0] == 172 && (16..=31).contains(&o[1]))
        || (o[0] == 192 && o[1] == 168)
}

pub fn is_valid_private_ipv4_str(text: &str) -> bool {
    text.parse::<Ipv4Addr>().map(is_private_ipv4).unwrap_or(false)
}

fn is_virtual_adapter_name(name: &str) -> bool {
    let lower = name.to_ascii_lowercase();
    lower.contains("vethernet")
        || lower.contains("wsl")
        || lower.contains("docker")
        || lower.contains("vmnet")
        || lower.contains("vboxnet")
        || lower.contains("virtualbox")
        || lower.contains("vmware")
        || lower.contains("hyper-v")
        || lower.starts_with("utun")
        || lower.starts_with("br-")
        || lower.starts_with("tailscale")
}

pub fn list_private_lan_addresses() -> Vec<LanAddress> {
    let mut seen = HashSet::new();
    let mut out = Vec::new();
    let Ok(ifaces) = if_addrs::get_if_addrs() else {
        return out;
    };
    for iface in ifaces {
        if let IpAddr::V4(v4) = iface.ip() {
            if is_private_ipv4(v4) {
                let addr_str = v4.to_string();
                if seen.insert(addr_str.clone()) {
                    out.push(LanAddress {
                        address: addr_str,
                        adapter_name: iface.name,
                    });
                }
            }
        }
    }
    // 物理 NIC（Wi-Fi / Ethernet）を優先し、WSL2 / Docker / VM 仮想アダプタは後ろへ回す
    out.sort_by_key(|a| is_virtual_adapter_name(&a.adapter_name));
    out
}

pub fn settings_file_path() -> Option<PathBuf> {
    #[cfg(target_os = "windows")]
    {
        let appdata = std::env::var_os("APPDATA")?;
        Some(PathBuf::from(appdata).join("vellum").join("settings.v2.json"))
    }
    #[cfg(target_os = "macos")]
    {
        let home = std::env::var_os("HOME")?;
        Some(
            PathBuf::from(home)
                .join("Library")
                .join("Application Support")
                .join("vellum")
                .join("settings.v2.json"),
        )
    }
    #[cfg(not(any(target_os = "windows", target_os = "macos")))]
    {
        let home = std::env::var_os("HOME")?;
        Some(PathBuf::from(home).join(".config").join("vellum").join("settings.v2.json"))
    }
}

pub fn sanitize_settings(mut s: AppSettings) -> AppSettings {
    s.video_bitrate_mbps = s.video_bitrate_mbps.clamp(1, 500);
    if s.port == 0 {
        s.port = 9631;
    }
    if s.connection_mode != "usb" && s.connection_mode != "wifi" {
        s.connection_mode = "usb".to_string();
    }
    if !s.wifi_bind_address.is_empty() && !is_valid_private_ipv4_str(&s.wifi_bind_address) {
        s.wifi_bind_address.clear();
    }
    if s.theme != "dark" && s.theme != "light" {
        s.theme = "dark".to_string();
    }
    if s.selected_monitor_keys.len() > 3 {
        s.selected_monitor_keys.truncate(3);
    }
    s
}

pub fn load_settings_from_disk() -> AppSettings {
    let Some(path) = settings_file_path() else {
        return AppSettings::default();
    };
    let Ok(text) = fs::read_to_string(path) else {
        return AppSettings::default();
    };
    match serde_json::from_str::<AppSettings>(&text) {
        Ok(parsed) => sanitize_settings(parsed),
        Err(_) => AppSettings::default(),
    }
}

pub fn save_settings_to_disk(settings: &AppSettings) -> Result<(), String> {
    let Some(path) = settings_file_path() else {
        return Err("could not resolve settings directory".to_string());
    };
    if let Some(parent) = path.parent() {
        fs::create_dir_all(parent).map_err(|e| format!("failed to create settings dir: {e}"))?;
    }
    let clean = sanitize_settings(settings.clone());
    let json = serde_json::to_string_pretty(&clean)
        .map_err(|e| format!("failed to serialize settings: {e}"))?;
    // 一時ファイルへ書いてから rename してクラッシュ時の破損を防ぐ
    let tmp = path.with_extension("json.tmp");
    fs::write(&tmp, json).map_err(|e| format!("failed to write temp settings: {e}"))?;
    fs::rename(&tmp, &path).map_err(|e| {
        let _ = fs::remove_file(&tmp);
        format!("failed to replace settings file: {e}")
    })
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn private_ipv4_validation() {
        assert!(is_valid_private_ipv4_str("10.0.0.1"));
        assert!(is_valid_private_ipv4_str("172.16.0.1"));
        assert!(is_valid_private_ipv4_str("172.31.255.254"));
        assert!(is_valid_private_ipv4_str("192.168.1.10"));
        assert!(!is_valid_private_ipv4_str("127.0.0.1"));
        assert!(!is_valid_private_ipv4_str("8.8.8.8"));
        assert!(!is_valid_private_ipv4_str("172.32.0.1"));
        assert!(!is_valid_private_ipv4_str("not-an-ip"));
    }

    #[test]
    fn sanitize_enforces_bounds() {
        let dirty = AppSettings {
            selected_monitor_keys: vec!["a".into(), "b".into(), "c".into(), "d".into()],
            video_mode: true,
            video_bitrate_mbps: 9999,
            capture_cursor: true,
            audio_enabled: false,
            connection_mode: "bogus".into(),
            wifi_bind_address: "8.8.8.8".into(),
            port: 0,
            adb_path: String::new(),
            theme: "neon".into(),
        };
        let clean = sanitize_settings(dirty);
        assert_eq!(clean.selected_monitor_keys.len(), 3);
        assert_eq!(clean.video_bitrate_mbps, 500);
        assert_eq!(clean.connection_mode, "usb");
        assert!(clean.wifi_bind_address.is_empty());
        assert_eq!(clean.port, 9631);
        assert_eq!(clean.theme, "dark");
    }

    #[test]
    fn partial_json_uses_defaults() {
        let parsed: AppSettings = serde_json::from_str(r#"{"videoBitrateMbps":80}"#).unwrap();
        assert_eq!(parsed.video_bitrate_mbps, 80);
        assert_eq!(parsed.port, 9631);
        assert_eq!(parsed.theme, "dark");
    }
}
