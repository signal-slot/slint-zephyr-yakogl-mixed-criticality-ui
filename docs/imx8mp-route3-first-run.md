# Verdin iMX8M Plus の route 3 を Supervisor で初めて起動するときの手順と予測

2026-11-14 時点で、この文書の内容は実機で一度も動かしていない。
ビルドとホスト試験で確かめたことと、yakogl のサンプルイメージが実機で示した値から導いた予測だけを書く。
予測には「未測定」と書き、根拠を添える。

対象は、`route3.conf` 付きの Supervisor、`CONFIG_MCUI_M7_TAKEOVER_AT_BOOT=y` の M7 ファームウェア、yakogl の second-stage loader の組である。
構成と設定は [build.md](build.md) の「route 3 の電源投入起動」にある。
ブートパーティションの配置、リカバリの元の記述は、yakogl の `docs/notes/imx8mp-direct-boot.md` にある。

## 書き込むもの

作るものは 3 つあり、最後の 1 つだけを実機に入れる。

1. Supervisor と M7 から loader のペイロードを作る。

   ```sh
   platform/fw_imx8mp/scripts/route3-payload.sh <yakogl> <Supervisor のビルド> <M7 のビルド> <出力>
   ```

   `stage2check: ok` と、ペイロードと `m7_boot.img` の sha256 が出る。
   圧縮はスクリプトが選び、選んだ組み合わせとブートイメージの上限までの余りを表示する
   （[build.md](build.md)）。2026-11-15 のビルドでは両方 LZ4 で 3,549,696 バイトだった。

2. ペイロードを埋め込んで loader をビルドする（yakogl のツリーと west workspace で）。

   ```sh
   west build -p always -b verdin_imx8mp/mimx8ml8/a53 -d <loader のビルド> \
       <yakogl>/driver/samples/zephyr/boot_stage2 -- -DBOOT_STAGE2_PAYLOAD=<出力>/stage2-showcase-route3.img
   ```

   確認用にビルドした loader は 3,227,740 バイトだった。

3. 実機のブートイメージの U-Boot 本体を loader と差し替える。
   実機の boot0 のダンプが要る（このリポジトリには無い）。

   ```sh
   <yakogl>/tools/x2-mkflash.py build --base <boot0 のダンプ> \
       --bl33 <loader のビルド>/zephyr/zephyr.bin --limit 0x3FDE00 -o <ブートイメージ>
   <yakogl>/tools/x2-mkflash.py info <ブートイメージ>
   ```

   `--limit 0x3FDE00` は、boot パーティション（4 MiB）の末尾にある U-Boot の環境変数の手前までを意味する。
   yakogl が実機から読んだ配置で計算すると、loader に使える枠は 3,686,288 バイトで、458,548 バイト余る。
   この計算は `x2-mkflash.py` で確かめていない（ダンプが無いため）。
   枠を超えたら `x2-mkflash.py` が断るので、そのときは [build.md](build.md) に書いた eMMC ソースの作業が先に要る。

## 実機での順序

最初は何も書き込まずに RAM から起動する。
キャリアのリカバリボタンを押したまま電源を入れ、USB のデバイス側コネクタをホストにつないで、ブートイメージを送る。

```sh
uuu -b spl <ブートイメージ>
```

SPL、TF-A、loader、Supervisor の順に進み、eMMC は変わらない。
次に電源を入れ直せば、元の起動に戻る。

RAM からの起動で期待どおりの絵が出たら、boot1 に書いて起動先を切り替える。
Torizon を起動した状態で行う。

```sh
echo 0 | sudo tee /sys/block/mmcblk2boot1/force_ro
sudo dd if=<ブートイメージ> of=/dev/mmcblk2boot1 bs=1M conv=fsync
sudo cmp -n <ブートイメージのバイト数> <ブートイメージ> /dev/mmcblk2boot1
sudo mmc bootpart enable 2 1 /dev/mmcblk2
```

