# Verdin iMX95 の M7 の表示

2026-11-29 時点で、M7 の側は実機で一度も動かしていない。
ホストでビルドが通ることまでを確かめた。
時間は測っていないので、時間の数字は書かない。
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
| I2C | `LPI2C2`、`LPI2C3` | それぞれのクロック、LPI2C3 の daisy |
| パッド（LVDS） | `GPIO_IO06`（バックライトの PWM）、`XSPI1_DATA4`（バックライトの有効化） | |
| パッド（DSI） | `GPIO_IO19`（バックライト）、`XSPI1_DATA6`（リセット）、`GPIO_IO28`/`IO29`（LPI2C3）、`I2C2_SCL`/`SDA` | |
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

LPI2C2 のエキスパンダーには、表示以外の線（USB の enable、Ethernet PHY のリセット）もある。
devicetree では `no-auto-reset` にして、起動時の状態を変えないようにした。
このバスは M7 のものになるので、A55 からはこれらの線を動かせない。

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

A55 の側は、`build.sh` の引数で 3 つから選ぶ。

| 引数 | A55 で起動するもの | 中身 |
| --- | --- | --- |
| `--a55-bin <Supervisor>` | TF-A、Supervisor | Supervisor が最も早く起動する経路。TF-A と Supervisor を、ブート ROM が読む最初のコンテナーに入れる（`boot-imx95/mkimage-mcui.mak` の `flash_mcui_direct`）。SPL も U-Boot も通らない |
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

実機で確かめていないこと：

- SPL がしていて、TF-A と Supervisor が当てにしていることがないか。A55 のクロックは、SM が A55 を起動するときに設定する（SM の設定の `PERF_A55 start=3|3`）。
- ブート ROM が eMMC から読む速さ。Supervisor が大きいと、SPL の eMMC ドライバーで読むより遅い可能性がある。時間は測っていない。
- TF-A から入ったときの Supervisor の状態。TF-A は MMU とキャッシュを切った EL2 で入る。U-Boot の `go`（キャッシュを切ってから飛ぶ）と同じ状態のはずである。

### U-Boot を通す経路（`--uboot`）

U-Boot は Toradex のもので、変えたのは既定の起動コマンドだけである（`boot-imx95/u-boot-supervisor.config`）。
eMMC の最初のパーティションに `/mcui/supervisor.bin` があれば 0xD0000000 に読んで `go` し、なければ Toradex の `bootflow scan -b`（Torizon）に進む。
U-Boot の環境は、eMMC のブートパーティション 1 の終わりに保存される。
環境がすでに保存されているモジュールでは、保存された `bootcmd` が既定より優先される。
その場合は、U-Boot のプロンプトで `env default bootcmd; saveenv` とすれば既定の値になる。これは実機で確かめる。

`--uboot` の経路で Torizon の Linux を起動しても、Linux は表示、LPI2C2、LPI2C3 を使えない（SM の設定で M7 のものにしたため）。LPI2C2 のエキスパンダーにある USB の enable と Ethernet の PHY のリセットも、Linux からは動かせない。

ホストでは、空の作業ディレクトリから `fetch.sh` が通り、`build.sh` が 3 つの経路のどれでもイメージを組めることを確かめた（2026-11-22）。Supervisor は yakogl #9043 の問題でまだリンクできないので、最も早い経路は 4 MiB の代わりのファイルで組んだ。
SM の構成ツールの警告 2 つ（`CLK_LPUART2`）は、Toradex の設定のものである。U-Boot のログの警告は、ホストのコンパイラーでビルドする U-Boot のツールのものと、リンカーが `-z norelro` を無視するというものである。
`--m7-only` の 2 回のビルドでは、`flash.bin` は SM に埋め込まれたビルドの日時（19 バイト）だけが違った。

## 実機で確かめること

上から順に確かめる。
前の項目が通らなければ、次には進まない。

1. **SM が M7 を起動すること**：SM のコンソール（LPUART2、M7 と共用）に SM の起動の行が出たあと、Zephyr の起動の行が出るか。出なければ、SM のモニターで論理マシンの状態を見る（ELE、OEI の DRAM のトレーニング、SM の設定の順に疑う）。
2. **SCMI の拒否がないこと**：DPU ドライバーのクロック設定が失敗すると、`video PLL or pixel clock refused` が出る。
3. **I2C が動くこと**：パネルドライバーの `bridge id:` の行が出るか。LPI2C2 と LPI2C3 のクロックは、ドライバーが自分では入れない（Zephyr の LPI2C ドライバーはレートを読むだけ）。出なければ、SCMI でクロックが入っているかを確かめる。
4. **DSI の PLL のロック**：Zephyr の DSI ドライバーは、ロックしなければ `DSI PHY init failed` を出す。yakogl のノートは、D-PHY の値が hal と Linux で違う点を U13〜U16 として挙げている。Zephyr の DSI ドライバーは hal の値を使う。
5. **ブリッジの PLL のロック**：`SN65DSI83 up:` の行。
6. **安全層が出ること**：`plat dss` の `vsyncs` が増え、`safety: flips` が増えること。安全層は、A55 の絵が来なければ期限（`MCUI_FW_FIRST_PICTURE_DEADLINE_MS`）のあとで不透明になり、バックライトが点く。
7. **同期の極性**：DSI ホストは同期信号を負極性として受ける（Zephyr のドライバーで固定）。DPU にもそう出させている（`display-timings` の `hsync-active = <0>`、`vsync-active = <0>`）。絵がずれたり流れたりすれば、ここを疑う。
8. **プレーンの切り替えのシャドウ**：LayerBlend の enable がシャドウレジスターかどうかは確かめていない。アプリ面の切り替えで 1 フレームだけ乱れが出るなら、ここである。
