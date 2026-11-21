# Verdin iMX95 の M7 の表示

2026-11-22 時点で、ここに書いたものは実機で一度も動かしていない。
ホストでビルドが通ることまでを確かめた。
時間は測っていないので、時間の数字は書かない。

対象は、Mallow キャリアの X4（MIPI DSI）につないだ Toradex Capacitive Touch Display 10.1" DSI である。
表示の事実と出典は、yakogl の `driver/docs/imx95-display.md` の 4(b) にまとめてある。
ここでは、それを M7 から動かすためにこのリポジトリが足したものと、実機で確かめることを書く。

## 構成

| 部分 | ファイル | 中身 |
| --- | --- | --- |
| ボード | `boards/toradex/verdin_imx95/verdin_imx95_mimx9596_m7_ddr.dts` | ターゲット `verdin_imx95/mimx9596/m7/ddr`。イメージを DDR（0x80000000 から 64 MiB）に置き、表示の経路を有効にする |
| 表示コントローラー | `drivers/display/display_imx95_dpu.c`、`include/mcui/imx95_dpu.h` | DPU の display engine 0。2 枚のプレーンと、コミットとラッチの数え方は AM62P の DSS ドライバーと同じ |
| DSI ホスト | Zephyr の `nxp,mipi-dsi-dwc`（`dsi_nxp_dwc.c`） | そのまま使う |
| ブリッジとパネル | `drivers/display/panel_sn65dsi83_lvds.c` | AM62P と同じドライバー。ピンとモードだけが違う |
| ファームウェアの窓口 | `platform/fw/src/display_port_imx95.c` | `display_port.h` の i.MX 95 版。合成エンジンのバックエンドは AM62P と共通の `ce_twoplane.c` |

`platform/fw` は、選んだ表示（`zephyr,display`）の大きさから安全層のレイアウトを選ぶ。
1280x800 なので、i.MX8MP と同じ `ui/1280x800` になる。
Rust のターゲットは、Cortex-M7 なので `thumbv7em-none-eabihf` になる（`platform/fw_imx8mp` と同じ）。

## DPU の 2 枚のプレーン

```
ConstFrame0（黒、不透明）─┐
FetchLayer0 sublayer 0 ───LayerBlend1（アプリ面、不透明）─┐
                          FetchYUV0 ──────────────────────LayerBlend2（安全層、アルファ合成）─ ExtDst0 ─ DomainBlend0 ─ FrameGen0
```

- **アプリ面**：A55 の絵（RGB565、XRGB8888、ARGB8888）。消すときは LayerBlend1 を止め、下の黒をそのまま通す。
- **安全層**：この M7 の 2 枚の ARGB8888 バッファ（各 4 MB、DDR）。Slint の出力は乗算済みアルファなので、LayerBlend2 は `sec × 1 + prim × (1 − α_sec)` で合成する。
- **LayerBlend0 は無い**：hal_nxp の `fsl_dpu.h` の i.MX 95 の定義では、LayerBlend は 1 から始まる。

## コミットとラッチ

AM62P の DSS では、シャドウレジスターは GO ビットを立てた次の vsync で取り込まれる。
DPU では、ExtDst0 の sync trigger を立てると、次のフレームの頭でコンテントストリームのシャドウレジスターが取り込まれる。
取り込みを待っているあいだは、ExtDst0 の状態レジスターの `sync_busy` ビットが 1 になる。

ドライバーはこれを GO ビットと同じに扱う。

- **コミットを数える**：書き込みのあとに trigger を立て、そのあとで数を増やす。trigger がすでに待っていれば、立てずにそれに相乗りする（`trigger_waits`）。
- **ラッチを数える**：`sync_busy` が 0 なら、それまでに数えたコミットはすべて取り込まれている。割り込み（ExtDst0 の取り込み、DomainBlend0 のフレーム終了）でも、`imx95_dpu_latched_count()` の中でも、そう判定する。
- **報告は遅れても早まらない**：数えるのは trigger を立てたあとなので、間にフレームの頭が来ても、そのコミットはラッチ済みにならない。