boot0（Toradex のブートローダと U-Boot の環境変数）とユーザ領域には書かない。
書く前に boot0 と boot1 のダンプを取っておく。

## 期待する出力

Supervisor のコンソールは `zephyr,console` の UART3（Verdin の UART_3）である。
キャリアがこの UART を出していなければ、パネルの絵だけが結果になる。
loader は成功時に何も出さない。
Supervisor はこの設定で警告とエラーだけを出し、次の行を main ループから順に 1 回ずつ出す。

| 順 | 行 | 出る時点 | 期待する値 |
| --- | --- | --- | --- |
| 1 | `[YKWD] WDOG1 armed: WCR ... -> ..., expiry 60000 ms; fed every second, ...` | main ループの最初の周回 | `expiry 60000 ms`、`bound 0 s` |
| 2 | `[YKM7] image 1546608 bytes, 6 records, build 0x........: loaded and released in N ms (SiP rc 0, started 1)` | M7 が上がったあと | バイト数とレコード数は `route3-payload.sh` の出力と同じ。build は M7 のビルドの `zephyr/mcui_build_id.txt` と同じ。`SiP rc 0, started 1` |
| 3 | `[YKM7] status block +N ms, up +N ms after the release: build 0x........, status v10, boot_mark 0x1f` | 同上 | build が行 2 と同じ。`status v10`、`boot_mark 0x1f`（M7 が frame ループまで進んだ） |
| 4 | `[YKM7] panel: cold bring-up 0 in N ms; frames before it: ..., K dropped` | 最初のフレームがパネルに出たあと | 戻り値 0。リッチ UI のフレームがパネルより先にできたときは `the newest kept and published as it came up`（最初の絵はそのフレーム）、パネルのほうが先なら `none kept`。K はパネルより前にできて、より新しいフレームに置き換えられた数 |
| 5 | `[YKM7] first frame on the panel +N ms after the release: lcdif_flags 0x7, ring_verdict 7` | 同上 | `lcdif_flags 0x7`（走査中、M7 が所有、形状一致）、`ring_verdict 7`（フレームを受理） |
| 6 | `[YKTL] loader us: ...`、`[YKTL] a53 route 3 us: ...`、`[YKTL] m7 us: ...` | 同上 | 0 でない値。`m7 us` の `backlight` が、SPL がカウンタを動かしてから最初に光った絵までの時間 |
| 7 | `[YKTL] a53 us of the system counter (8000000 Hz): ...`、`[YKTL] a53 rich UI: ...`、`[YKTL] a53 shaders: ...` | 同上 | AM62P と同じ形式 |

行 2 と 3 の build が食い違うと、続けて `the M7 reports build ..., the image loaded is ...` というエラーが出る。
`the M7 core clock root was off (...); enabled` という警告が出ることがある。
TF-A は M7 のクロックに触らないので、止まっていれば Supervisor が有効にしたという報告であり、失敗ではない。

シェルの `mcui stats` には次の 2 行が出る。

```
link: frame ring, M7 up: published=... dropped=0 ... shown=... vsyncs=... m7-lost=0 ... m7-verdict=7
m7 start: up; image 1546608 bytes build 0x........; status +N ms, up +N ms, first frame +N ms; panel running, a frame was kept and published for it, frames before it dropped=0
```

`published` と `vsyncs` が毎秒約 60 ずつ増えていれば、リッチ UI がパネルの周期で出ている。
`m7-verdict` は M7 が status ブロックに書いた判定で、7 が受理、1 がフレーム待ち、2 が A53 の heartbeat 停止、5 がアドレスの拒否（アプリが止まっている間は Supervisor が意図して出す）、6 が古い ring、8 が別の ring version である。

パネルに出る絵は、電源投入からしばらく暗く、最初に光った時点でリッチ UI に M7 の安全レイヤ（速度の数字、ギア、テルテール、燃料）が重なっている。
値はその後も飛ばない。

