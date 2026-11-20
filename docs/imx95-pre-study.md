# Verdin iMX95 の事前調査（実機が届く前）

2026-11-20 時点で、この文書の内容は実機で一度も動かしていない。
ここにあるのは、公開資料、Linux・Zephyr・NXP・Toradex のソース、このリポジトリのコードを読んだ結果である。
NXP の i.MX 95 Reference Manual と Datasheet は NXP のログインが要るため読んでいない。
時間は測っていないので、時間の数字は書かない。

GPU（Mali-G310）と A55 側のボード定義は yakogl が受け持つので、ここでは扱わない。
ボード `verdin_imx95` そのもの（A55 のターゲット）も yakogl が定義する（yakogl PR #8806、2026-11-21 時点で未マージ）。
このリポジトリは、AM62P の R5F と同じく、M7 のターゲットだけを拡張で足す。
yakogl が想定しているキャリアは Mallow である。
Mallow での表示の経路（X12 のネイティブ LVDS、X4 の DSI）は、yakogl の設計ノート `driver/docs/imx95-display.md`（PR #8800）にある。

## 結論

1. **表示は AM62P と同じ形にできる。**
   i.MX95 の表示コントローラーは Socionext の Seeris で、ハードウェアのプレーンが 6 枚ある。
   M7 がコントローラーを持ち、安全層と A55 の絵を別々のプレーンに載せて重ねる。
   i.MX8MP の route 3 のように、M7 がソフトウェアで合成する形にはしない。
2. **安全層は M7 で描く。**
   M33 は NXP の System Manager（SM）を動かすので使えない。
3. **M7 は A55 より先に起動する。**
   SM は論理マシン（LM）を `boot=` の順に起動し、NXP の設定では M7 が 2、A55 が 3 である。
4. **SM の設定を変える必要がある。**
   Toradex の SM 設定では、表示コントローラー、DSI、表示用の I2C、バックライトの PWM が A55 の LM のものになっている。
   これらを M7 の LM に移す。
5. **Zephyr に土台がある。**
   このリポジトリが固定している Zephyr（`west.yml`、`af17c0c8aa2a`）に、i.MX95 の M7 向けの SoC、`imx95_evk/mimx9596/m7`、表示コントローラーのドライバー、DSI のドライバーがある。
   Verdin iMX95 のボードは Zephyr にも Toradex にも無いので、M7 のボードはこのリポジトリで足す。

## 1. コア

| 項目 | 値 | 出典 |
| --- | --- | --- |
| A55 | 最大 6 コア、最大 1.8 GHz（MIMX9596 が 6 コア、MIMX9594 が 4 コア） | Toradex Verdin iMX95 datasheet Rev 0.1（Preliminary）§1.3 |
| M7 | 1 コア、最大 800 MHz。ITCM・DTCM は既定で各 256 KiB、ECC 付き | 同上 |
| M33 | 1 コア、最大 333 MHz。ブートコアで、SM を動かす | Zephyr `boards/nxp/imx95_evk/doc/index.rst` |
| M7 の TCM | M7 から見て ITCM 0x00000000、DTCM 0x20000000。システムバスからは 0x203C0000、0x20400000 | Zephyr `dts/arm/nxp/imx/nxp_imx95_m7.dtsi`、Linux `drivers/remoteproc/imx_rproc.c` |
| SM の論理マシン | LM0 "SM"（boot=1）、LM1 "M7"（boot=2）、LM2 "AP"（boot=3） | imx-sm `configs/mx95evk.cfg` |
| M7 の障害 | lockup、reset、WDOG5 は `lm_reset`。M7 の LM だけがリセットされる | 同上 |
| M7 から SM への経路 | MU5（0x44610000、NVIC 205）と共有メモリ 0x44611000。SCMI の power、system、clock、pinctrl、NXP CPU を使う | Zephyr `nxp_imx95_m7.dtsi` |

