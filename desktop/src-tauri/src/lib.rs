mod adb;
mod engine;
mod settings;

use engine::{EngineClient, EngineStats, HostInfo, MonitorInfo, StartSessionParams};
use serde_json::json;
use settings::{
    is_valid_private_ipv4_str, list_private_lan_addresses, load_settings_from_disk,
    save_settings_to_disk, AppSettings, LanAddress,
};
use std::sync::Arc;
use tauri::{
    menu::{Menu, MenuItem},
    tray::{MouseButton, MouseButtonState, TrayIconBuilder, TrayIconEvent},
    AppHandle, Manager, State, WindowEvent,
};

struct AppState {
    engine: Arc<EngineClient>,
}

fn show_main_window(app: &AppHandle) {
    if let Some(w) = app.get_webview_window("main") {
        let _ = w.unminimize();
        let _ = w.show();
        let _ = w.set_focus();
    }
}

#[tauri::command]
async fn engine_ping(app: AppHandle, state: State<'_, AppState>) -> Result<HostInfo, String> {
    let engine = Arc::clone(&state.engine);
    tauri::async_runtime::spawn_blocking(move || {
        let data = engine.request(&app, json!({ "cmd": "ping" }))?;
        serde_json::from_value(data).map_err(|e| format!("invalid ping payload: {e}"))
    })
    .await
    .map_err(|e| format!("task join error: {e}"))?
}

#[tauri::command]
async fn engine_list_monitors(
    app: AppHandle,
    state: State<'_, AppState>,
) -> Result<Vec<MonitorInfo>, String> {
    let engine = Arc::clone(&state.engine);
    tauri::async_runtime::spawn_blocking(move || {
        let data = engine.request(&app, json!({ "cmd": "list_monitors" }))?;
        let monitors = data
            .get("monitors")
            .cloned()
            .unwrap_or_else(|| json!([]));
        serde_json::from_value(monitors).map_err(|e| format!("invalid monitors payload: {e}"))
    })
    .await
    .map_err(|e| format!("task join error: {e}"))?
}

#[tauri::command]
async fn engine_start(
    app: AppHandle,
    state: State<'_, AppState>,
    params: StartSessionParams,
) -> Result<(), String> {
    if params.port == 0 {
        return Err("ポート番号は 1〜65535 の範囲で指定してください".to_string());
    }
    if params.bind_address != "127.0.0.1" && !is_valid_private_ipv4_str(&params.bind_address) {
        return Err(format!(
            "待ち受けアドレスは 127.0.0.1 またはプライベート IPv4 のみ許可されます: {}",
            params.bind_address
        ));
    }
    if params.monitors.is_empty() || params.monitors.len() > 3 {
        return Err("配信するディスプレイを 1〜3 枚選択してください".to_string());
    }

    let engine = Arc::clone(&state.engine);
    tauri::async_runtime::spawn_blocking(move || {
        let video = if params.video_mode { "hevc" } else { "off" };
        engine.request(
            &app,
            json!({
                "cmd": "start",
                "monitors": params.monitors,
                "video": video,
                "bitrate": params.bitrate_mbps,
                "bind": params.bind_address,
                "port": params.port,
                "cursor": params.capture_cursor,
                "audio": params.audio_enabled,
            }),
        )?;
        Ok(())
    })
    .await
    .map_err(|e| format!("task join error: {e}"))?
}

#[tauri::command]
async fn engine_stop(app: AppHandle, state: State<'_, AppState>) -> Result<(), String> {
    let engine = Arc::clone(&state.engine);
    tauri::async_runtime::spawn_blocking(move || {
        engine.request(&app, json!({ "cmd": "stop" }))?;
        Ok(())
    })
    .await
    .map_err(|e| format!("task join error: {e}"))?
}

#[tauri::command]
async fn engine_get_stats(
    app: AppHandle,
    state: State<'_, AppState>,
) -> Result<EngineStats, String> {
    let engine = Arc::clone(&state.engine);
    tauri::async_runtime::spawn_blocking(move || {
        let data = engine.request(&app, json!({ "cmd": "get_stats" }))?;
        serde_json::from_value(data).map_err(|e| format!("invalid stats payload: {e}"))
    })
    .await
    .map_err(|e| format!("task join error: {e}"))?
}

