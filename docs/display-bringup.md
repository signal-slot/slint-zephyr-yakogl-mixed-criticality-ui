# 表示経路の実機 bring-up 手順（Verdin AM62P、方式 2）

> 2026-09-05: R5F への Zephyr ロードは Linux remoteproc 経由で確立済み（[remoteproc-bringup.md](remoteproc-bringup.md)）。
> 第一ゲート（TISCI 応答）通過。DSI 出力は Linux 実測で **VP2** と判明し、DT を修正済み。
>
> **2026-09-05 第二ゲート通過**: `bringup-display.conf` の firmware で R5F が DSS1(VP2/vidl1/ovr2) → Cadence DSI
> (4 lane burst, 307.8 Mbit/s, band 5) → SN65DSI83 (PLL lock) → Riverdi 7" パネルに安全層（速度・燃料・
> エンジン・LEAD・SIGNAL・UI DOWN・フレーム番号・RICH UI RESTARTING）を 15 fps で表示。カメラで確認。
> Linux 側は tidss を読み込んだまま（unbind 不可）、I2C1 コントローラだけ unbind して渡した。
> TISCI は Linux が排他保持しているデバイス/クロックを NACK するので、既に ON のものは要求せず、
> クロックは実測値が ±5 % 以内なら受け入れる（`mcui_tisci_device_ensure_on`）。
> 残件: タッチ IRQ の GPIO コールバック登録失敗（`Could not set gpio callback`、GPIO 割り込みルータ未対応）。

R5F が DSS1 → Cadence DSI → SN65DSI83 → RVT70HSDNWCA0 を所有し、A53 は描画済みフレームを物理アドレスで渡す。ドライバはすべて `platform/fw` の Verdin R5F ビルドに入っている（コンパイル確認済み、実機未検証）。

## 構成要素

| 要素 | ファイル | 参照した実装 |
| --- | --- | --- |
| TISCI クライアント（polling） | `drivers/firmware/tisci_poll.c` | Zephyr `mbox_ti_secproxy.c`、`drivers/firmware/tisci` |
| DSS1 | `drivers/display/display_am62p_dss.c` | Linux `tidss_dispc.c`（AM65x/AM62 レジスタ表） |
| Cadence DSI + DPHY | `drivers/mipi_dsi/dsi_cdns_j721e.c` | Linux `cdns-dsi-core.c`、`cdns-dsi-j721e.c`、`cdns-dphy.c` |
| SN65DSI83 + パネル | `drivers/display/panel_sn65dsi83_lvds.c` | Linux `ti-sn65dsi83.c` |
| レジスタ値計算 | `lib/display_calc/display_calc.c` | 上記の算術を純関数化。`tests/display_calc` で検証 |
| firmware 側 | `platform/fw/src/display_hw.c` | 安全層の ARGB 変換、A53 フレーム受け取り、タッチ転送 |
| A53 側 | `supervisor/core/display.c`（`CONFIG_MCUI_LINK_IPM`） | ダブルバッファのフレームを `CLUSTER_IPC_FRAME` で渡す |

## 初期化順序（Zephyr init priority）

1. TISCI（POST_KERNEL 20）: `TISCI_MSG_VERSION` が返れば secure proxy のスレッド 18/19 とホスト ID 30 が正しい。返らなければ最初の壁。TI の board config でホスト MCU_0_R5_0 に該当デバイスの権限があるかを確認する。
2. I2C1、GPIO（既定優先度）: pinmux は MAIN padcfg（0x000f4000）を R5F から書く。`main_padcfg_unlock` ノードで partition を unlock している。
3. DSI（70）: TISCI でデバイス 231/238 を on、DPHY の PLL 参照 25 MHz を設定、`ID_REG` を読む。ここで Cadence の ID が読めないとバス・電源の問題。
4. DSS1（80）: デバイス 232 on、クロック 0 を pixel clock × 7（358.4 MHz）に設定、`DSS_SYSSTATUS` の reset done を待ち、soft reset。plane と VP1 を設定、安全層 plane（vidl1、ARGB8888）を有効、VP はまだ出力しない。
5. パネル（90）: DSI_1_BKL_EN（GPIO0_39）を High、10 ms、I2C 0x2c の ID レジスタ（0x00〜0x08）を読む。DSI リンクを起動（`mipi_dsi_attach`）、CSR を書く、PLL 有効、lock 待ち、soft reset、10 ms。
6. firmware main: `fw_display_init()` で VP1 出力を有効化。以後 15 fps で安全層を描き直す。