M7 が触る周辺機能、ピン、メモリは、すべて SM の設定で LM1 に与える必要がある。
AM62P の R5F が TISCI で電源とクロックを頼んでいたのに当たるのが、i.MX95 では SM への SCMI である。

## 2. 表示

| 項目 | 値 | 出典 |
| --- | --- | --- |
| コントローラー | Socionext Seeris。Linux のノードは `display-controller@4b400000`（`nxp,imx95-dpu`、4 MiB） | nxp-imx/linux-imx `lf-6.18.y` の `arch/arm64/boot/dts/freescale/imx95.dtsi` |
| 内部ブロック | display engine 0 は 0x4B780000、display engine 1 は 0x4B7A0000、blit は 0x4B430000 | MCUXpresso SDK `_boards/imx95verdinevk/display_support.h` |
| プレーン | FetchLayer 2、FetchYUV 4、FetchECO 3、LayerBlend 6、FrameGen 2。Linux は FetchLayer と FetchYUV の 6 枚をプレーンとして出す | linux-imx `drivers/gpu/drm/imx/dpu95/dpu95-data.h`、`dpu95-kms.c` |
| 出力 | MIPI DSI 1 本（`dsi@4acf0000`）、LVDS 2 本（`fsl,imx95-ldb`、0x4B0C0000）。2 本の LVDS は同じタイミング | 同 `imx95.dtsi`、Toradex datasheet §5.4 |
| 内容の検査 | 割り込みに signature のユニット（sig0/1/2）がある | `dpu95` ドライバー |
| Linux のドライバー | NXP のツリーだけにある。mainline の `imx95.dtsi` には表示のノードが無い | 上記 |

**M7 から動かせる。**

- **ドライバー**：固定している Zephyr に `drivers/display/display_socionext_dpu.c`（`socionext,dpu`）と `drivers/mipi_dsi/dsi_nxp_dwc.c`（`nxp,mipi-dsi-dwc`）がある。
- **ノード**：M7 の dtsi には `dpu@4b400000`（NVIC 215）と `mipi-dsi@4acf0000` がある。`imx95_evk` の M7 ボードは、それぞれ `zephyr_dpu`、`zephyr_mipi_dsi` と名前を付けている。
- **今のドライバーの作り**：単色の背景（ConstFrame0）に FetchYUV0 を 1 枚、LayerBlend1 で重ねるだけである。安全層と A55 の絵の 2 枚を重ねるには、2 枚目の読み込みユニットと LayerBlend の段を足す。
  AM62P の `platform/fw/src/display_hw.c` と同じく、ドライバーを直すのではなく、このリポジトリで表示を自前で組むことになる見込みである。
- **NXP の例**：MCUXpresso SDK には、M7 で表示コントローラーを動かす例が `imx95verdinevk` 向けにある（fetch_yuv、fetch_layer、blitblend、signature など）。Toradex の 10.1 インチ DSI パネルと LVDS パネルに対応し、ビデオ PLL、画素クロック、MIPI PHY のクロックを SM に頼んで設定している。

**SM は表示コントローラーを部分ごとに持ち主に分けられる。**
DC_DISPENG、DC_PIXENGINE、DC_2DBLIT、DC0/DC1、LVDS、MIPI_DSI が別々の資源で、読み込みユニット（DC_FL0/1、DC_YUV0〜3）はそれぞれバスマスターのドメイン ID を持つ（imx-sm `devices/MIMX95/configtool/displaymix.cfg`）。
A55 の絵を読むユニットに、A55 のメモリだけを読めるドメインを与えられる可能性がある。
これは設定ファイルを読んだだけの推測で、確かめていない。

## 3. 起動

ROM は M33 で動き、次の順にコンテナを読む。

1. ELE（と V2X）のファームウェア
2. OEI（DDR と TCM の初期化）
3. SM（`m33_image.bin`、0x1FFC0000）
4. M7 のイメージ
5. A55 の U-Boot SPL（0x20480000）
6. 2 つ目のコンテナで TF-A と U-Boot