## 時間の予測

すべて未測定である。
基準は、yakogl のサンプルイメージで 2026-11-08 に測った「電源投入から M7 の最初の絵がラッチされるまで 536.6 ms」である。
内訳の表はこのリポジトリからは参照できないので、差を足し引きした幅で書く。

| 区間 | 予測 | 根拠 |
| --- | --- | --- |
| loader（展開、消去、検査） | サンプルより 50 から 150 ms 長い | 展開後のバイト数が 6.8 MB から 10.4 MB（Supervisor の保存分 8.9 MB と M7 の 1.5 MB）に増える。deflate の入力も 2.14 MB から 3.15 MB に増え、SPL が eMMC から読む量も同じだけ増える。loader が消すゼロは 78.6 MB で、AM62P では同じ命令で 57 MB が 8 ms だった |
| Supervisor の入口から main() | サンプルと同程度 | `.bss` は loader が消す。サンプルは 40 MiB の消去を loader に移して 45 ms 減った。GPU ドライバの初期化は同じドライバである |
| M7 のロードとリリース（行 2 の N） | 10 から 25 ms | 1.5 MB の CRC-32、1.5 MB の非キャッシュ書き込み、3.3 MB の非キャッシュ消去。非キャッシュの書き込みはサンプルで 8 MiB が 10 ms だった |
| リリースから status ブロック（行 3） | 30 から 100 ms | M7 の Zephyr の起動と 3.2 MB の `.bss` の消去。サンプルでは測った記録が無い |
| リリースから M7 が上がるまで（行 3） | 100 から 300 ms | 2026-10-29 のサンプルで、M7 の起動から最初の flip まで約 290 ms。その後、起動時の塗りつぶし 105 ms と背景の描画 24 ms が外れている |
| パネルの立ち上げ（行 4 の N） | 約 100 ms | サンプルで約 95 ms。この設定はブリッジのリンク確認（約 6 ms）を残している |
| リリースから最初のフレーム（行 5 の N） | 300 から 1000 ms | サンプルは M7 の起動から約 450 ms で最初のフレームを出した（2026-10-29）。Supervisor はその前にアプリのパッケージの検証とロードを行い、リッチ UI はクラスターと医療モニターの 2 画面分を構築する。AM62P の同じリッチ UI は、R5F の起動から 659 ms で最初のフレームがラッチされた（2026-11-12、ウォームブート、GPU は別） |
| 電源投入から最初に光る絵（行 6 の `m7 us: backlight`） | 0.7 から 1.3 秒 | 536.6 ms に上の差を足した幅 |

M7 は自分の起動から 2 秒（`CONFIG_MCUI_M7_FIRST_FRAME_WAIT_MS`）だけ最初のフレームを待つ。
行 5 の N がこれを超える場合、M7 は黒の上に安全レイヤだけを出してバックライトを点け、リッチ UI はあとから加わる。

## 予測と違ったときの意味

