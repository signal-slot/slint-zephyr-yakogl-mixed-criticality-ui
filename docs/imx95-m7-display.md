# Verdin iMX95 の M7 の表示

2026-11-30 に、LVDS の構成が実機で動いた。M7 の安全層と、A55 が Mali で描いたリッチ UI が、1 枚のパネルに重なって出る。
起動イメージは USB から RAM に読み込んだ（「USB から RAM に読み込む」）。eMMC のブートパーティションには書いていない。
結果と、まだ確かめていないことは「実機の結果（2026-11-30）」にまとめた。DSI の経路は実機で動かしていない。
A55 だけでリッチ UI を出す構成（`supervisor/imx95_a55only.conf`、M7 も安全層もなし）は、2026-11-29 に実機で動いた。

対象は、Mallow キャリアの X12（SoC の LVDS 出力）につないだ Toradex Capacitive Touch Display 10.1" LVDS である。
2026-11-29 までは X4（MIPI DSI）の 10.1" DSI ディスプレイを対象にしていた。DPU ドライバーにはその経路も残してある（devicetree に `lvds` を書かなければ DSI）。
表示の事実と出典は、yakogl の `driver/docs/imx95-display.md` の 4(b')（LVDS）と 4(b)（DSI）にまとめてある。yakogl は同じパネルを A55 から動かしており、ここで使う値はそれと同じである。
ここでは、それを M7 から動かすためにこのリポジトリが足したものと、実機で確かめることを書く。

## 構成

| 部分 | ファイル | 中身 |
| --- | --- | --- |
| ボード | `boards/toradex/verdin_imx95/verdin_imx95_mimx9596_m7_ddr.dts` | ターゲット `verdin_imx95/mimx9596/m7/ddr`。イメージを DDR（0x80000000 から 64 MiB）に置き、表示の経路を有効にする |
| 表示コントローラー | `drivers/display/display_imx95_dpu.c`、`include/mcui/imx95_dpu.h` | DPU の display engine 0。2 枚のプレーンと、コミットとラッチの数え方は AM62P の DSS ドライバーと同じ |
| LVDS ブリッジ（LDB） | `drivers/display/display_imx95_dpu.c` の中（`lvds`） | SoC 内蔵。チャンネル 0、24 ビット、SPWG。I2C も外付けのブリッジもない |
| バックライト | DPU のノードの `backlight-gpios`、`platform/fw/src/display_hw.c` | 有効化の線（GPIO5_IO04）と、PWM の線（GPIO2_IO06 を low に固定＝最大輝度）。最初の絵と同時に点ける |
| A55 とのリンク | `platform/fw/src/link_ipm.c`（`MCUI_FW_LINK_MBOX`）、`dts/bindings/mailbox/mcui,link-mbox.yaml` | 共有メモリのリングは AM62P と同じ。ドアベルは MU7 |
| ファームウェアの窓口 | `platform/fw/src/display_port_imx95.c` | `display_port.h` の i.MX 95 版。合成エンジンのバックエンドは AM62P と共通の `ce_twoplane.c`（hwlayer-manager の `backends/twoplane/`） |

`platform/fw` は、選んだ表示（`zephyr,display`）の大きさから安全層のレイアウトを選ぶ。
1280x800 なので、i.MX8MP と同じ `ui/1280x800` になる。
Rust のターゲットは、Cortex-M7 なので `thumbv7em-none-eabihf` になる（`platform/fw_imx8mp` と同じ）。

## DPU の 2 枚のプレーン

```
ConstFrame0（黒、不透明）─┐
FetchYUV1 ────────────────LayerBlend1（アプリ面、不透明）─┐
                          FetchYUV0 ──────────────────────LayerBlend2（安全層、アルファ合成）─ ExtDst0 ─ DomainBlend0 ─ FrameGen0
```

- **アプリ面**：A55 の絵（RGB565、XRGB8888、ARGB8888）。消すときは LayerBlend1 を止め、下の黒をそのまま通す。
  - フェッチ部は FetchYUV1 である。FetchLayer0 では、面を有効にしてもパネルは黒いままだった（2026-11-30。M7 自身のメモリのカラーバーでも同じ。FetchLayer0 の側の原因は調べていない）。
  - 32 ビットの形式は、アルファのビットを持たない形式として設定する（hal_nxp の RGB888 の表を 32 ビット/画素で使う）。アルファは定数色の 0xFF になる。A55 の XRGB8888 は X が 0 なので、ARGB8888 として読ませない。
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

### LVDS（X12）

DSI ホストがないので、Zephyr の SoC コードは表示について何もしない。
DPU ドライバーが、初期化（POST_KERNEL）で次を順に行う。yakogl が A55 から行う順序と同じである。

1. SCMI で DISPLAY の電源ドメインを入れ、表示の割り込みの振り分け（irqsteer）で DPU の割り込みを通す。
2. SCMI で LDB PLL を設定して入れる。ピクセルクロックは LDB PLL の 1/7（表示ブロックの固定の分周）である。
3. 表示の CSR で、display engine 0 のクロックを「LDB PLL の 1/7」にする。インターリーバーはバイパスにし、チャンネル 0 をリセットして同期信号の極性（負極性）を伝える。
4. DPU を設定する（2 枚のプレーン、タイミング）。
5. ピクセルリンク 0 を有効にし、LDB を設定する（クロックのゲート、ピクセルマッパー、LVDS PHY 0 を 100 ms 止めてから入れる）。
6. FrameGen0 は、ファームウェアが出力を始めるときに動かす（`imx95_dpu_output_enable`）。

| 項目 | 値 |
| --- | --- |
| モード | 1280x800、水平 60 / 40 / 60、垂直 7 / 9 / 7（フロントポーチ / 同期 / バックポーチ）、同期は負極性 |
| ピクセルクロック | 71.1 MHz |
| LDBPLL | 497.7 MHz（ピクセルクロックの 7 倍。LVDS のシリアルクロック） |
| LDBPLL_VCO | 2986.2 MHz（LDBPLL の 6 倍） |
| LDB の語 | クロック 0x14、マッパー 0x00082221、PHY 0 は 0x7 のあと 0x1075 |

ブランキングの内訳は、yakogl のノートが「ボードの Linux のレジスターから読んだもので、Toradex のオーバーレイでは確かめていない」としている値である。

### DSI（X4）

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

## A55 とのリンク

メッセージの形と共有メモリのリングは、AM62P と同じ `include/mcui/shm_link.h` である。
違うのは、置き場所とドアベルだけである。

| | AM62P（R5F） | i.MX 95（M7） |
| --- | --- | --- |
| 共有メモリ | 0x9C600000 から 2 MiB | 0x84000000 から 2 MiB（SM の設定で A55 と共有する窓の頭） |
| キャッシュ | R5F の MPU で非キャッシュ | M7 の MPU で非キャッシュ（devicetree の `zephyr,memory-attr`） |
| ドアベル | TI のメールボックス（IPM、`MCUI_FW_LINK_IPM`） | MU7 の汎用割り込み 0、データなし（`mcui,link-mbox`、`MCUI_FW_LINK_MBOX`） |

M7 は MU7 の B 側（0x42440000、M7 の割り込み 207）を使い、A55 は A 側（0x42430000）を使う。
A55 の A 側の割り込みは GIC の SPI 234 である（NXP の Linux の `imx95.dtsi`）。
M7 の割り込み番号は、irqsteer の分だけ GIC の番号とずれている箇所があるので、M7 のヘッダーからは求められない。

ドアベルを Zephyr の IPM（`zephyr,mbox-ipm`）で鳴らさないのは、それが MU にデータの語として送るからである。
MU の送信は、相手が前の語を読むまで待つ。
A55 が止まると、M7 の 2 回目の送信が戻らなくなり、安全層の側まで止まってしまう。
データのない汎用割り込みなら、前の合図が残っていても待たない。リングはどちらにしても共有メモリにあるので、合図は 1 つ残っていれば足りる。

A55 の側は、Supervisor の `supervisor/core/link_ipm.c` が同じリングを持つ。
ドアベルは `MCUI_LINK_DOORBELL_MBOX` で MU7 の A 側を鳴らす。
MU7 の A 側のノードと共有メモリは `supervisor/boards/verdin_imx95_mimx9596_a55.overlay` に書いた（Zephyr の MIMX95 の A55 の devicetree に MU7 はない）。
リッチ UI を Mali で描く Supervisor（`-DEXTRA_CONF_FILE="richui.conf;imx95_m7.conf"`）は、2026-11-29 に verdin_imx95 の A55 向けにビルドが通った（yakogl main 490e538f）。
描画先のバッファは、Mali のカーブアウトの末尾（`CONFIG_YAKOGL_MALI_WINDOW_BYTES`）から 4 枚を切り出す（`core/link_ipm.c`）。yakogl の Mali のバックエンドは、自分のカーブアウトにしか描けないからである。カーブアウトは Supervisor のメモリの中にあるので、M7 の DPU から読める。
yakogl の GPU を使わない Supervisor は、yakogl の側の問題（`YAKOGL_VERDIN_IMX95` が Rust のドライバーを必ずビルドする）でリンクできない。同じ問題で、M7 のファームウェアは yakogl main のままでは構成の段階で止まる（`libyakogl_drivers.a is built for aarch64 only`）。2026-11-29 のビルドは、yakogl の `driver/zephyr/lib/board/verdin_imx95/Kconfig` の `def_bool BOARD_VERDIN_IMX95` に `&& ARM64` を足した手元のコピーで通した。yakogl の側で直す（yakogl の issue #18086）。

M7 のコンソール（UART_4）は、Mallow ではピンヘッダーにしか出ていない。`platform/fw/bringup-imx95.conf` を足すと、M7 のログは共有の窓の 0x84200000（64 KiB）に書かれ、A55 の U-Boot から `md.b 0x84200000` で読める。

A55 の絵は、Supervisor のメモリにあるまま、DPU が読む（上の「System Manager の設定」）。
Supervisor が描く大きさは、このボードでは 1280x800 である（Kconfig の `MCUI_PANEL` の既定値）。

## System Manager の設定

Toradex の SM の設定（`imx-sm-toradex` の `configs/verdin-imx95.cfg`）では、表示コントローラー、LPI2C3、TPM6 は A55 の論理マシン（LM2）のものである（`docs/imx95-pre-study.md`）。
`boot-imx95/patches/imx-sm-toradex/` のパッチは、表示に要るものを M7 の論理マシン（LM1）に移す。

| 移すもの | SM の資源 | 一緒に付いてくるもの |
| --- | --- | --- |
| 表示コントローラー | `DC`、`DC0`、`DC1`、`DC_*` のすべて | DISPLAY と CAMERA の電源ドメイン、`PERF_DISP`。`DC` の範囲には irqsteer（0x4B0B0000）と DSI の master CSR（0x4AD10000）も入る |
| 表示の CSR | `BLK_CTRL_DISPLAYMIX` | ピクセルリンクの設定（0x4B010000） |
| DSI | `MIPI_DSI`、`MIPI_PHY` | MIPI PHY の 4 つのクロック |
| LVDS | `LVDS` | LDB と LVDS PHY |
| クロック | `LDB_PLL` の API（LVDS）。`VIDEO_PLL1` の資源と `CLOCK_DISP1PIX` の API（DSI） | LDB PLL とその VCO。ビデオ PLL とその VCO、ピクセルクロック |
| パッド（LVDS） | `GPIO_IO06`（バックライトの PWM）、`XSPI1_DATA4`（バックライトの有効化） | |
| GPIO | `GPIO2`、`GPIO5` は `ACCESS` | A55 が持ったまま、M7 からも触れる |

資源の範囲（どの資源にどのアドレスと電源ドメインとクロックが付くか）は、SM の `devices/MIMX95/configtool/` の定義で確かめた。
電源ドメインの要求は、SM が論理マシンをまたいで最大値をとる（SM の `sm/doc/imp.md`）。A55 がカメラの資源で CAMERA を切ろうとしても、M7 が入れていれば入ったままである。

DDR は次のように分けた。

- M7 は、Toradex の設定のまま 0x80000000〜0x89FFFFFF を使える。
- A55 の非セキュア側からは、0x80000000〜0x83FFFFFF（M7 のイメージ、64 MiB）に届かなくした。Toradex の設定では 0x80000000〜0x87FFFFFF に届いていた。
- 0x84000000〜0x87FFFFFF は、A55 と M7 の両方から届く。リンクの共有メモリをここに置いた。
- M7 は、A55 の Supervisor のメモリ（yakogl の verdin_imx95 の A55 のボード、0xD0000000 から 256 MiB）を読めるが、書けない。DPU のフェッチ部は M7 の論理マシンのドメイン ID で読むので、A55 の絵を読むにはこれが要る。AM62P の DSS が A53 のメモリから絵を読むのと同じ形で、Supervisor のバッファはそのままでよい。M7 から A55 のメモリを壊すことはできず、A55 から M7 のイメージにも届かない。
- DPU のドライバーは、アプリ面の絵がこの範囲（devicetree の `app-window`）に収まらなければ受け付けない（`app_refused`）。範囲の外を読ませると、DPU のアクセスが拒否されるからである。

GPIO2 と GPIO5 は、M7 と A55 が同じレジスターを触る。
ピンの出力は set と clear のレジスターで書くので、互いに消し合わない。
ただし、方向のレジスターは読み書きで変えるので、両方が同時に初期化すると片方の変更が消えうる。

LPI2C2、LPI2C3 と DSI のパッド（`GPIO_IO19`、`XSPI1_DATA6`、`GPIO_IO28`、`GPIO_IO29`、`I2C2_SCL`、`I2C2_SDA`）は、A55 のままにした。
2026-11-30 までのパッチは、DSI のブリッジを M7 から設定するためにこれらを M7 に移していた。
その設定では A55 が起動しなかった。U-Boot の SPL が 1 行も出さず、約 3 秒後に WDOG3 でリセットされた（次の起動で U-Boot が `LM Boot reason: fccu, origin: -1, errid: 19` と出す）。
SPL の devicetree は、LPI2C2 にあるモジュールの I/O エキスパンダーの線（USB のリカバリーの制御）を起動時に設定する。
LPI2C2 とそのパッドを A55 に戻すと起動した。
DSI の経路を M7 から動かすには、ブリッジの I2C をどちらの論理マシンが持つかを決め直す必要がある。

Toradex の設定では、A55 のセキュア側と非セキュア側が、M7 の電源と CPU と論理マシンを操作できた（`PD_M7`、`CPU_M7P`、`LMM_1`）。
パッチはこれを外した。A55 は M7 を止めることも、リセットすることも、電源を切ることもできない。
M7 は A55 の論理マシンを操作できるまま（`LMM_2`）なので、安全層の側から A55 を起動し直せる。
A55 のセキュア側には、システム全体の操作（`SYS`）が残っている。システム全体のリセットは M7 も巻き込むが、これは外していない。

## 起動イメージ

`boot-imx95/fetch.sh` と `boot-imx95/build.sh` が、eMMC のブートパーティションに書くイメージ（imx-mkimage の `flash.bin`）を組む。
リビジョンは、Toradex の BSP 7（Torizon OS 7）が Verdin iMX95 に使っているものに合わせた（`boot-imx95/deps.lock`）。

| 部分 | 出どころ |
| --- | --- |
| ELE のファームウェア | NXP の firmware-ele-imx 2.0.5（`mx95b0-ahab-container.img`）。NXP の EULA。 |
| OEI と DRAM のトレーニング | Toradex の imx-oei（`toradex-verdin-imx95`、`ddr`）。NXP の firmware-imx 8.26.1 の LPDDR4X のファームウェア（EULA） |
| SM | Toradex の imx-sm に上のパッチを当てたもの |
| M7 | `platform/fw` を `verdin_imx95/mimx9596/m7/ddr` でビルドしたもの。0x80000000 に読み込み、そこから始める |
| A55 | 下の 3 つの経路のどれか |

NXP のファームウェアは、`fetch.sh --accept-nxp-eula` で展開する。
SM と OEI は、それぞれの makefile が求める Arm GNU Toolchain 15.2.rel1 でビルドする。
TF-A と U-Boot は、Zephyr SDK の aarch64-zephyr-elf でビルドする。

A55 の側は、`build.sh` の引数で 4 つから選ぶ。

| 引数 | A55 で起動するもの | 中身 |
| --- | --- | --- |
| `--a55-bin <Supervisor>` | TF-A、Supervisor | Supervisor が最も早く起動する経路。TF-A と Supervisor を、ブート ROM が読む最初のコンテナーに入れる（`boot-imx95/mkimage-mcui.mak` の `flash_mcui_direct`）。SPL も U-Boot も通らない |
| `--spl-a55-bin <Supervisor>` | SPL、TF-A、Supervisor | imx-mkimage の `flash_all_ddr` で、2 番目のコンテナーの U-Boot の位置に Supervisor を置く（0xD0000000）。TF-A は `--a55-bin` と同じビルド。2026-11-30 に USB から動いた |
| `--uboot` | SPL、TF-A、Toradex の U-Boot | imx-mkimage の `flash_all_ddr`。U-Boot の既定の起動コマンドで Supervisor を起動する。U-Boot が残るので、Torizon も起動できる |
| `--m7-only` | なし | imx-mkimage の `flash_m7_ddr`。SM と M7 だけが起動する（A55 の論理マシンにイメージがないことを、SM は `skip=1` で許している） |

### 最も早い経路（`--a55-bin`）

SM は、ブート ROM が読んだイメージの一覧から、CPU ごとに最初の実行イメージを見つけて、そこから起動する（SM の `DEV_SM_RomBootCpuGet`）。
そこで、最初のコンテナーに、TF-A を A55 の実行イメージ（0x8A200000）として入れ、Supervisor を読み込むだけのイメージ（imx-mkimage の `-data`、0xD0000000）として入れた。
SM は A55 を TF-A から起動し、TF-A は BL33 として Supervisor に入る。
OEI が DRAM を初期化したあとなので、ブート ROM は DRAM に直接読み込める。

TF-A は、BL33 の入り口を 0x90200000（U-Boot）に固定している（`plat/imx/imx95/include/platform_def.h` の `PLAT_NS_IMAGE_OFFSET`）。
`boot-imx95/patches/imx-atf` のパッチで、これをビルドの引数で変えられるようにした。
この経路では `PLAT_NS_IMAGE_OFFSET=0xD0000000` でビルドする。
副コアの入り口の検査（入り口がこの値以上であること）も同じ値に従い、Supervisor の副コアは 0xD0000000 より上にあるので通る。

2026-11-30 に USB から 2 回動かしたが、A55 は動かなかった。M7 は安全層を出すが、A55 の側はコンソールに 1 文字も出さない（TF-A の最初の行も出ない）。同じ TF-A と Supervisor は、SPL を通す `--spl-a55-bin` では動くので、SPL が無いことが原因である。SPL のどの準備が要るのかは調べていない。

確かめていないこと：

- SPL がしていて、TF-A と Supervisor が当てにしていることがないか。A55 のクロックは、SM が A55 を起動するときに設定する（SM の設定の `PERF_A55 start=3|3`）。
- ブート ROM が eMMC から読む速さ。Supervisor が大きいと、SPL の eMMC ドライバーで読むより遅い可能性がある。時間は測っていない。
- TF-A から入ったときの Supervisor の状態。TF-A は MMU とキャッシュを切った EL2 で入る。U-Boot の `go`（キャッシュを切ってから飛ぶ）と同じ状態のはずである。

### U-Boot を通す経路（`--uboot`）

U-Boot は Toradex のもので、変えたのは既定の起動コマンドだけである（`boot-imx95/u-boot-supervisor.config`）。
eMMC の最初のパーティションに `/mcui/supervisor.bin` があれば 0xD0000000 に読んで `go` し、なければ Toradex の `bootflow scan -b`（Torizon）に進む。
U-Boot の環境は、eMMC のブートパーティション 1 の終わりに保存される。
環境がすでに保存されているモジュールでは、保存された `bootcmd` が既定より優先される。
その場合は、U-Boot のプロンプトで `env default bootcmd; saveenv` とすれば既定の値になる。これは実機で確かめる。

`--uboot` の経路で Torizon の Linux を起動しても、Linux は表示を使えない（SM の設定で M7 のものにしたため）。この組み合わせは実機で動かしていない。

ホストでは、空の作業ディレクトリから `fetch.sh` が通り、`build.sh` が 3 つの経路のどれでもイメージを組めることを確かめた（2026-11-22）。Supervisor は yakogl #9043 の問題でまだリンクできないので、最も早い経路は 4 MiB の代わりのファイルで組んだ。
SM の構成ツールの警告 2 つ（`CLK_LPUART2`）は、Toradex の設定のものである。U-Boot のログの警告は、ホストのコンパイラーでビルドする U-Boot のツールのものと、リンカーが `-z norelro` を無視するというものである。
`--m7-only` の 2 回のビルドでは、`flash.bin` は SM に埋め込まれたビルドの日時（19 バイト）だけが違った。

## USB から RAM に読み込む

eMMC のブートパーティションを書き換えずに、`--uboot` のイメージを動かす手順である。
モジュールをリカバリーモードにして、Mallow の USB_1（X7）をホストにつなぐ。
ブート ROM は USB のデバイス（1fc9:015d）として現れる。
NXP の uuu で、同じ `flash.bin` を 2 段で送る。

```
uuu_version 1.2.39
CFG: SDPV: -chip SPL1 -vid 0x1b67 -pid 0x4fff
SDPS: boot -f flash.bin
SDPV: delay 1000
SDPV: write -f flash.bin -skipspl
SDPV: jump
SDPV: done
```

- 1 段目（`SDPS`）で、ROM が最初のコンテナー（ELE、OEI、SM、M7、SPL）を読む。SM が M7 を起動し、SPL が動く。
- SPL は Toradex の USB のデバイス（1b67:4fff）として現れ直す。uuu はこの ID を既定では知らないので、`CFG` の行が要る。
- 2 段目（`SDPV`）で、SPL が TF-A と U-Boot を受け取って進む。U-Boot は USB からの起動を見つけて fastboot に入ろうとするので、コンソールのキー入力で自動起動を止める。
- U-Boot のプロンプトから、eMMC のファイルシステムに置いた Supervisor を読んで起動する。

```
ext4load mmc 0:2 0xd0000000 <Supervisor の zephyr.bin>
dcache off; icache flush; go 0xd0000000
```

リセットがかかると、モジュールは eMMC のブートパーティション（Toradex のもの）から起動する。
このイメージでもう一度起動するには、リカバリーモードに入れ直す。
ホストの OpenSSL に ENGINE の API がないと、U-Boot のホスト用ツールがリンクできない。`u-boot-supervisor.config` で、署名をするツール（`TOOLS_LIBCRYPTO`、`TOOLS_KWBIMAGE`）を外してある。

### M7 のログ

Mallow では、M7 の UART はピンヘッダーにしか出ていない。
`platform/fw/bringup-imx95.conf` を足すと、M7 のコンソールとログは、A55 と共有する範囲の RAM コンソール（0x84200000、64 KiB）に出る。
読み方は 2 つある。

- U-Boot から：`dcache off` のあとで `md.b 0x84200000 0x3000`。U-Boot は 0x90000000 より下の RAM をマップしていないので、MMU を切らずに読むとデータアボートになる。
- Supervisor から：`supervisor/imx95_m7.conf` の `CONFIG_MCUI_PEER_RAM_CONSOLE_ADDR` で、Supervisor が自分のコンソールに `[peer] ` を付けて写す。

RAM コンソールのビルドでは、カーネルが止まるときに Cortex-M のフォールトのレジスターも出す（`platform/fw/src/diag_cortex_m.c`）。
M7 の ABFSR は、アドレスの残らないバスフォールト（imprecise）でも、どのバスで起きたかを示す。

## 実機の結果（2026-11-30）

Verdin iMX95（6 コア、8 GB、V1.1A）と Mallow、X12 の 10.1" LVDS パネルで、USB から RAM に読み込んで動かした。

- **起動の連鎖**：このリポジトリで組んだ OEI、SM、SPL、TF-A、U-Boot が、U-Boot のプロンプトまで進む。uuu の開始から SPL の最初の行までが約 5 秒、U-Boot の最初の行までが約 9 秒だった（コンソールの時刻、1 秒単位）。1 回、SPL が USB のデバイスとして現れ直さずに止まった（原因は調べていない）。
- **M7 の安全層**：SM が M7 を起動し、安全層がパネルに出る。M7 の起動からの時間は、表示の出力開始が 110 ms、安全層の最初のラッチが 127 ms だった。A55 の絵が来ない場合は、期限のあとの 1593 ms にバックライトが点く（3 回とも同じ値）。
- **A55 のリッチ UI**：U-Boot の `go` で起動した Supervisor が、Mali で描いた絵を M7 に渡し、安全層の下に出る。A55 は `go` から約 2.0 秒でリッチ UI の最初のフレームを渡した。120 フレームに約 5.7 秒かかっている（1 フレームの描画が約 46 ms）。
- **SM の分け方**：M7 は A55 のメモリ（0xD0000000 から）を読める。A55 の絵のバッファは 0xD6814000 からで、`app-window` の中にある。

直したもの：

- リンクの受信スレッドが待つセマフォを、`fw_link_init()` ではなく定義で初期化するようにした。このスレッドは `main()` より先に動く。初期化前のセマフォで待つと、待ち行列のリンクが NULL なので、アドレス 0 に書く。i.MX 95 の M7 ではそこが ITCM で、バスフォールト（imprecise、ABFSR は ITCM）になって止まった。`plat_lock` も同じ形だったので、定義で初期化するようにした。
- アプリ面のフェッチ部と形式（「DPU の 2 枚のプレーン」）。
- SM のパッチの LPI2C2（「System Manager の設定」）。

同じ日に、A55 だけの構成（`imx95_a55only.conf`、eMMC の U-Boot から `go`）で確かめて直したもの：

- **アプリのフォールト**：cluster アプリが、システムコールからの戻りで命令アボート（権限フォールト）になり、再起動していた。ビルドに使った Zephyr のワークスペースに `zephyr/patches.yml` のパッチ 0001 が当たっていなかった（カーネルのグローバルな TLB エントリーが、アプリのドメインのページに当たる）。パッチを当てると、2 回の起動（60 秒と 120 秒）で出なかった。Supervisor のビルドは、パッチが当たっていなければ止まるようにした（`supervisor/CMakeLists.txt`）。
- **シェル**：キー入力に応答しなかった。Mali ではリッチ UI のスレッドが 1 フレームの周期のほとんど（48 ms のうち約 46 ms）を使い、このボードの Supervisor は 1 コアで動くので、既定の優先度のシェルに実行時間が回らなかった。シェルの優先度をリッチ UI より上にした（i.MX 95 の 2 つの conf）。
- **リッチ UI のスレッドのスタック**：262144 バイトのうち 2272 バイトしか残っていなかった（`kernel thread list`）。524288 バイトにした。使用量は 259872 バイトで変わらない。

`--spl-a55-bin` の経路（同じ日、USB から 1 回）：

- SPL が 2 番目のコンテナー（TF-A と Supervisor、23 MB）を受け取り、TF-A を経て Supervisor が動く。U-Boot は通らない。安全層の下にリッチ UI が出た。
- コンソールの時刻で、SPL の「Jumping」から TF-A の最初の行までが 0.8 秒、そこから Supervisor の最初の行までが 0.2 秒だった。Supervisor は入り口から 2.1 秒でリッチ UI の最初のフレームを渡した。
- USB の転送は 36 秒かかるので、M7 は A55 よりずっと先に動いている。最初の絵を合成で出す経路は、この方法では確かめられない。
- このときの M7 と Supervisor は、コミットした版（診断を外した DPU ドライバー、シェルの優先度とスタックを変えた Supervisor）である。

### A55 だけの再起動（同じ日）

Supervisor が PSCI の SYSTEM_RESET を呼ぶと、A55 の論理マシンだけがリセットされ、M7 は動き続ける（TF-A は `SYS_PWR_FULL_CTRL=0` でビルドしてある）。
その間、パネルには M7 の「FULL UI RESTARTING」が出る。
USB から起動した場合、再起動した A55 の SPL はもう一度 USB で 2 番目のコンテナーを待つので、uuu の `SDPV` の行だけで送り直せる。
寿命を 45 秒にした Supervisor（`-DCONFIG_YAKOGL_BOARD_LIFETIME_S=45`）で、起動のあと 2 回再起動させた。
2 回とも、リッチ UI が戻り、120 フレーム約 5.7 秒の速さで動き続けた。M7 のログの稼働時間は途切れていない。

これが動くまでに直したもの：

- **GIC の active の状態**：リセットの要求はタイマーの割り込みハンドラーから出る。コアだけがリセットされて GIC は残るので、タイマーの割り込みが active のまま残り、再起動した Zephyr に二度と届かなかった。Supervisor は最初のフレームを出したあと止まり、60 秒後に WDOG3 がシステム全体をリセットした。Zephyr のパッチ 0003（初期化で active も消す）で直した。
- **リンクの受信**：A55 が止まっている間に、M7 から A55 へのリングが満杯になる。M7 は積めたときだけドアベルを鳴らし、A55 はドアベルで読むので、再起動後に何も届かなかった（vsync も値も来ず、リッチ UI は最初の数フレームで止まった）。Supervisor は、リンクの初期化で溜まっていた分を読み飛ばすようにした（`supervisor/core/link_ipm.c`）。

WDOG3 が噛んだ場合は、SM の設定のとおりシステム全体がリセットされる（M7 も止まる）。
M7 の側から A55 を起動し直す処理（心拍が途絶えたときの `LMM_2`）は、まだ無い。M7 はログに出すだけである。

### eMMC のブートパーティションからの起動（同じ日）

`--spl-a55-bin` のイメージを、eMMC のブートパーティション 1（Linux の `mmcblk0boot0`）の先頭に書いた。
Toradex のものは、書く前に退避した。U-Boot の環境（パーティションの終わり）には重ならない。
Linux の `reboot` によるリセットから 1 回起動した。SPL が eMMC から 2 番目のコンテナーを読み、M7 と Supervisor が動く。

| 時点 | リセットからの時間 |
| --- | --- |
| SPL の最初の行 | 約 3.9 秒（コンソールの時刻） |
| M7 の起動 | 約 3.5 秒（M7 のログの稼働時間から逆算） |
| Supervisor の入り口 | 4.11 秒（システムカウンター） |
| A55 の最初のフレームがパネルに出る | 6.25 秒（システムカウンター） |

A55 の最初のフレームは、M7 の起動から約 2.8 秒後に届く。M7 の期限（1593 ms）のほうが先なので、最初の絵は合成ではなく M7 の自前の絵になる。

この起動では、パネルが暗いままだった。M7 のログはバックライトを点けたと言うが、GPIO の出力レジスターは 2 本とも消灯の値だった。
TF-A は起動時に GPIO2〜GPIO5 の全ピンを非セキュア側に渡す（`imx95_bl31_setup.c`）。渡したピンは、セキュア側のコア（M7）からの書き込みを受け付けない。
USB からの起動では TF-A が M7 の点灯より後に動いたので起きず、eMMC からでは前に動くので起きた。
TF-A のパッチ（`patches/imx-atf` の 0002）で、M7 のピン（GPIO2_IO06 と GPIO5_IO04）を渡さないようにした。`build.sh` がマスクを渡す。**このパッチは実機でまだ動かしていない。**
Supervisor のシェルから `devmem` で点灯の値を書くと、パネルは点いた。

確かめていないこと：

- 電源を入れてからの時間。A55 を手で起動したので、最初の絵を合成で出す経路（A55 の最初のフレームを待ってバックライトを点ける）は通っていない。
- タッチ。M7 にタッチコントローラーをつないでいない。Toradex の overlay では、コントローラーは maXTouch（0x4a、LPI2C3）である。2026-11-30 のボードの Linux では、どの I2C バスにも 0x4a が応答せず、ドライバーの probe が失敗している（X13 のタッチのケーブルがつながっているかは確かめていない）。
- アプリ面の切り替えで絵が乱れないか（LayerBlend の enable がシャドウレジスターかどうか）。

## DSI の経路を実機で確かめるとき

DSI（X4）の経路は実機で動かしていない。確かめる点を残しておく。

1. **I2C が動くこと**：パネルドライバーの `bridge id:` の行が出るか。LPI2C3 を M7 の論理マシンに渡す必要がある（上の LPI2C2 の件）。クロックは、ドライバーが自分では入れない（Zephyr の LPI2C ドライバーはレートを読むだけ）。
2. **DSI の PLL のロック**：Zephyr の DSI ドライバーは、ロックしなければ `DSI PHY init failed` を出す。yakogl のノートは、D-PHY の値が hal と Linux で違う点を U13〜U16 として挙げている。Zephyr の DSI ドライバーは hal の値を使う。
3. **ブリッジの PLL のロック**：`SN65DSI83 up:` の行。
4. **同期の極性**：DSI ホストは同期信号を負極性として受ける（Zephyr のドライバーで固定）。DPU にもそう出させている。絵がずれたり流れたりすれば、ここを疑う。