出典は U-Boot の `doc/imx/imx95_container.txt` と `arch/arm/dts/imx95-u-boot.dtsi`、imx-mkimage `lf-6.18.20_2.0.0` の `iMX95/soc.mak` である。

- **M7 を入れたイメージの作り方**：imx-mkimage の `flash_all` は M7 を TCM に置く（`-m7 m7_image.bin 0 0x0 0x303C0000`）。`flash_all_ddr` は DDR の 0x80000000 に置く。NXP AN14748 のビルド例は `make SOC=iMX95 REV=B0 flash_all LPDDR_TYPE=lpddr5 OEI=YES` である。
- **U-Boot 本家の binman には M7 が無い。** その `flash.bin` は OEI、SM、SPL だけで、Toradex の U-Boot の手順もそれを作る。M7 を電源投入で起動するには、imx-mkimage を使うか binman を広げる。
- **書き込み先**：Verdin iMX95 では、U-Boot が `flash.bin` を eMMC のハードウェアブートパーティション 1 の先頭に書く。
- **未確認**：ROM が他方のブートパーティションに切り替わるかは確かめていない。AM62P と i.MX8MP で使っている「boot0 に戻す」手順が、そのまま使えるかはわからない。

AM62P の `sbl/`（TI の SBL）に当たるものは、i.MX95 では imx-mkimage で組むブートイメージになる。
中身は Toradex の OEI（`toradex-verdin-imx95`）、M7 の安全層、表示を M7 に移した Toradex の SM 設定（`verdin-imx95`）、A55 側の起動物である。
A55 側に何を置くか（U-Boot か、yakogl の loader か）は、yakogl 側の対応に合わせて決める。

## 4. Verdin iMX95

- **モジュール**：SoC は MIMX9596CVT（6 コア）か MIMX9594（4 コア）。製品版 V1.1B は MIMX9596CVTXNAC。RAM は LPDDR4x の 2/4/8 GB（4266 MT/s、inline ECC）。
- **キャリア**：mainline Linux には Dahlia、Development Board、Ivy、Mallow、Yavia、Zinnia の device tree がある。

| Verdin のインターフェース | SoC の周辺機能 | 備考 |
| --- | --- | --- |
| DSI_1 | MIPI DSI | |
| I2C_2_DSI | LPI2C3 | |
| PWM_3_DSI | TPM6 ch2 | SODIMM 19 |
| UART_3 | LPUART1 | Linux のコンソール |
| UART_4 | LPUART2 | Toradex は M7 用としている。オーバーレイ `verdin-imx95_reserve-cm7-uart` が M7 に渡す |
| LVDS0/1 | モジュール固有のピン | Verdin 標準ではない |

出典は mainline Linux の `arch/arm64/boot/dts/freescale/imx95-verdin.dtsi` と Toradex datasheet である。

**表示の経路**：Verdin iMX95 には HDMI が無い。Mallow では、X12 にネイティブ LVDS0 がブリッジなしで出ていて、X4 が DSI である（yakogl PR #8800）。どちらを使うかは、パネルと合わせて決める。

**表示アダプター**：Toradex は Verdin iMX95 向けに、DSI-HDMI、DSI-LVDS（v1、v2）、7 インチ・10.1 インチ DSI パネルのオーバーレイを出している（device-tree-overlays `toradex_6.12-2.0.x-imx`）。
DSI-LVDS のオーバーレイでは、ブリッジ SN65DSI84 が lpi2c4（Verdin I2C_1）にあり、バックライトは TPM6 と GPIO5_4、電源は GPIO1_14 である。
AM62P の SN65DSI83 と同じ系列なので、DSI を使う場合は `platform/fw` のブリッジの設定が近い。
LPI2C3（I2C_2_DSI）ではなく lpi2c4 を使う理由は確かめていない。

**Toradex の SM 設定**（imx-sm-toradex `configs/verdin-imx95.cfg`）：LPUART2 は SM の LM0 が持ち、M7 と A55 にアクセスを許している。
表示コントローラー、LPI2C3、TPM6 は A55 の LM2 のものである。