## 期待値（1024×600、51.2 MHz）

`tests/display_calc` が検証している値:

| 項目 | 値 |
| --- | --- |
| VP timing H / V | `0x09f09f04` / `0x01700c09` |
| VP size | `0x025703ff` |
| VP pol | ALIGN, ONOFF, RF, IHS, IVS |
| DSI hact/hfp/hbp | 3072 / 474 / 479 byte、htotal 4047 byte（burst、EOT なし） |
| DPHY | ref 25 MHz、ipdiv 2、opdiv 8、fbdiv 394 → 307.8125 Mbit/s/lane、band 5 |
| SN65DSI83 | LVDS range 1、DSI range 30、DSI div 2、fmt 0x78（HS/VS neg、24bpp、single link） |

## 確認の順番と切り分け

1. `plat show` でモデルが動くこと（UART_4）。
2. ログに `TISCI: ... rev` が出るか。出ない場合: secure proxy のスレッド番号、ホスト ID、TI board config の権限。
3. `Cadence DSI id 0x...` が出るか。0 なら DSI デバイスの電源／クロック。
4. `DSS rev 0x...` と `VP clock source ... Hz` が出るか。周波数が期待の 358.4 MHz から 5% 以上外れる場合は TISCI のクロック親（`k3_clks 232 0` の親）を調べる。
5. `bridge id:` が出るか。出ない場合: I2C1 pinmux、DSI_1_BKL_EN、ディスプレイの電源。
6. `DPHY: ... band` と `DSI link up` が出るか。lane ready のタイムアウトなら DPHY 設定。
7. `SN65DSI83 up` の後、`plat dss` で `vsyncs` が増えるか。増えなければ VP の enable／クロック。
8. パネルに安全帯が出る。出ない場合: `plat dss` の `underflows`、SN65DSI83 の `REG_IRQ_STAT`（`panel_sn65dsi83_status()`）の CRC/SYNC エラー、LVDS フォーマット（vesa-24 = SPWG）。
9. A53 を起動し、`plat dss` の `last A53 frame` が更新されて `app_plane=1` になる。

## 既知の不確定要素

- MCU R5F からの TISCI: TI の MCU+ SDK は MCU コアで polling 方式を使うので方式は妥当だが、スレッド 18/19 が MCU_0_R5_0 に割り当てられているのは TI の既定 board config の場合。Toradex の tiboot3.bin の board config で変わっていれば TISCI が NACK を返す。
- DSS1 VP1 のクロック: Linux の `dss1_vp1_clk` は `k3_clks 232 0` を 7 で割った fixed-factor。DSI 出力でも同じ分周が有効かは実機で確認する。
- DSI の入力選択: Cadence の `IF_VID_SELECT` に DPI 入力（id 1）を指定している。J721E の Linux と同じ。
- `MCTL_ULPOUT_TIME` の sysclk 周波数は TISCI から読む（読めない場合 200 MHz と仮定）。
- SN65DSI83 の VOD swing/termination は Linux の既定に合わせて固定している。
- バックライトは GPIO1_16（PWM_3_DSI）を High にする。R5F のファームウェアでは最初の絵がラッチされた時点で点ける（`docs/display-sharing.md`）。輝度調整は ehrpwm ドライバへの置き換えが必要。
- タッチ（ILI2132A）は R5F が読んで A53 に転送する。A53 側の入力経路は QEMU で確認済み。

## 判定 3 との関係

方式 2 では A53 側に DSS ドライバがなく、A53 が停止しても R5F が両 plane を持ち続ける。A53 が最後に渡したフレームは Supervisor の `app_alive=0` 通知、または heartbeat 喪失で plane を無効化して隠す。
