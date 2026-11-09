# 実機への移植（Verdin AM62P / Dahlia）

## ボード定義

- ボード `verdin_am62p`、A53 ターゲット（`verdin_am62p/am62p54/a53`）、AM62P54 SoC は [yakogl](https://github.com/signal-slot/yakogl) の `driver/` Zephyr module が定義する（`driver/boards/toradex/verdin_am62p`、`driver/soc/ti/k3`、A53 の SoC dtsi とキャリアの pinctrl もそちら）。このリポジトリは MCU R5F（`verdin_am62p/am62p54/mcu_r5f0_0`）だけを足す: `soc/ti/k3/soc.yml` の SoC 拡張（`extend: am62p54`）、`boards/toradex/verdin_am62p/` のボード拡張（`extend: verdin_am62p`）、`dts/arm/ti/am62p54_mcu_r5.dtsi`。同じ名前のボードを二つの module が定義すると Zephyr が止まるため（`docs/build.md`）。
- `soc/ti/k3/am62px/` の R5F 部分は Zephyr の `soc/ti/k3/common` を再利用する。AM62P の MCU/MAIN ドメインは J722S と同じ世代なので、R5F の dts は Zephyr の `ti/j722s_mcu_r5.dtsi` を include している。
- R5F の dts ではデモ入力の GPIO などキャリア固有部分をボード dts に置いてある。Mallow へ移る場合はそこを差し替える。

## 机上調査で確定した値

| 項目 | 値 | 出典 |
| --- | --- | --- |
| A53 のロード先 | 0x82000000（U-Boot `fatload mmc 1:1 0x82000000 zephyr.bin; go 0x82000000`） | Zephyr sk_am62 doc |
| TF-A / OP-TEE | 0x9e780000 / 0x9e800000（24 MiB）。先頭 32 MiB ではない | Verdin AM62P Linux DT |
| MCU R5F carve-out | vrings 0x9b800000（1 MiB）、firmware 0x9b900000（15 MiB、先頭に resource table） | `k3-am62p-ti-ipc-firmware.dtsi` |
| WKUP/DM R5F | 0x9c800000（1 MiB）+ 0x9c900000（30 MiB） | 同上 |
| 共有メモリ（本 PoC） | 0x9c600000、2 MiB（MCU firmware 領域の末尾。両コアで同じ物理アドレス） | 本 PoC の割り当て |
| mailbox | cluster 1（0x29010000）。A53 = user 0、GIC SPI 77。MCU R5F には user 2 の PEND 線だけが届き VIM 241 | Linux DT、TI `cslr_intr_mcu_r5fss0_core0.h` |
| MCU R5F TCM | ATCM 0x79000000 / BTCM 0x79020000（各 32 KiB）、sci-proc-id 0x03、dev-id 9 | Linux DT |
| コンソール | A53: main_uart0 = Verdin UART_3（SODIMM 147/149、GIC 178）。R5F: mcu_uart0 = Verdin UART_4（SODIMM 151/153、GIC 185、VIM 217） | Verdin DT、datasheet |
| MCU pinctrl | 0x04084000（0x88 bytes）。MCU_UART0_RXD pad 0x0014、TXD 0x0018、mux 0 | Verdin DT |
| SD_1 | sdhci1 @0x0fa00000、GIC 83、CD = main_gpio1 48（eMMC = sdhci0 @0x0fa10000） | Verdin DT |
| MCU R5F VIM（その他） | MCU_TIMER0 28、MCU_RTI0 30、DSS0 40/41、DSS1 92/93、DSI0 218、MCU_I2C0 197、MMCSD1 162 | TI SDK header |
| DSS/DSI | DSS0 0x30200000（GIC 84/85、OLDI/DPI）、DSS1 0x30220000（GIC 30）、DSI0 0x30500000（Cadence、GIC 86）、DPHY 0x301c0000。DSI は DSS1 VP1 から | TI Linux 6.12 DT |
| GPU | BXS-4-64 MC1、BVNC 36.53.104.796、0x0fd80000（0x80000）、GIC 241、power domains 237/242、800 MHz | Toradex datasheet、TI Linux DT |
| 7 インチ DSI ディスプレイ | Riverdi RVT70HSDNWCA0（1024×600、4 レーン DSI）。基板上に SN65DSI83（DSI→LVDS）、touch ILI2132A、いずれも I2C_2_DSI = main_i2c1（0x2c / 0x41）。backlight PWM_3_DSI（epwm0） | Toradex overlay、Riverdi datasheet |
| DSI Display Adapter | パッシブ（ブリッジなし） | Toradex datasheet |

未確定: mailbox cluster ごとの user 別 GIC SPI（TRM 未取得）、U-Boot からの MCU R5F の rproc ロード手順（AM62P 向けの記述を確認できず）。

## ブートフロー

AM62P のブートは ROM → tiboot3.bin（WKUP ドメインのコアで R5 SPL + TIFS）→ R5 SPL が DM firmware を WKUP R5F に、tispl.bin（TF-A/OP-TEE/U-Boot SPL）を A53 に起動する順である。「MCU R5F」（0x79000000、sci-proc-id 0x03）は DM R5F（0x78000000）とは別コアで、TI Linux SDK では A53 上の Linux remoteproc が `am62p-mcu-r5f0_0-fw` をロードする。MCU+ SDK の SBL stage 2 は HSM → MCU → A53 の順にコアを起動する。Linux を実行時に使わないので、次のいずれかを選ぶ。

1. U-Boot SPL/U-Boot の `rproc` で MCU R5F の Zephyr をロード・起動し、続いて A53 で U-Boot から Zephyr（`zephyr.bin` + `AARCH64_IMAGE_HEADER`）へ `booti` する。U-Boot は起動後に消える。
2. MCU R5F を先に起動し（U-Boot から）、MCU R5F の Zephyr が TISCI 経由で A53 を起動する。R5F から A53 側 Zephyr を起動する、という構成にそのまま対応する。A53 の secure world（TF-A）の扱いを決める必要がある。

どちらでも DM firmware（TI 配布、TI-TFL バイナリ）は残るため、SBOM で platform と分離して記載する。Zephyr の sk_am62 doc は A53 を `go`（raw binary）で起動しており、`booti` ではない。

## リンク（R5F ↔ A53）

`include/mcui/shm_link.h` の SPSC リング ×2 と mailbox doorbell。OpenAMP/RPMsg を使わないのは、R5F 側の依存を減らし、A53 が止まっても R5F 側の状態が壊れないようにするためである。

## SD カード

`main_sdhci1`（Verdin SD_1、0x0fa00000、GIC 83、CD = main_gpio1 48）を `sdhc0` alias にしてある。Zephyr の `ti,am654-sdhci` ドライバと `disk` サブシステムで `SD` ディスク名を与えれば、`sd_store.c` はそのまま動く（RAM ディスクと同じ FAT API）。

## 実機で検証する順序

1. R5F 単体: UART、timer、watchdog、`plat show`、TISCI（`TISCI: ...` ログ）
2. 表示: `docs/display-bringup.md` の手順（DSI、DSS1、SN65DSI83、安全帯の点灯）
3. A53 単体: UART、MMU、SMP、`mcui app load hello`
4. リンク: heartbeat が R5F に届く（`plat show` の `a53=alive`）、フレームが渡る（`plat dss`）
5. SD: `sd ls` で FAT が見える
6. GPU