**M7 の資料**：Toradex に M7 の手順のページは無い。
Toradex のフォーラム（2026-04-16）では、パートナーと Zephyr で M7 を試したことと、V1.0A のサポートが BSP 7.4.0 で終わったことが書かれている。

## 5. メモリと共有

| 項目 | 値 | 出典 |
| --- | --- | --- |
| DDR | 0x80000000 から | imx-sm 設定 |
| M7 の予約（Linux の DT） | `m7_reserved` 0x80000000（16 MiB）、vring 0x88000000〜0x8801FFFF、`vdevbuffer` 0x88020000（1 MiB）、`rsc_table` 0x88220000。SM は M7 に 0x80000000〜0x89FFFFFF を与えている | Verdin・NXP EVK の Linux DT、imx-sm 設定 |
| A55 と M7 のメールボックス | MU7。A55 側 0x42430000（GIC SPI 234）、M7 側 0x42440000（NVIC 207） | 同上 |
| SCMI | A55 は MU2（0x445B0000、SPI 226）、M7 は MU5 | 同上 |

AM62P の共有メモリとメールボックス（`include/mcui/shm_link.h`、`docs/display-sharing.md`）は、MU7 と DDR の予約領域に置き換わる。
A55 が描いた絵は、M7 の表示コントローラー（またはそのユニットのドメイン）が読める DDR に置く必要がある。
どこに置くかは、SM の設定と合わせて決める。

## 6. このリポジトリで足すもの

| 部分 | 中身 | AM62P で当たるもの |
| --- | --- | --- |
| M7 のボード | yakogl の `verdin_imx95` の拡張として `verdin_imx95/mimx9596/m7`。`imx95_evk` の M7 をもとに、コンソールを UART_4（LPUART2）にし、表示を足すときに表示用 I2C と TPM6 を足す | `boards/toradex/verdin_am62p/`（R5F） |
| M7 のファームウェア | `platform/fw` に i.MX95 の表示（Seeris 2 枚重ね、DSI、SN65DSI84）、MU7 のリンク、SM 経由のクロックと電源を足す。安全層のロジックと `safety.slint` は共通 | `platform/fw/src/display_hw.c`、`link_ipm.c` |
| SM の設定 | Toradex の `verdin-imx95.cfg` に対し、表示の資源を M7 の LM に移すパッチ | TISCI の資源割り当て |
| ブートイメージ | imx-mkimage で OEI、SM、M7、A55 側を 1 つにする取得・ビルドのスクリプト（NXP と Toradex のものはコミットしない） | `sbl/` |
| Supervisor | A55 の絵の受け渡し先を MU7 と共有メモリにする。A55 のボードと GPU は yakogl 側 | `sbl.conf`、`richui.conf` |

## 7. 実機が届く前にできること

1. M7 のボード定義と、表示なしのファームウェアを Zephyr でビルドする（UART、タイマー、ウォッチドッグ、`plat show`）。
2. Seeris の 2 枚重ねを組む。ホストでは動かないので、ビルドが通るところまでにする。
3. SM 設定のパッチと、ブートイメージを組むスクリプトを書く。

実機での順序は、AM62P の `docs/porting.md`「実機で検証する順序」と同じく、M7 単体、表示、A55 単体、リンク、GPU の順にする。

## 確かめていないこと

- Seeris のレジスタの詳細、FetchLayer のサブレイヤーの数、2 つの持ち主から重ねられるか（Reference Manual が要る）
- 電源投入から M7 が動くまでの時間、最初の点灯までの時間
- ROM が他方の eMMC ブートパーティションに切り替わるか
- SM の LM 定義にある `skip=1` の意味
- DSI-LVDS のオーバーレイが lpi2c4 を使う理由
- MCUXpresso の `imx95verdinevk`（NXP の Verdin EVK、Toradex は終了を告知済み）の表示用 I2C（LPI2C2）は、Toradex のキャリアには当てはまらない
- 読んだ Toradex datasheet は Rev 0.1（Preliminary）
