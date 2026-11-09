# MCU R5F bring-up from Linux remoteproc（Verdin AM62P, Torizon OS 7.6.1）

2026-09-05 に実機で通した手順と、その過程で見つかった落とし穴。最初の関門
（R5F 上で Zephyr が起動し TISCI が応答する）はこの方法で通過した。

## 使い方

```sh
source scripts/env.sh
west build -p always -b verdin_am62p/am62p54/mcu_r5f0_0 -d build/fw_verdin_rproc \
    platform/fw -- -DEXTRA_CONF_FILE=bringup-rproc.conf
scp build/fw_verdin_rproc/zephyr/zephyr.elf torizon@<board>:/home/torizon/am62p-mcu-r5f0_0-fw
```

ボード側（torizon ユーザーは docker グループなので root は特権コンテナ経由で取る。イメージは nsenter を含むものなら何でもよく、以下では debian）:

```sh
docker run --rm --privileged --user 0 --pid=host debian nsenter -t 1 -m -u -i -n -- sh -c '
  cp /home/torizon/am62p-mcu-r5f0_0-fw /var/lib/firmware/am62p-mcu-r5f0_0-fw
  echo -n /var/lib/firmware > /sys/module/firmware_class/parameters/path   # /lib/firmware は read-only
  echo start > /sys/class/remoteproc/remoteproc0/state
  sleep 5; cat /sys/kernel/debug/remoteproc/remoteproc0/trace0'          # RAM コンソール
```

`bringup-rproc.conf` は Linux と共有する資源（表示、I2C1、UART_4、WDT、IPM）を全て切り、
コンソールを RAM コンソール（0x9b910000、64 KiB）にして remoteproc の trace0 として公開する。
`bringup-display.conf` は同じ土台で R5F 側の表示スタック（DSS1/DSI/DPHY/SN65DSI83/I2C1）を有効にする。

## 実測で確定したこと

| 項目 | 値 |
|------|----|
| TISCI | secure proxy thread rx 18 / tx 19、host 30 で応答。SYSFW 11.2.5 (Fancy Rat) ABI 4.0 |
| MCU_TIMER0 | TISCI device 35、clk 2 = 25 MHz。Linux は reserved にして電源 OFF のまま → R5F 側で ON にする |
| DM timer | TSICR.POSTED=1 で起動。posted mode だと連続 TCLR 書き込みが落ち CE が立たない → non-posted に切替 |
| VIM | 0x07ff0000（PID 0x60900001）。remoteproc 再起動で VIM はリセットされない → 起動時に全 enable クリア + EOI |
| キャッシュ | CACHE_MANAGEMENT 無しでは I/D キャッシュ OFF（spin 2M 回 1.26 s）。ON で 27 ms |
| MPU | DDR は既定で XN。ATCM のスプリングボードで全リージョンを設定し、Zephyr の ARM_MPU は使わない（MPU を一旦無効にする再設定で DDR が XN になり死ぬ） |
| DSS1 の DSI 出力 | **VP2**（0x3022b000）+ vidl1 + ovr2。TISCI clk 232:4 をピクセルクロックに直接設定（51.302 MHz）。TIMING_H 0x09f09f04 / TIMING_V 0x01700c09 は display_calc の期待値と一致 |
| DSS1 電源 | power-domains 232 と 244 |
| DSI / DPHY | dev 231（clk 2 pclk, 5 sysclk 250 MHz）、dev 238（psm clk 16 = 16 MHz、pll_ref clk 1 ← clk 2 25 MHz）。Cadence DSI ID 0x948490d0 |
| mailbox | Linux mbox-mcu-r5-0: A53 tx = queue 1、rx = queue 0。R5F は queue 1 受信 / queue 0 送信 |

## 落とし穴

- **remoteproc の stop**: TI の k3_r5 ドライバは停止前に RP_MBOX_SHUTDOWN (0xFFFFFF14) を送り
  RP_MBOX_SHUTDOWN_ACK (0xFFFFFF15) を待つ。firmware が応答しないと「timeout」の後に強制停止、
  応答すると即停止。ただし **1 回 stop/start した後の 2 回目の stop は `mbox_send_message failed: -22`
  で必ず失敗**する（ドライバ側の mailbox チャネル再取得の問題）。2 回目以降の差し替えは再起動が必要。
  `k3_r5_rproc` ドライバの unbind はカーネルパニックで再起動になるので使わない。
- **ISR 内で停止しない**: shutdown 応答後に ISR 内で `wfi` ループすると VIM に active IRQ が残り、
  次のインスタンスでタイマー割り込みが一切届かない。スレッドで ack → 停止する（`rproc_mbox.c`）。
- **リソーステーブル**: Zephyr の `OPENAMP_RSC_TABLE` は open-amp モジュール前提。`soc/ti/k3/am62px/rsc_table.c`
  が自前の最小テーブル（trace エントリ = RAM コンソール）を `.resource_table` に置く。
- **RAM コンソール**: Linux は C 文字列として読むので先頭に NUL を書かない。MPU で non-cacheable にする。
  `/dev/mem` で DDR carveout は読めない（SIGBUS）。
- **/tmp は再起動で消える**: firmware は /home/torizon に置く。

## 第二ゲート（表示）の手順

```sh
west build -p always -b verdin_am62p/am62p54/mcu_r5f0_0 -d build/fw_verdin_display \
    platform/fw -- -DEXTRA_CONF_FILE=bringup-display.conf
```

ボード側は Qt デモを止め（`docker update --restart=no dials && docker stop dials`）、
`echo 20010000.i2c > /sys/bus/platform/drivers/omap_i2c/unbind` で I2C1 を Linux から外してから
firmware を start する。tidss は unbind も `modprobe -r` もカーネルパニックになるので触らない
（fb の利用者がいなければレジスタは R5F が上書きして問題ない）。バックライトは Linux 側の
`/sys/class/backlight/backlight-verdin-dsi` のまま使う。
Qt デモに戻すには `docker update --restart=always dials && docker start dials` のうえ再起動。