#[tauri::command]
async fn list_lan_addresses() -> Vec<LanAddress> {
    tauri::async_runtime::spawn_blocking(list_private_lan_addresses)
        .await
        .unwrap_or_default()
}

#[tauri::command]
async fn load_settings() -> AppSettings {
    tauri::async_runtime::spawn_blocking(load_settings_from_disk)
        .await
        .unwrap_or_default()
}

#[tauri::command]
async fn save_settings(settings: AppSettings) -> Result<(), String> {
    tauri::async_runtime::spawn_blocking(move || save_settings_to_disk(&settings))
        .await
        .map_err(|e| format!("task join error: {e}"))?
}

#[tauri::command]
async fn connect_quest(
    connection_mode: String,
    wifi_host: String,
    port: u16,
    adb_path: String,
) -> Result<adb::QuestConnectResult, String> {
    tauri::async_runtime::spawn_blocking(move || {
        adb::connect_quest_device(&connection_mode, &wifi_host, port, &adb_path)
    })
    .await
    .map_err(|e| format!("task join error: {e}"))?
}

#[tauri::command]
async fn disconnect_quest(port: u16, adb_path: String) -> Result<String, String> {
    tauri::async_runtime::spawn_blocking(move || adb::disconnect_quest_device(port, &adb_path))
        .await
        .map_err(|e| format!("task join error: {e}"))?
}

#[cfg_attr(mobile, tauri::mobile_entry_point)]
pub fn run() {
    let engine = Arc::new(EngineClient::new());
    let engine_for_exit = Arc::clone(&engine);

    tauri::Builder::default()
        .manage(AppState { engine })
        .setup(|app| {
            let show_item = MenuItem::with_id(app, "show", "Vellum を開く", true, None::<&str>)?;
            let quit_item = MenuItem::with_id(app, "quit", "終了", true, None::<&str>)?;
            let menu = Menu::with_items(app, &[&show_item, &quit_item])?;

            let mut tray_builder = TrayIconBuilder::new()
                .menu(&menu)
                .show_menu_on_left_click(cfg!(target_os = "macos"))
                .tooltip("Vellum")
                .on_menu_event(|app, event| match event.id.as_ref() {
                    "show" => show_main_window(app),
                    "quit" => {
                        if let Some(state) = app.try_state::<AppState>() {
                            state.engine.shutdown();
                        }
                        app.exit(0);
                    }
                    _ => {}
                });

            #[cfg(not(target_os = "macos"))]
            {
                tray_builder = tray_builder.on_tray_icon_event(|tray, event| {
                    if let TrayIconEvent::Click {
                        button: MouseButton::Left,
                        button_state: MouseButtonState::Up,
                        ..
                    } = event
                    {
                        show_main_window(tray.app_handle());
                    }
                });
            }

            if let Some(icon) = app.default_window_icon() {
                tray_builder = tray_builder.icon(icon.clone());
            }
            let _ = tray_builder.build(app)?;
            Ok(())
        })
        .on_window_event(|window, event| {
            if let WindowEvent::CloseRequested { api, .. } = event {
                // ×で閉じたらトレイ/メニューバーへ常駐
                api.prevent_close();
                let _ = window.hide();
            }
        })
        .invoke_handler(tauri::generate_handler![
            engine_ping,
            engine_list_monitors,
            engine_start,
            engine_stop,
            engine_get_stats,
            list_lan_addresses,
            load_settings,
            save_settings,
            connect_quest,
            disconnect_quest,
        ])
        .build(tauri::generate_context!())
        .expect("error while building tauri application")
        .run(move |app, event| match event {
            #[cfg(target_os = "macos")]
            tauri::RunEvent::Reopen { .. } => {
                show_main_window(app);
            }
            tauri::RunEvent::Exit => {
                engine_for_exit.shutdown();
            }
            _ => {
                let _ = app;
            }
        });
}
