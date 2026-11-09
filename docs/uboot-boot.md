# U-Boot から Zephyr（A53 Supervisor + MCU R5F firmware）を起動する

2026-09 に通した経路の記録。イメージのアドレスは当時のもので、今のリッチ UI 構成（`kexec.conf;richui.conf`、
R5F の TCM ブロブ 0x90c00000）とは違う。今の手順は `docs/build.md` の「実機フルスタック」と `README.md`。

Torizon の U-Boot（2024.04-ti）には `rproc` コマンドが無いので、U-Boot は DDR にイメージを置くだけにし、
R5F の起動は A53 Supervisor が TISCI で行う（`supervisor/core/r5_boot.c`、`CONFIG_MCUI_R5_BOOT`）。

## 配置

```sh
python3 sdk/tools/r5split.py build/fw_verdin/zephyr/zephyr.elf build/fw_verdin/blobs
scp build/fw_verdin/blobs/r5_{ddr,tcm}.bin build/sup_verdin/zephyr/zephyr.bin torizon@<board>:/home/torizon/
# ボード（root は特権コンテナ経由）: eMMC ルート直下 /sysroot/mcui/ に置くと U-Boot の ext4load で読める
cp r5_ddr.bin r5_tcm.bin /sysroot/mcui/; cp zephyr.bin /sysroot/mcui/zephyr_a53.bin
```

| ファイル | DDR 配置 | 意味 |
|----------|----------|------|
| r5_ddr.bin | 0x9b900000 | R5F イメージ（リソーステーブル、RAM コンソール、コード）。Linux の R5F carveout 内 |
| r5_tcm.bin | 0x9b880000（ステージング） | R5F アドレス 0（BTCM、loczrama=0）に置くスプリングボード。Supervisor が 0x79020000 へコピー |
| zephyr_a53.bin | 0x82000000 | Supervisor（AARCH64 Image ヘッダ付き、`booti`） |

## U-Boot コンソール（X18 USB DEBUG、UART_3 = 115200）

autoboot を止めて:

```
# プロンプトは "Verdin AM62P # "。eMMC は mmc 0、SD は mmc 1。
# U-Boot は Linux DT の reserved-memory（R5F carveout）への直接ロードを拒否するので、
# 一旦 0xa0000000 に読んで cp.b で置く。
ext4load mmc 0:1 0xa0000000 /mcui/r5_ddr.bin; cp.b 0xa0000000 0x9b900000 ${filesize}
ext4load mmc 0:1 0xa0000000 /mcui/r5_tcm.bin; cp.b 0xa0000000 0x9b880000 ${filesize}
ext4load mmc 0:1 0x82000000 /mcui/zephyr_a53.bin
# booti は text_offset=0 のイメージを 0x80000000（TF-A）へ移動してしまい起動しない。go を使う。
dcache off; icache off; go 0x82000000
```

`scripts/uboot-serial.py /dev/ttyUSB0 wait-prompt` → `scripts/uboot-serial.py /dev/ttyUSB0 cmd "<上の各行>"` で自動化できる。
eMMC の U-Boot 環境（`bootcmd`）は書き換えない: コンソール無しで起動不能になった場合の復旧手段が無いため。
恒久化は、まず上記が安定してから `boot.scr` の差し替えで行う。

## 期待されるログ

- UART_3: Zephyr Supervisor のバナー、`r5_boot: TCM loaded ...`, `MCU R5F released`
- UART_4: R5F firmware の `TISCI: ...`, `DSS ready`, `SN65DSI83 up`（fw は UART_4 コンソール構成）

## 結果（2026-09-05）

`scripts/uboot-boot-zephyr.sh --reboot torizon@<board>` で Linux から再起動→U-Boot 捕捉→両イメージロード→`go` まで自動化。
A53 Supervisor が起動（4 コア）、TISCI で MCU R5F を起動（クラスタ 7・コア 9・proc 3、`SINGLE_CORE|BTCM_EN` /
`~TEINIT ~ATCM_EN ~TCM_RSTBASE`、HALT→リセット解除→BTCM 転送→HALT 解除）。R5F firmware は UART_4 に
ログ、DSS1 VP2→DSI→SN65DSI83→パネル、mailbox + 共有メモリのリンクが `a53=alive`。A53 シェルで
`mcui app load cluster` すると A53 の cluster アプリのフレームが R5F の安全層の下に合成表示された
（当時の cluster アプリは自分で描いていた。今の `apps/cluster` は何も描かず、A53 の絵はリッチ UI（`richui.conf`）が描く）。

シリアル: X18 の FT4232HL は `/dev/serial/by-id/usb-Toradex_AG_Dahlia_<rev>_<serial>-if03-port0` が UART_3（A53/U-Boot）、
`-if02-port0` が UART_4（R5F）。`/dev/ttyUSBn` の番号は再列挙で変わるので by-id を使う。スクリプトはこの接頭辞（`-ifNN-port0` の前まで）を
環境変数 `BOARD_UART` で受け取る。`--reboot` はボードの sudo パスワードを `BOARD_PW` で受け取り、ssh は鍵でログインする。