| 見えるもの | 意味 | 次に見るもの |
| --- | --- | --- |
| 暗いまま、コンソールにも何も出ない | Supervisor の main ループより前で止まっている（SPL、TF-A、loader、カーネルの起動）。loader は version 3 のペイロードをこのボードで読んだことがない | loader を `CONFIG_BOOT_STAGE2_PROGRESS_LOG=y` でビルドし直す |
| `[YKWD] WDOG1 NOT ARMED ...` が繰り返す | WDOG1 を arm できず、Supervisor が自分でリセットしている | 行の `refusal` と `WCR` の値（yakogl の `yd_imx_wdog_arm` の拒否理由） |
| 約 60 秒ごとにリセットする | WDOG1 は arm できたが給餌されていない（カーネルのタイマーが止まった） | 行 1 の `fed ... so far` |
| パネルが上がった時点（起動の直後）から、黒く光るパネル。`NO M7: not started: ...` | M7 を放す前に止めた。理由が続く: イメージが無い（アドレスの不一致、loader がセグメントを置いていない）、ヘッダやデータの破損、TCM の読み戻しの不一致（アドレスと値が出る）、リリースの失敗（`SiP start returned`） | ペイロードの `stage2check` の一覧と `CONFIG_MCUI_M7_BLOB_ADDR` |
| 約 3 秒後に、黒く光るパネル。`NO M7: stopped again: the M7 did not come up in time (... status block never seen ...)` | M7 を放したが、status ブロックが出なかった。M7 が ITCM のベクタから DDR のコードへ進めていない | `SiP rc`、`started`、M7 のクロックの警告の有無 |
| 同じ行で `status block seen` | M7 の main() は動いたが、frame ループに入る前に止まった | Torizon に戻して M7 の status ブロックの `boot_mark`、`fatal_*`、コンソールリングを読む |
| 暗いまま、`NO M7: stopped again: the panel did not come up` と `the panel did not come up (rc)` | パネルの立ち上げが失敗した。M7 は LCDIF を読む前に止めてある | 表示ドライバのエラー行（ブリッジ、DSIM、電源ドメイン） |
| `M7: runs another map; this image publishes nothing to it` | M7 のビルドが別のマップか別の ring version | M7 と Supervisor を同じツリーからビルドし直す |
| 最初に安全レイヤだけが黒の上に出て、あとからリッチ UI が加わる | リッチ UI の最初のフレームが M7 の 2 秒の期限より遅い。または A53 の heartbeat が 1.5 秒以上空いた（`m7-verdict=2` を経由する） | 行 7 の `a53 rich UI` の各時刻 |
| 絵は出るが、行 4 の K が大きい | リッチ UI のほうがパネルよりずっと先に用意できた。パネルを待つあいだに新しいフレームで置き換えた数であり、故障ではない（最後の 1 枚はパネルが上がった時点で出す） | 行 6 の `panel start` と `on` |
| 絵が止まり、`mcui stats` が `M7 lost` | M7 が動作中に止まった。Supervisor は再起動しない | M7 の status ブロック |
| 安全レイヤの無いリッチ UI が光って見える | 設計上は起きない（Supervisor はパネルへ出す経路を持たず、LCDIF は M7 だけが切り替える）。起きたら不具合である | `mcui stats` の 2 行 |

ホスト試験が答えていないことは、この起動で初めて決まる。
TF-A の SiP 呼び出しが Supervisor から通ること、TCM への書き込みと読み戻し、SMP 4 コアと `CONFIG_FPU_SHARING` の組み合わせ、ボード層無しでの GC7000 ドライバの初期化、GPU が carveout の外の ring バッファへ描けること、500 µs のポーリングで vsync に間に合うこと、loader の version 3 とゼロ消去がこのボードで動くこと、WDOG1 の arm と給餌である。

## 戻し方

- RAM からの起動は何も書いていないので、電源を入れ直せば戻る。
- boot1 に書いたあとで Torizon が起動できる場合は、`sudo mmc bootpart enable 1 1 /dev/mmcblk2` で boot0 からの起動に戻す。
- この経路では Linux が起動しないので、boot1 から起動している間は上の方法が使えない。
  キャリアのリカバリボタンを押したまま電源を入れ、`uuu -b spl <boot0 のダンプ>` で Toradex のイメージを RAM から起動する。
  その U-Boot が Torizon を起動するので、そこから `mmc bootpart enable 1 1 /dev/mmcblk2` を実行する。
  U-Boot のプロンプトで止めた場合は `mmc partconf 2 1 1 0` で同じ切り替えになる。
- boot1 の内容を戻すには、Torizon から `force_ro` を 0 にして、保存しておいた boot1 のダンプを `dd` で書く。
- WDOG1 によるウォームリセットのあとに direct イメージが自力で戻るかどうかは、yakogl でも観察されていない。
  暗いまま戻らなければ電源を入れ直す。
