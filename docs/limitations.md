# 既知の制約と未解決リスク

## 実装されていないもの

| 項目 | 状態 |
| --- | --- |
| DSS/DSI ドライバ、7 インチ DSI パネル、touch controller | R5F 側に DSS1、Cadence DSI/DPHY、SN65DSI83、ILI2132A（Zephyr 既存）を実装し、Verdin AM62P で点灯（`docs/display-bringup.md`）。タッチは IRQ ではなく I2C のポーリング |
| BXS GPU ドライバと firmware ロード | yakogl の PowerVR ドライバと YakoGL を使う（Supervisor のリッチ UI、GPU Service の `supervisor/core/gpu_gl.c`）。ドライバが埋め込むファームウェアのヘッダ `pvr_fw_blob.h` はどのリポジトリにも無く、実機の `rgx.fw` から作る（`docs/build.md`） |
| Slint レンダラーの接続 | software renderer: R5F / M7 の安全レイヤと非特権 Rust アプリ（`apps/slint_demo`）。FemtoVG（GL ES 2.0）: Supervisor のリッチ UI（信頼側。非特権アプリから GPU で Slint を描く経路は無い） |
| R5F からの A53 起動、TISCI での A53 リセット | polling TISCI クライアントは実装。A53 リセット要求は未実装 |
| SD ホストドライバ（実機） | 未接続。RAM ディスク上の FAT で同じ API を検証 |
| 実機での動作確認 | Verdin AM62P、Verdin iMX8M Plus、Verdin iMX95 で動作（`README.md` の Status）。AM62P では、Supervisor が R5F を起動する以前の経路（`direct.conf`）で、電源投入時に R5F が起動しないことがあった（未解決）。SBL の経路では、パネルが暗いままの起動を 1 回見ている（2026-11-13、ログなし、原因不明） |
| touch 入力 | QEMU の virtio タブレットで動作確認済み。AM62P 実機は R5F が ILI2132A を読んで A53 に送る（`docs/demo-hardware.md`） |

## 設計上の制約

- アプリスロットは 2、アプリあたりスレッドは 4 まで（Kconfig）。将来目標の複数 GUI アプリの同時実行はスロット数の範囲で動くが、surface 管理と入力フォーカスは最小実装（`mcui app focus`）。
- LLEXT は relocatable ELF を kernel heap（`CONFIG_LLEXT_HEAP_SIZE`）へコピーする。アプリ本体のサイズ上限はこの heap に依存する。
- surface partition はパネル 1 枚分の RGB565（1024×600×2 または 1280×800×2 byte、`CONFIG_MCUI_SURFACE_BYTES`）を静的に確保する。解像度は Supervisor の Kconfig の選択 `MCUI_PANEL` がビルド時に決め（AM62P と QEMU は 1024×600、`verdin_imx8mp` は 1280×800）、実行時には変えられない。`PLAT_DISPLAY_W/H` と `UI_W/H` はその選択から決まる。同梱アプリの `app.json` の `surface_bytes` は 1024×600 のままで、1280×800 のビルドではアプリの surface は上から 480 行になる。
- AArch64 の kernel text は user mode から読める（Zephyr の MMU 設計）。
- QEMU では合成をソフトウェアで行うため 10 fps に制限している。ramfb 出力時は ARGB8888 への変換も加わる。
- SDK の Rust 連携は C shim 経由で、Zephyr の syscall ID をアプリ側で直接使わない設計にしている。

## 未解決リスク（Go/No-Go に直結）

1. BXS firmware の再配布条件（`docs/gpu.md`）。
2. DSI 経路での DSS pipeline 分割所有（`docs/display-sharing.md`）。
3. GPU context をアプリ単位で回収するためのファームウェアインタフェース。
4. Zephyr LLEXT loader の堅牢性（悪意ある ELF に対する検査は署名に依存）。

## 製品化に必要な追加作業

- 製品鍵の運用（HSM、ローテーション）、開発鍵の削除
- Supervisor 自身の fault に対する R5F からの A53 リセットと再起動の実装・試験
- 長時間試験（数日規模の restart loop、GPU リセット）
- 機能安全の観点での R5F 側コードの分析（platform core は割り当てなし・浮動小数点なしで書いてあるが、証跡は未整備）
- SBOM への TI バイナリ（DM firmware、GPU firmware）の記載