ハマりどころ:
- `booti` は AARCH64 ヘッダの text_offset=0 を見て 0x80000000（TF-A）へ移動してしまう → `dcache off; icache off; go 0x82000000`。
- `ext4load` は Linux DT の reserved-memory へ直接ロードできない → 0xa0000000 に読んで `cp.b`。
- Zephyr secure proxy ドライバの割り込み名は `rx_<channel>`（`rx_12`）。TISCI 初期化は mbox より後（priority 45）。
- TI K3 pinctrl の Zephyr ドライバは 1 ノード 1 パッド。`pinmux` に 2 本書くと 2 本目が無視される（I2C1 SDA が未設定でブリッジ無応答になった）。
- パネル基板のブリッジは PWR_DN#/RESET 解放後 50 ms 程度で応答。タッチドライバ（ILI2132A）が共有リセットをパルスするので、パネル初期化はその後（priority 95）。
- autoboot の窓は 1 秒。再起動を出す前に捕捉プロセスを起動しておく。

## 電源投入で自動起動（永続化, 2026-09-06）

電源サイクルのたびに手動でロードしなくて済むよう、U-Boot の `bootcmd` を **Zephyr を直接ロードして `go` する**
コマンドに置き換えた（Linux から `fw_setenv` で設定、eMMC の U-Boot 環境に永続化）。元の値は `bootcmd_orig` に退避。
Zephyr イメージが見つからなければ `; bootflow scan -b` で Torizon Linux にフォールバックする（文鎮化しない）。

```sh
# 設定内容（scripts/… ではなく Linux 上の fw_setenv で投入済み）
bootcmd      = ext4load .../r5_ddr.bin && cp.b ... && ext4load .../r5_tcm.bin && cp.b ... \
               && ext4load .../zephyr_a53.bin && dcache off && icache off && go 0x82000000 \
               ; echo Zephyr images not found, booting Linux ; bootflow scan -b
bootcmd_orig = bootflow scan -b
bootdelay    = 0     # 最速。U-Boot に戻すには CR を連打して捕捉（下記）
```

これで **電源投入 → U-Boot → Zephyr → Supervisor が cluster を自動起動 → フルメーター**（2026-09-06 当時の構成）。Torizon のスプラッシュや
黒画面（Linux で表示クライアントが無い状態）は経由しない。Supervisor は起動時に組込み cluster を自動ロードする
（`CONFIG_MCUI_AUTOSTART_APP="cluster"`）。R5F は初回起動時（まだアプリが一度も生きていない間）、安全層に
**メーターの外枠（背景・目盛り・数字・現在値）をフル描画**するので、最初に見えるフレームからメーターとして成立する。

### Linux に戻す / イメージを更新する

`bootcmd` が Zephyr を直接起動するので、Linux に入るには U-Boot を捕まえて元の bootcmd を実行する:

```sh
scripts/uboot-boot-linux.sh --reboot torizon@<board>   # U-Boot を CR 連打で捕捉→ run bootcmd_orig → Linux
# Zephyr 実行中は --reboot が使えない（ssh 不可）ので、Zephyr シェルに 'kernel reboot cold' を送ってから
# scripts/uboot-boot-linux.sh（--reboot 無し）で捕捉する。以後は従来どおり scp/install→再起動で Zephyr 自動起動。
# bootdelay=0 でも U-Boot は一度キー入力を確認するので、CR を連打すれば確実に捕捉できる。
```

永続設定を完全に元へ戻す（Linux 上）:

```sh
fw_setenv bootcmd 'bootflow scan -b'
```

### 起動時間（2026-09-06 実測, bootdelay=0）

**重要な短縮（~7s→~3.5-4s）**: R5F の .bss が ~4.9MB（DSS 安全層フレームバッファ safety_fb0/fb1 が各 2.4MB）で、Zephyr の z_bss_zero がキャッシュ有効化前にこれを 0 クリアするため、A53 が R5F のリセットを解除してから R5F が実際に走り出すまで **3.26s** かかっていた。両バッファを `__noinit`（ドライバが init で memset するので安全）にして **3.26s→0.003s**。A53 SPL から: Zephyr +2.75s、DSS ready +2.93s、パネル(SN65DSI83) +3.06s。教訓: R5F では大きなバッファを .bss に置かない（__noinit）。


電源投入からメーター表示まで約 **2.9 秒**（U-Boot SPL→Zephyr バナー 2.75 s、Zephyr→アプリ RUNNING 0.11 s）。
残りはほぼ SoC ファームウェア（SPL・DDR トレーニング・HS-FS 認証・ATF・OP-TEE・2 段目 SPL・U-Boot 本体・
ネット PHY プローブ）で、U-Boot/TIFS を作り直さない限り削れない（1 秒以内は AM62P では不可）。削れたのは
bootdelay の 1 秒と、Linux 経由をやめた分。Zephyr 側は 0.11 s と十分速い。

### 新イメージの書き込みに Linux が要る理由

イメージは eMMC の ext4（/mcui, mmcblk0p1）にあり、これを書けるのは Linux だけ。U-Boot のイーサネット
（PHY）が本ボードで動かず（"Could not get PHY"）、USB ストレージも未設定なので、U-Boot からの tftp+ext4write
や fatload は使えない。よって更新は「U-Boot 捕捉→ Linux →scp/cp」の経路になる（1 往復 ~30 s）。回避したい場合の
選択肢: (1) U-Boot のイーサネットを直す→ tftp、(2) 画像を FAT パーティションに置き U-Boot/fatfs で書く、
(3) A53 Zephyr Supervisor に画像受信＋eMMC 書き込み機能を足す（いずれも別作業）。