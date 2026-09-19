# フェーズ4 段階0 実測結果（2026-09-19）

測定環境: Quest 3S（120Hz）、PC は Minisforum BD895i SE（Windows 11）。`pc/` の `--capture 0`、
画面 1920×1080・タイル 64×64（510 枚）。経路は USB 経由の `adb reverse`。流量制御（batch_ack）あり。

段階1（HEVC 動画モード）に進む前の、可逆差分（tile_batch）のみでの基準値。

## 崩壊するシナリオ: スターレイルの戦闘画面

| 項目 | 値 |
| --- | --- |
| PC fps | 22〜23 |
| 変化タイル/フレーム | 217〜226 / 510 |
| 送信量 | 35.6〜37.3 MiB/s（USB `adb reverse` の上限） |
| 圧縮率 | 2.1x |
| skipped | 75〜94/s |
| unacked_max | 2 フレーム（約 3.3 MiB） |
| rtt | 60〜98 ms |
| [lat] total（平均） | 48〜50 ms（max 65〜80 ms） |
| [lat] enc | 5 ms |
| [lat] send | 11〜18 ms |
| Quest latency_end | 12 ms |
| Quest latency_display | 25〜26 ms（max 36〜38 ms） |
| Quest 受信量 | 37 MB/s |
| 近似 E2E（total + latency_display + rtt/2） | 約 110 ms |
| 体感 | 「かくかく」 |

## 変化中程度の画面（戦闘前）

| 項目 | 値 |
| --- | --- |
| PC fps | 36〜37 |
| 変化タイル/フレーム | 158〜163 / 510 |
| 圧縮率 | 2.8x |
| rtt | 39〜46 ms |
| [lat] total | 31 ms |
| Quest latency_display | 24 ms |

## 補足: 「10 秒遅れ」について

以前に報告されていた「10 秒遅れ」は、流量制御（batch_ack）導入前の版で観測されたもの。
batch_ack 導入後（未確認 tile_batch が 2 フレーム分を超えたら送信を止める制御が入った版）は再現しない。

## 目標（段階1: HEVC 動画モード）

- Quest の動画 fps: 55 以上
- 近似 E2E（total + latency_display + rtt/2）: 60 ms 以下
