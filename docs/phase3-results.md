# フェーズ 3 の結果

## 仮想ディスプレイ

- ドライバ: VirtualDrivers/Virtual-Display-Driver（最新版、UMDF・署名済み）。手順は `docs/usage.md` の 2c
- 仮想モニタ: 1 枚。`vellum-server --list-monitors` では `\.\DISPLAY12` 2560×1440 として見える
  （ドライバを読み込み直すとデバイス名の番号が変わることがある）
- 解像度: **2560×1440 のまま使う**（2026-09-20）。動画モードでの読みやすさに不満がなく、比較はしなかった
- `C:\VirtualDisplayDriver\vdd_settings.xml` には比較用に 1280×800 / 1920×1200 / 2560×1600（120Hz）も追加してある

## OS 側の設定

- ClearType は切る（動画の色の間引きで文字のふちに色がにじむため）。手順は `docs/usage.md` の 2c