合成エンジンのバックエンド（`ce_twoplane.c`）は、AM62P と同じ判定で、この 2 つの数からラッチを報告する。

## クロックと電源

DSI ホストを有効にすると、Zephyr の SoC コード（`soc/nxp/imx/imx9/imx95/m7/soc.c`、PRE_KERNEL_2）が次を行う。

- DISPLAY と CAMERA の電源ドメインを入れる。
- 表示の割り込みの振り分け（irqsteer）で、DPU の割り込みを通す。
- ピクセルリンクを DSI につなぐ。
- NXP の EVK のパネル向けに、ビデオ PLL とピクセルクロックを設定する（DISP1PIX 148.44 MHz）。

DPU ドライバーは、そのあと（POST_KERNEL）でこのパネル向けに設定し直す。
値は Toradex のオーバーレイと同じで、devicetree に書いてある。

| クロック | 値 |
| --- | --- |
| VIDEOPLL1_VCO | 3360 MHz |
| VIDEOPLL1 | 420 MHz |
| DISP1PIX（親は VIDEOPLL1） | 70 MHz（420 / 6、割り切れることをビルドで確かめる） |
| MIPIPHYPLLBYPASS、MIPITESTBYTE（親は VIDEOPLL1） | 420 MHz |

初期化の順序は、ビルドの `initlevels` で確かめた。
GPIO、I2C、I/O エキスパンダー、DPU（クロック）、DSI ホスト、パネル（DSI の attach とブリッジ）の順である。

## System Manager の設定

Toradex の SM の設定（`imx-sm-toradex` の `configs/verdin-imx95.cfg`）では、表示コントローラー、LPI2C3、TPM6 は A55 の論理マシンのものである（`docs/imx95-pre-study.md`）。
このイメージを動かすには、次のものを M7 の論理マシンに移す必要がある。

- DISPLAY と CAMERA の電源ドメインと、そのクロック
- DPU、DSI ホスト、表示の CSR、irqsteer
- LPI2C2（I/O エキスパンダー）と LPI2C3（ブリッジとタッチ）
- GPIO2 のピン 19 と GPIO5 のピン 6、それぞれのパッド
- DDR の 0x80000000 から 64 MiB

LPI2C2 のエキスパンダーには、表示以外の線（USB の enable、Ethernet PHY のリセット）もある。
devicetree では `no-auto-reset` にして、起動時の状態を変えないようにした。
このパッチと、ブートイメージを組む手順は、まだ書いていない。

## 実機で確かめること

上から順に確かめる。
前の項目が通らなければ、次には進まない。

1. **SCMI の拒否がないこと**：DPU ドライバーのクロック設定が失敗すると、`video PLL or pixel clock refused` が出る。
2. **I2C が動くこと**：パネルドライバーの `bridge id:` の行が出るか。LPI2C2 と LPI2C3 のクロックは、ドライバーが自分では入れない（Zephyr の LPI2C ドライバーはレートを読むだけ）。出なければ、SCMI でクロックが入っているかを確かめる。
3. **DSI の PLL のロック**：Zephyr の DSI ドライバーは、ロックしなければ `DSI PHY init failed` を出す。yakogl のノートは、D-PHY の値が hal と Linux で違う点を U13〜U16 として挙げている。Zephyr の DSI ドライバーは hal の値を使う。
4. **ブリッジの PLL のロック**：`SN65DSI83 up:` の行。
5. **安全層が出ること**：`plat dss` の `vsyncs` が増え、`safety: flips` が増えること。安全層は、A55 の絵が来なければ期限（`MCUI_FW_FIRST_PICTURE_DEADLINE_MS`）のあとで不透明になり、バックライトが点く。
6. **同期の極性**：DSI ホストは同期信号を負極性として受ける（Zephyr のドライバーで固定）。DPU にもそう出させている（`display-timings` の `hsync-active = <0>`、`vsync-active = <0>`）。絵がずれたり流れたりすれば、ここを疑う。
7. **プレーンの切り替えのシャドウ**：LayerBlend の enable がシャドウレジスターかどうかは確かめていない。アプリ面の切り替えで 1 フレームだけ乱れが出るなら、ここである。
