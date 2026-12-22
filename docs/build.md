# ビルドと実行

## 前提

- Zephyr 4.4.99（`west.yml` で固定した commit）と Zephyr SDK（aarch64-zephyr-elf, arm-zephyr-eabi）
- Python 3 と `cryptography`（Ed25519 署名に使用）
- QEMU（`qemu-system-aarch64`, `qemu-system-arm`）

新規 workspace を作る場合:

```sh
west init -m <このリポジトリ> --mr main mcui-ws
cd mcui-ws && west update && west zephyr-export
pip install cryptography
```

既存の Zephyr workspace を使う場合は、`ZEPHYR_WORKSPACE`（必須）、`ZEPHYR_SDK_INSTALL_DIR`、`MCUI_SLINT_DIR`、west workspace の外では `MCUI_HWLAYER_DIR`（[hwlayer-manager](https://github.com/signal-slot/hwlayer-manager) のチェックアウト。MCU のファームウェアが表示をこの合成エンジン経由で出す。workspace では `west update` が `modules/lib/hwlayer-manager` に置き、ビルドがそこを見つける）、実 GPU 構成では `YAKOGL_DIR`（[yakogl](https://github.com/signal-slot/yakogl) のチェックアウト）を設定してから `scripts/env.sh` を `source` する（各変数の意味は `scripts/env.sh` の先頭）。このリポジトリは Zephyr module（`zephyr/module.yml`）で、各アプリの `CMakeLists.txt` が自分自身を `ZEPHYR_EXTRA_MODULES` に追加するため、`west build` にモジュール指定は不要である。FAT ファイルシステムだけは Zephyr の `fatfs` module が必要で、workspace に無い場合は `MCUI_EXTRA_MODULES` で場所を渡す。

### 実機ボード（Verdin AM62P / Verdin iMX8M Plus）と yakogl

実機ボード向けのビルド（`verdin_am62p/...`、`verdin_imx8mp/mimx8ml8/a53`）には、R5F 向けも含めて yakogl の Zephyr module が要る。`scripts/env.sh` は `YAKOGL_DIR` があれば `MCUI_EXTRA_MODULES` を `<fatfs>;$YAKOGL_DIR/driver;$YAKOGL_DIR` にする（yakogl の README の「Zephyr: add this directory and driver/ to ZEPHYR_EXTRA_MODULES」の形）。

- Verdin AM62P のボード `verdin_am62p`、その A53 ターゲット `verdin_am62p/am62p54/a53`、AM62P54 SoC（シリーズ `am62px` の Kconfig と A53 クラスタ）は yakogl の `driver/` module（`driver/boards/toradex/verdin_am62p`、`driver/soc/ti/k3`）が定義する。このリポジトリは MCU R5F だけを足す: `soc/ti/k3/soc.yml` が SoC を `extend` して `mcu_r5f0_0` クラスタを加え（R5F のソースは `soc/CMakeLists.txt` から）、`boards/toradex/verdin_am62p/board.yml` がボードを `extend` して R5F ターゲット `verdin_am62p/am62p54/mcu_r5f0_0` の dts/defconfig を置く。
- 以前はこのリポジトリにも `name: verdin_am62p` のボードと AM62P54 SoC の写しがあり、両方の module を入れると Zephyr が `Board(s): {'verdin_am62p'}, defined multiple times` で止まっていた。
- Verdin iMX8M Plus の A53 ターゲットは Zephyr の M7 専用ボードを yakogl が `extend` したもの（dts、defconfig）。このリポジトリの `boards/toradex/verdin_imx8mp/` は同じボードの拡張で、kexec 後の GICv3 EOI モードを戻す `board_a53.c` だけを足す（同名の dts と defconfig を二つの拡張が持つと、module の順で決まる形で混ざるため写しは置かない）。

## Supervisor（A53）

```sh
source scripts/env.sh
west build -p always -b qemu_cortex_a53 -d build/sup supervisor -- \
    -DZEPHYR_EXTRA_MODULES="$MCUI_EXTRA_MODULES"
scripts/run-qemu.sh build/sup          # 対話シェル。終了は Ctrl-A x
```

- 同梱するアプリは `supervisor/CMakeLists.txt` の `MCUI_APPS` で決まる。`apps/<name>/` の `main.c` と `app.json` からビルドし、チェックアウトの開発用鍵 `sdk/keys/dev_ed25519.pem`（無ければ最初のビルドで作られる、`docs/security.md`）で署名して `build/sup/apps/<name>.pkg` を出力し、イメージに埋め込む。
- 初回起動時（RAM ディスクが空のとき）に `CONFIG_MCUI_PROVISION_APPS`（既定 `hello`）を SD 相当領域へ書き出す。デモを起動するには `-DCONFIG_MCUI_PROVISION_APPS=\"cluster\"` を付けてビルドする。
  `cluster` は何も描かないアプリで、燃料と走行距離を読む。パネルに触れると（QEMU では `mcui touch <x> <y>`）、わざと panic して fault する（`apps/cluster/src/lib.rs`）。燃料 0 mL では fault しない。
- 実機向け（コンパイル確認のみ）: `west build -b verdin_am62p/am62p54/a53 -d build/sup_verdin supervisor -- -DZEPHYR_EXTRA_MODULES="$MCUI_EXTRA_MODULES"`。ボード設定（`supervisor/boards/verdin_am62p_am62p54_a53.conf`）は GPU サービスを YakoGL で動かす（`CONFIG_YAKOGL=y`、yakogl の PowerVR ドライバ `CONFIG_YAKOGL_DRV_GPU_PVR` はボードの GPU ノードで既定 y）。PowerVR ドライバは yakogl の gitignore されたファームウェア `driver/src/fw/pvr_fw_blob.h`（yakogl の `driver/tools/mkfwblob.sh` が実機の `rgx.fw` から作る）が無いとコンパイルできないので、それが無いホストでは `-DCONFIG_YAKOGL=n -DCONFIG_YAKOGL_DRV_GPU_PVR=n` を足してソフトウェアの GPU サービスでビルドする（CI はこの形）。

- `memcpy`、`memmove`、`memset` はツールチェインの C ライブラリ（picolibc）の速度優先ビルドのものをリンクする
  （`CONFIG_MCUI_LIBC_FAST_MEM`。i.MX8MP と QEMU では既定 y、AM62P では既定 n。`supervisor/CMakeLists.txt` と `supervisor/core/Kconfig`）。
  何もしないと、この 3 つは速いものにならない。
  リッチ UI 付きのイメージでは、リッチ UI の Rust アーカイブ（`libmcui_rich_ui.a`）が持つ compiler_builtins の
  弱いシンボルが C ライブラリより先にリンクされ、C のコードも含めてイメージ全体がそれを使っていた
  （1 回に 8 バイト。コピー元とコピー先の境界がずれるとバイト単位の組み立てになる）。
  リッチ UI が無いイメージでは C ライブラリのものになるが、`CONFIG_SIZE_OPTIMIZATIONS` のリンクは `-Os` 付きなので
  サイズ優先の picolibc が選ばれ、その `memcpy` と `memset` は 1 回に 1 バイトである。
  このオプションは、速度優先の `libc.a` から 2 つのオブジェクト（`memcpy.S.o`、`memset.S.o`。Arm のアセンブリ）を
  取り出してアプリのオブジェクトとしてリンクする。C ライブラリのほかの部分と最適化レベル（`-Os`）は変わらない。
  `CONFIG_SPEED_OPTIMIZATIONS` でも同じルーチンになるが、C のコード全体が `-O2` になってイメージが増える
  （i.MX8MP のブートイメージの余りは約 50 KiB）。
  このルーチンは境界に揃わないアクセスをするので、Device メモリ（`K_MEM_CACHE_NONE`）として map した領域には
  使えない（アラインメントフォールトになる）。
  このため、このオプションが有効なとき AM62P の共有メモリ（`link_ipm.c`）は Normal non-cacheable で map する。
  無効なときは従来どおり Device メモリ（`device_map()`、`K_MEM_CACHE_NONE`）で map する。
  Normal non-cacheable の写像は AM62P の実機でまだ動かしていないので、AM62P の既定は n にしてある。
  既定のままの AM62P のイメージは、オプションを入れる前のビルドと `zephyr.bin` が同一である。
  レジスタは従来どおり `sys_read32()`／`sys_write32()` で読み書きする。
  ビルドしたイメージの `nm` で `memcpy` と `memmove` が同じアドレスの 556 バイト、`memset` が 260 バイトであることを
  確認した（以前は QEMU で 32 バイトのバイトループ、実機向けでは compiler_builtins への 4 バイトの分岐）。
  実機では未確認である。

## QEMU の画面とタッチ

`gui.conf` を足すと、合成結果を QEMU の ramfb（1024×600）に出し、virtio タブレットからタッチを受ける。

```sh
west build -p always -b qemu_cortex_a53 -d build/sup_gui supervisor -- \
    -DZEPHYR_EXTRA_MODULES="$MCUI_EXTRA_MODULES" -DEXTRA_CONF_FILE=gui.conf \
    -DCONFIG_MCUI_PROVISION_APPS=\"cluster\"
scripts/run-qemu.sh build/sup_gui --gui            # SDL ウィンドウ。マウスでタッチ
scripts/run-qemu.sh build/sup_gui --headless-gui   # 画面なし。QEMU monitor/QMP を開く
scripts/screenshot.sh out.png                      # headless の画面を PNG に
scripts/qemu-touch.sh 800 495                      # headless に座標指定でタップ
```

`run-qemu.sh` は `-global virtio-mmio.force-legacy=false` を付ける。Zephyr の virtio ドライバは legacy 版の virtio-mmio を拒否する（`Invalid version 1`）。`gui.conf` は input スレッドの優先度をアプリと compositor より上げている。QEMU では CPU が飽和するため、既定の優先度だとタッチが届かない。

## Slint アプリ（Rust）

`apps/slint_demo` は Rust `no_std` + Slint software renderer のアプリで、C の SDK ランタイムと部分リンクして 1 つのパッケージになる。

前提: `rustup target add aarch64-unknown-none`、Slint のチェックアウト（west workspace では `modules/lib/slint`、それ以外は `MCUI_SLINT_DIR`）。

```sh
west build -p always -b qemu_cortex_a53 -d build/sup_slint supervisor -- \
    -DZEPHYR_EXTRA_MODULES="$MCUI_EXTRA_MODULES" -DEXTRA_CONF_FILE=gui.conf \
    -DMCUI_RUST_APPS=slint_demo -DCONFIG_MCUI_PROVISION_APPS=\"slint_demo\"
scripts/run-qemu.sh build/sup_slint --gui
```

初回は cargo が Slint コンパイラをホスト向けにビルドするので数分かかる。`gui.conf` はアプリ heap を 4 MiB、スタックを 64 KiB、LLEXT heap を 4 MiB、system heap を 8 MiB に広げている（パッケージは約 1 MiB）。

## Platform Firmware（R5F）

```sh
west build -p always -b qemu_cortex_r5 -d build/fw_r5 platform/fw
west build -d build/fw_r5 -t run
west build -p always -b verdin_am62p/am62p54/mcu_r5f0_0 -d build/fw_verdin platform/fw -- \
    -DZEPHYR_EXTRA_MODULES="$MCUI_EXTRA_MODULES"   # ボードと SoC は yakogl の driver/ module
```

Platform Firmware の Slint（R5F の安全レイヤ）は `-Z build-std` を使う。その cargo 呼び出しにはビルドが `RUSTC_BOOTSTRAP=1` を付けるので stable で通る。`rust-src` コンポーネントが要る（`rustup component add rust-src`）。

## シェルの主な操作

```
mcui app list                      スロットの状態
mcui app load <variant>            埋め込みパッケージを直接ロード（SD を経由しない）
mcui app stop|start|unload <id>
mcui sd ls                         SD の内容
mcui sd stage <variant> <id> <a|b> SD のスロットへパッケージを書く（＝カード上のファイル交換）
mcui sd activate <id> <a|b>        起動スロットを切り替え（trial 開始）
mcui sd reload <id>                SD から読み直して起動
mcui plat show                     platform 側のセンサーと警告
mcui plat fuel 0 | nozzle in | accel 80 | lead 2 off | sim off ...
mcui display dump                  合成結果の ASCII ダンプ
mcui stats                         ロード回数、回収回数、heap
```

## 自動試験

```sh
scripts/run-tests.sh                 # twister: tests/ 配下を qemu_cortex_a53 と native_sim で実行
```

| スイート | プラットフォーム | 内容 |
| --- | --- | --- |
| `tests/pkg` | native_sim, qemu | 形式、署名、改ざん、ABI 検査 |
| `tests/platform_core` | native_sim, qemu | 燃料モデル、電極外れ、heartbeat 喪失、安全表示 |
| `tests/supervisor` | qemu_cortex_a53 | 署名拒否、ABI 拒否、非特権実行、不正メモリ、MMIO、スタック溢れ、capability、終了通知、ゼロ除算と入力連動再試行、40 回の crash/reclaim で heap 不変、crash loop 検出 |
| `tests/sd_update` | qemu_cortex_a53 | SD 起動、書き換えなし交換、署名不正時のフォールバック、trial 中 crash loop の rollback、アプリデータ領域 |
| `tests/link_ring` | native_sim | Supervisor の frame ring producer（`supervisor/core/link_ring_core.c`）を M7 の consumer（`platform/fw_imx8mp/src/app_frame.c`、`frame_policy.c`）と 1 つのメモリブロック上で動かす。publish と shown、バッファ再利用の規則、双方向の heartbeat 喪失、車両ページからスナップショットへの写像、別のマップや別の ring version の M7、連番の折り返し、link の準備が終わる前に求められたバッファと渡されたフレーム（保持され、失われない） |
| `tests/m7_boot` | native_sim | Supervisor による M7 の起動（`supervisor/core/m7_boot_core.c`）を、M7 のメモリ（TCM と DDR）のモデル、`link_ring_core.c`、M7 の consumer と合わせて動かす。イメージはビルド時に `sdk/tools/m7split.py` が書いたもの。配置が ELF のセグメントと一致すること、壊れたイメージの拒否、TCM の読み戻し不一致、リリースまでの順序、M7 が上がる場合、上がらない場合、遅れる場合、パネルが失敗する場合、起動タイムラインのページ、ロード中に rich UI が仕上げたフレーム（保持されて最初の絵になる。パネルがまだなら従来どおり待つ。ロードが拒否されたら数えて捨てる） |

M7 の ELF を Supervisor 用のイメージに変える `sdk/tools/m7split.py` は、twister の外で
`python3 sdk/tools/test_m7split.py` が確かめる（`M7_ELF=<M7 の zephyr.elf>` を付けると実物も通す）。

リッチ UI と安全レイヤの重なりはホストで描いて照合する（twister の外。`tools/uicheck/check.py` が
何を問うかを書いている）:

```sh
MCUI_SLINT_DIR=<Slint のチェックアウト> YAKOGL_DIR=<yakogl> tests/ui_layers/run.sh
```

両パネル（1024x600、1280x800）で、このリポジトリのリッチ UI（`supervisor/rich_ui`）のクラスターと
医療モニターを R5F の設定の安全レイヤ（燃料ゲージは安全レイヤが描く）と、yakogl の route 3
クラスター（i.MX8MP の A53 が描く）を M7 の設定の安全レイヤと重ねる。描いた PNG は
`build/uicheck/out-<panel>-<mcui|yakogl>-<cluster|medical>/`（`rich.png`、`rich_standalone.png`、
`safety.png`、`composite.png` など）。cargo、EGL（Mesa の surfaceless/llvmpipe）、Noto Sans、Pillow が要る。

## fuzzing と長時間試験

```sh
scripts/fuzz-pkg.sh 120        # libFuzzer + ASan/UBSan でパッケージパーサと署名検証を叩く（clang が必要）
```

長時間試験は `hello,t_memfault` を同梱した Supervisor を QEMU で走らせ、`mcui stats` を定期的に打って heap とスタックの使用量が増えないことを見る（`docs/evidence/qemu-soak-40min.log`: 300 回の fault/回収で不変）。

## アプリを別ツリーでビルドする（SDK）

```sh
west build -b qemu_cortex_a53 -d build/sup supervisor -t llext-edk   # EDK を書き出す
tar -C build -xf build/sup/zephyr/llext-edk.tar.xz
sdk/build-app.sh apps/hello build/llext-edk build/apps              # hello.pkg を作る（C のアプリ: main.c + app.json）
python3 sdk/tools/pkgtool.py inspect build/apps/hello.pkg
```

`sdk/Dockerfile` は同じ手順を再現可能なコンテナで行う。Zephyr 4.4 の EDK は AArch64 の arch ヘッダが include する `*.inc` を書き出さないため、`build-app.sh` は `ZEPHYR_BASE` があればそこも include パスに足す。

## QEMU に関する注意

- `CONFIG_QEMU_ICOUNT=n` にしている（`supervisor/boards/qemu_cortex_a53.conf`）。icount 有効だと 1024×600 のソフトウェア合成が全 CPU 時間を使い、シリアル出力が出ない。
- 合成レートは QEMU では 10 fps に落としている。実機の DSS 合成では CPU コストがない。

## 実機フルスタック: R5F Slint 安全レイヤ + GPU 描画の Slint リッチ UI（2026-09-15）

実機（Verdin AM62P）で動く構成。
MCU（R5F）は Slint のソフトウェアレンダラで安全レイヤを描き（2026-09-21 に C のレンダラ
`lib/platform_core/safety_render*.c` を削除したので、これが唯一の安全レイヤ描画経路。
`slint.conf` は prj/board conf に畳んだので追加の conf は要らない）、MPU（A53）の Supervisor は
`supervisor/core/rich_ui.c` で同じデザインの Slint リッチ UI（このリポジトリの crate
`supervisor/rich_ui`、下の「リッチ UI の crate」）を GPU で描く。
R5F が描く要素（クラスターではテルテール、ギア、READY、速度数字、燃料、医療モニターでは
バイタル値とタイル、アラームのピル）は MPU 側では描かない（`standalone` プロパティ off）。
速度・回転数・心拍などはすべて R5F のモデルのスナップショットを参照する。
リッチ UI の表示はスロット 0 のアプリの生死に従う。
その「サンドボックスされた単位」は Rust の `apps/cluster`（既定の `MCUI_RUST_APPS`）。
このアプリは何も描かない。リッチ UI の描画前は A53 の絵を出さず、安全レイヤだけが見える（`supervisor/core/display.c`）。
アプリが落ちている間は R5F が不透明背景を出す。
アプリの停止は A53 シェルの `mcui app stop cluster` で、アプリの fault はパネルのタッチで起こす。
タッチで `apps/cluster` が panic し、Supervisor はこのアプリだけを終わらせて、バックオフのあとで再起動する。
燃料切れでは fault しない。

**実機確認（2026-11-07、Verdin AM62P）。** 公開版 yakogl に合わせた現在の形（PowerVR ドライバは
yakogl の `CONFIG_YAKOGL_DRV_GPU_PVR`、GL は YakoGL、ボードと SoC は yakogl の定義、Slint のプログラムは
このリポジトリの `supervisor/rich_ui`）で、クラスターと医療モニター（R5F の `plat scene medical` で
両レイヤが切り替わる）を表示した。リッチ UI は 120 フレームあたり 2.02 秒、取りこぼしなし（パネルのリフレッシュどおり約 59.4 fps、
1 フレームの内訳はログの `rich cluster:` / `rich medical:` 行）、GPU プールの使用は 59 MiB 中 30.6 MiB、
描画の拒否なし。そこに至るまでに直したもの（C ヒープ、EGL サーフェスの作り方、バッファ数、
TCM ブロブのアドレス）は下の各所に書いた。

まず Zephyr にパッチを当てる（一度だけ）。

```sh
west patch apply                     # zephyr/patches.yml、理由は zephyr/patches/README.md
```

実機ではこのパッチ無しだと非特権アプリが数秒で命令フェッチの権限違反で落ちる
（Zephyr arm64 のグローバル TLB エントリとドメインの非グローバルマッピングの別名衝突）。

R5F:

```sh
west build -b verdin_am62p/am62p54/mcu_r5f0_0 -d build/fws platform/fw -- \
    -DZEPHYR_EXTRA_MODULES="$MCUI_EXTRA_MODULES"
python3 sdk/tools/r5split.py build/fws/zephyr/zephyr.elf out/   # r5_ddr.bin / r5_tcm.bin
```

Supervisor（リッチ UI 付き）に要るもの:

- yakogl のチェックアウト（`YAKOGL_DIR`）。`MCUI_EXTRA_MODULES` に `$YAKOGL_DIR/driver` と
  `$YAKOGL_DIR` が入っていること（`scripts/env.sh`）。PowerVR ドライバ（`driver/`）と YakoGL（ルート）。
- yakogl の PowerVR ファームウェア `$YAKOGL_DIR/driver/src/fw/pvr_fw_blob.h`。gitignore されていて
  リポジトリには無く、yakogl の `driver/tools/mkfwblob.sh` が実機の `rgx.fw.36.53.104.796` から作る。
  無いと yakogl の `driver/src/` のコンパイルで止まる。yakogl の CMake にはブロブを別の場所から
  読ませる設定が無い（`driver/src/pvr_fw_boot.c` が `"fw/pvr_fw_blob.h"` を include する）ので、
  手元の yakogl を汚したくないときは yakogl の木を書き出してそこにブロブを置き、それを module にする:
  `git -C $YAKOGL_DIR archive HEAD | tar -x -C build/yakogl-copy` のあと
  `build/yakogl-copy/driver/src/fw/pvr_fw_blob.h` を置き、`ZEPHYR_EXTRA_MODULES` を
  `build/yakogl-copy/driver;build/yakogl-copy` にする。
- no_std の Slint ツリーと femtovg/glow の fork。yakogl の `examples/nostd/README.md` の手順で
  作る（Slint `1007c032` + `slint-nostd.patch`、crates.io の femtovg 0.26.0 / glow 0.18.0 + 各パッチ、
  `nostd-workspace.Cargo.toml`）。`-DSLINT_NOSTD_DIR=<work>/slint-nostd/slint`、
  `-DNOSTD_PATCH_DIR=<work>/nostd`。
- `rust-src` と `aarch64-unknown-none` ターゲット。リッチ UI の `-Z build-std` にはビルドが
  `RUSTC_BOOTSTRAP=1` を付ける。同じイメージの `apps/cluster` は rustc 1.95 以上を要る
  （2026-11-06 のビルドは stable の rustc 1.99.0）。
  Noto Sans（Slint コンパイラがビルド時にフォントを埋め込む）。

```sh
west build -b verdin_am62p/am62p54/a53 -d build/sup_rich supervisor -- \
    -DZEPHYR_EXTRA_MODULES="$MCUI_EXTRA_MODULES" \
    -DEXTRA_CONF_FILE="kexec.conf;richui.conf" \
    -DSLINT_NOSTD_DIR=<work>/slint-nostd/slint -DNOSTD_PATCH_DIR=<work>/nostd \
    -DCONFIG_MCUI_R5_DDR_IMAGE_SIZE=0xa20000 \
    -DCONFIG_MCUI_R5_TCM_BLOB_ADDR=0x90c00000 -DCONFIG_KERNEL_VM_SIZE=0x14000000
```

2026-11-06 に実際に通したコマンド（イメージのリンクまで、このリポジトリのファイルの警告 0）。
Zephyr workspace の module は `zephyr/module.yml` を持つものすべて（`zephyr` 本体とこのリポジトリを除く）、
yakogl は上の書き出し（2026-11-06 時点の yakogl）+ ブロブ:

```sh
ws=<Zephyr の west workspace>
YK=$PWD/build/yakogl-copy
ZMODS=; for d in $ws/modules/*/*; do [ -f $d/zephyr/module.yml ] && ZMODS="$ZMODS${ZMODS:+;}$d"; done
PATH=<west の入った venv>/bin:$PATH \
ZEPHYR_BASE=$ws/zephyr \
ZEPHYR_SDK_INSTALL_DIR=<zephyr-sdk-1.0.1> \
PYTHONPATH=<Zephyr のビルドが要る Python パッケージ> \
MCUI_SLINT_DIR=<Slint のチェックアウト> \
west build -p always -b verdin_am62p/am62p54/a53 -d build/sup_rich supervisor -- \
    -DZEPHYR_MODULES="$ZMODS" -DZEPHYR_EXTRA_MODULES="$YK/driver;$YK" \
    -DEXTRA_CONF_FILE="kexec.conf;richui.conf" \
    -DSLINT_NOSTD_DIR=$PWD/build/nostd-work/slint-nostd/slint \
    -DNOSTD_PATCH_DIR=$PWD/build/nostd-work/nostd \
    -DCONFIG_MCUI_R5_DDR_IMAGE_SIZE=0xa20000 \
    -DCONFIG_MCUI_R5_TCM_BLOB_ADDR=0x90c00000 -DCONFIG_KERNEL_VM_SIZE=0x14000000
```

（`build/nostd-work/` は yakogl の `examples/nostd/README.md` の手順で作った no_std の Slint と
femtovg/glow の木。警告が出るのは Zephyr の `tisci.c` 1 件と、`apps/cluster`、Slint、femtovg、glow の
Rust の既存の警告で、このリポジトリの C と `supervisor/rich_ui` からは出ない。）

#### リッチ UI の crate（`supervisor/rich_ui`）

リッチ UI の Slint プログラムはこのリポジトリが持つ。yakogl は GL ライブラリ（PowerVR ドライバと
YakoGL）としてだけ使い、yakogl の Slint サンプル（`examples/slint`）はビルドしない。
crate はアプリ（`apps/`、署名されたパッケージとしてサンドボックスで動く）ではなく Supervisor の
イメージに直接リンクされる信頼側のコードなので、`supervisor/` の下に置いた。

- `ui/cluster.slint`（メータークラスター）、`ui/medmon.slint`（医療モニター）、`ui/gauge-parts.slint`:
  2026-11-06 時点の yakogl の `examples/slint/ui/` から写し、以後このリポジトリで持つ（Apache-2.0、各ファイルの
  先頭に出所）。写したあとの変更: AM62P では燃料のセグメントとリットルを R5F が描くので
  `app-draws-fuel`（既定 off）で描き分ける、医療モニターの窓の地は黒、`standalone` の医療モニターは
  安全レイヤのフレーム番号も描く、Slint ロゴは `supervisor/rich_ui/ui/assets/` に置く。
  色のテーマは安全レイヤの `platform/fw/ui/theme.slint`、レイアウトは `ui/<panel>/cluster-layout.slint`
  （R5F と同じ生成ファイル）を include path で使う。`<panel>` は Supervisor の Kconfig の選択 `MCUI_PANEL` が決める
  `CONFIG_MCUI_PANEL_NAME` で、C 側の `UI_W`×`UI_H` と同じ選択から出る（以前の `-DMCUI_RICH_UI_PANEL` は無い）。
- `src/lib.rs`: C から呼ぶ入口（`include/rich_ui_slint.h`: `rich_ui_slint_init`、`_set_scene`、
  `_set_vehicle`（`struct cluster_vehicle_state`）、`_set_patient`、`_set_wave`、`_render`）と、
  Slint/FemtoVG を呼び出し側の GL コンテキストで動かすプラットフォーム部分（アロケータ、printk、
  panic、`OpenGLInterface`、window adapter、route 3 の窓クリア）。プラットフォーム部分は yakogl の
  `examples/slint/rust/src/lib.rs` から写した: yakogl にはこの部分を他のプログラムから依存できる
  crate が無く、サンプルの中にしか無いため（yakogl 側に再利用できる crate として切り出すのが筋）。
- `Cargo.toml.in`、`Cargo.lock`（`--locked`）、`build.rs`: 依存と profile は yakogl の Slint サンプルと同じ
  （no_std の Slint `1007c032` の木、femtovg/glow の fork）。`supervisor/core/rich_ui.cmake` が
  `aarch64-unknown-none`、release、`-Z build-std=core,alloc` でビルドする。

シーン: R5F は安全レイヤが今描いているシーン（`plat_scene()`: 走っているアプリの app_id、または
R5F シェルの `plat scene`）をスナップショットの `scene` で公開し（`include/cluster/ipc.h`。以前の
`pad` の 1 バイト目で、配置は変わらない）、`rich_ui.c` はそれに従って `rich_ui_slint_set_scene()` を
呼ぶ。だから二つのレイヤは常に同じデザインを出す。クラスターでは R5F の車両を
`struct cluster_vehicle_state` にして渡し、医療モニターでは心拍・SpO2・呼吸・電極・アラームを
`struct rich_ui_patient` で、5 本の波形（ECG I/II/III は R5F の 250 Hz ECG ストリームから、
SpO2 プレチスモと呼吸はそこから導いたもの）を SVG のパスで渡す。

（R5F の Slint イメージは 10 MiB を少し超える（2026-11-07 に 0xa11680 バイト）。TCM のブロブはその上の 0x90c00000 に置く。
0x90a00000 に置いていたときはイメージの末尾と重なり、kexec が `kexec_load: error 0x16` で断った。
カーネルの仮想空間は 320 MiB: 2 つの 10 MiB 窓と GPU カーブアウトの分。）

Torizon から kexec する（yakogl の `driver/tools/kexec-zephyr`、`kexec_zephyr sup.bin 0x82000000 r5_ddr.bin@0x90000000
r5_tcm.bin@0x90c00000`）。kexec ツールはジャンプ直前に Ethernet を落とす
（Linux が残す CPSW の受信 DMA が Zephyr のメモリに受信フレームを書き続けていた。2026-09-16）。
シェルの `mcui touch 512 300` がタッチを注入し、アプリが fault して再起動する。
fault 後の再起動は backoff どおりに見える（初回 `CONFIG_MCUI_APP_RESTART_BACKOFF_MS`、既定 500 ms、
richui.conf では 3000 ms。以降は 2 倍ずつ）。
以前は R5F の自動走行サイクルがペダル値を毎 tick 変えて `input_gen` を進め、
「入力が変わったら即時再試行」の規則で約 100 ms で再起動していた
（`plat_inputs.pedal_auto`: 自動走行のペダルは操作者の入力とみなさない）。
`CONFIG_MCUI_RICH_UI_DOWN_HOLD_MS`（既定 0）は、それでも短すぎる場合に安全レイヤだけの画面を
保つデモ用の設定で、アプリの再起動自体は遅らせない。
`kernel reboot cold` で Torizon に戻る。
ウォッチドッグの給餌は kexec.conf の 1200 秒で有限にしてあり、実機を遠隔で戻す手段はこれしかない。

### 医療モニター（同じ構成）

医療モニターの UI はこのリポジトリの `supervisor/rich_ui/ui/medmon.slint`（元は yakogl の
`examples/slint/ui/medmon.slint`）。
Supervisor のリッチ UI が 5 本の波形（R5F の 250 Hz ECG ストリームから）・患者バー・
アラーム限界値を GPU で描き、R5F の Slint 安全レイヤがバイタルのタイル・アラームのピル・
「WAVEFORMS UNAVAILABLE」を描く。

どちらの設計を描くかは「最後に LOADED/RUNNING になったアプリの app_id が `medmon` で始まるか」で
決まるので、**その id を持つ Rust アプリを用意するまで、医療デザインはアプリからは選ばれない**。
当面は R5F シェルから切り替える。Supervisor のリッチ UI は R5F がスナップショットで公開する
シーンに従うので、両方のレイヤが一緒に切り替わる（A53 シェルの `mcui plat show` の
`scene=` で確かめられる）:

```
plat scene medical               # R5F シェル: 安全レイヤとリッチ UI を医療デザインへ
plat set lead 1 off              # ECG II が外れる -> LEAD OFF
plat scene auto                  # アプリ追従に戻す
```

`plat` は実機では `CLUSTER_IPC_INPUTS` メッセージで R5F の入力を上書きする。


## Verdin iMX8M Plus（A53、2026-09-16、ビルドのみ）

A53 ターゲット `verdin_imx8mp/mimx8ml8/a53` は yakogl の `driver/` module が Zephyr 同梱の M7 専用ボードを
拡張したもの（`driver/boards/toradex/verdin_imx8mp`）。このリポジトリの `boards/toradex/verdin_imx8mp/` は
`board_a53.c`（kexec 後の GICv3 EOI モードの復帰）だけを足す拡張。ビルドには
`-DZEPHYR_EXTRA_MODULES="$MCUI_EXTRA_MODULES"`（yakogl の 2 つの module）と `hal_nxp` モジュールが必要（`west.yml` の allow-list に追加済み。
ワークスペースで `west update hal_nxp`）。コンソールは UART3（Verdin UART_1）、イメージは
0x42000000、GPU carveout は 0x58000000 から 64 MiB（実機の `/proc/iomem` で要確認）。

このリポジトリの Supervisor をこのターゲットで実機に載せたことはまだ無い。GPU ドライバは yakogl の `driver/` にある。
実機の route 3 で A53 が描くリッチ UI は yakogl の `examples/slint`（`imx8mp_route3.conf`）で、このリポジトリは M7 側（`platform/fw_imx8mp`）を持つ（`README.md`）。
Supervisor 側の frame ring producer はホスト試験まで済んでいる（次節）。

### 電源投入起動のターゲット、GPU のリッチ UI、frame ring（2026-11-14、ビルドとホスト試験のみ）

route 3 の A53 側をこのリポジトリの Supervisor にする作業の途中である。yakogl のボード変種
`verdin_imx8mp/mimx8ml8/a53/direct`（TF-A が BL33 として起動するイメージ）向けに、GPU のリッチ UI 付きで
ビルドでき、platform link は M7 への frame ring の producer になっている。`route3.conf` を足すと、
M7 の起動、パネルの立ち上げ、ウォッチドッグ、起動タイムラインの記録が入り、電源投入起動のイメージに
なる（次の節）。どちらも実機では動かしていない。

```sh
west build -p always -b verdin_imx8mp/mimx8ml8/a53/direct -d build/sup_imx8mp supervisor -- \
    -DZEPHYR_EXTRA_MODULES="$MCUI_EXTRA_MODULES" -DEXTRA_CONF_FILE=richui.conf \
    -DSLINT_NOSTD_DIR=... -DNOSTD_PATCH_DIR=...
```

- パネルは Kconfig の選択 `MCUI_PANEL` が決める。`BOARD_VERDIN_IMX8MP` の既定は 1280×800
  （`CONFIG_CLUSTER_PANEL_1280X800`）で、`UI_W`×`UI_H`、`PLAT_DISPLAY_W/H`、`CONFIG_MCUI_SURFACE_BYTES`
  の既定（2048000）、リッチ UI のスキャンアウトバッファ、crate が使う `ui/1280x800` がそこから決まる。
- GPU は Vivante GC7000。ボード設定 `supervisor/boards/verdin_imx8mp_mimx8ml8_a53_direct.conf` が
  `CONFIG_YAKOGL=y` と `CONFIG_YAKOGL_GPU_VIVANTE=y` を選び、ドライバ `CONFIG_YAKOGL_DRV_GPU_VIVANTE` は
  ボードの `vivante,gc` ノードで既定 y になる。PowerVR と違いファームウェアのブロブは要らない。
  `gpu_gl.c` と `rich_ui.c` は AM62P と同じファイル（`CONFIG_MCUI_GPU_GL`）。
- platform link は frame ring の producer（`CONFIG_MCUI_LINK_RING`、ボード設定が選ぶ）。
  `supervisor/core/link_ring.c` が M7 の非キャッシュ窓（`platform/fw_imx8mp/src/m7_mem.h` の
  `M7_UNCACHED_BASE` から 32 KiB。status、control、ring、M7 のページ）を Normal non-cacheable で写像し、
  プロトコルの判断は Zephyr に依存しない `supervisor/core/link_ring_core.c` が持つ。アドレスは
  `m7_mem.h` と `include/cluster/frame_ring.h` の定数だけを使い、devicetree の追加は無い。
  - フレーム: リッチ UI は自分のバッファを持たず、リンクからレンダーターゲットをもらう
    （`platform_link_frame_buffers()`）。このリンクでは M7 の carveout にある A53 用の 4 枚
    （`M7_FB_A53_ADDR` から `M7_FB_STRIDE` 間隔）で、その物理アドレスを EGL の window の `phys` に渡す。
    YakoGL の `eglCreateWindowSurface` が GPU ドライバの `gc_render_map_phys()` で GPU のアドレス空間と
    CPU（Normal non-cacheable）に写像する。yakogl の route 3 の producer が同じバッファへ描くのに
    使っている経路と同じで、yakogl のボード層（`CONFIG_YAKOGL_BOARD`）は要らない。渡されたフレームは
    ring のフォーマット番号（`CLUSTER_FRAME_RING_FMT_XRGB8888`）で publish する。
  - ペーシング: M7 は割り込みを上げない。リンクのスレッドが `CONFIG_MCUI_LINK_RING_POLL_US`（既定 500 µs）
    ごとに窓を読み、ring の `shown` が変わるたびに vsync として compositor に知らせる。リッチ UI が
    バッファを再利用する規則は AM62P と同じ（`display_hw_seq_shown()` より前の連番のフレームが入った
    バッファだけ）で、その値は M7 が最後にパネルへ出したフレームの連番である。
  - スナップショット: M7 のページの車両状態から作る。ページに無いもの（`scene`、`input_gen`、
    `safety_frame`、患者の値）は 0 または無効、ECG は無い。したがってこのリンクではシーンは常に
    メータークラスターである。対応表は `link_ring_core.c` の `link_ring_core_snapshot()` のコメントにある。
  - heartbeat は Supervisor の main ループ（100 ms）が ring の `a53_alive` を進める。アプリ状態、
    入力の上書き、タッチ、ECG に当たるものは ring に無い。アプリのスロットが RUNNING でない間は、
    リッチ UI が出す「隠す」フレーム（`app_alive = 0`、バッファ無し）をそのまま publish する。M7 は
    そのアドレスを拒否して自分のフォールバック画面に切り替わる。
  - M7 がいないとき（status ブロックが無い、heartbeat が動かない、マップや ring version が違う）は、
    フレームを捨てて数え、スナップショットは無効、バッファはすべて空きとして扱い、heartbeat は続ける。
    止まることはない。状態と数は A53 シェルの `mcui stats` の `link: frame ring, ...` の行に出る。
    動いていた M7 が止まった場合は、最後に出したフレームのバッファには描かない。
  - ring を使わないイメージには、スタブ `supervisor/core/link_none.c` を
    `-DCONFIG_MCUI_LINK_RING=n -DCONFIG_MCUI_LINK_NONE=y` で選べる（フレームを描いて捨てる）。
- `route3.conf` を付けないこのイメージは、M7 を起動せず、パネルに触らず、ウォッチドッグも持たない。
  M7 を別の手段で起動した場合のためのイメージである。
- まだ無いもの: A53 の再起動（`include/cluster/a53_power.h`）。どこにつなぐかは `link_ring.c` の先頭の
  コメントにある。
- `CONFIG_KERNEL_VM_SIZE` はボード設定で 0x14000000 にしてある（`richui.conf` 付きのイメージは
  RAM 約 145 MiB、GPU carveout の写像が 64 MiB、ring のバッファ 4 枚の写像が 16 MiB）。
- 確かめたのはビルドとホスト試験（`tests/link_ring`）まで。producer の相手は M7 の実コード
  （`app_frame.c`、`frame_policy.c`）だが、M7 の main ループ、LCDIF、GPU は試験に入っていない。
  実機では動かしていない。`CONFIG_SMP=y`（ボードの defconfig、4 コア）と `CONFIG_FPU_SHARING=y`
  （`richui.conf`）の組み合わせ、ボード層無しでの GC7000 ドライバの初期化、carveout の外にある
  ring のバッファへ GPU が描けること、500 µs のポーリングでフレームが vsync に間に合うことは、
  実機で確かめる必要がある。


### route 3 の電源投入起動（`route3.conf`、2026-11-14、ビルドとホスト試験のみ）

電源投入から U-Boot 本体も Linux も通らずに Supervisor が起動する経路である。
Boot ROM、U-Boot SPL、TF-A の次に yakogl の second-stage loader が動き、Supervisor と M7 のイメージを
DDR に置いて Supervisor へ跳ぶ。M7 の起動、パネル、ウォッチドッグは、yakogl のサンプルイメージが
していたことを Supervisor が引き受ける。設定は `supervisor/route3.conf` で、ボード設定と `richui.conf` に重ねる。
`supervisor/direct.conf` は AM62P の loader 経路の設定（RTI ウォッチドッグ、R5F のセグメントとアドレス）なので
使わない。

```sh
# Supervisor
west build -p always -b verdin_imx8mp/mimx8ml8/a53/direct -d build/sup_route3 supervisor -- \
    -DZEPHYR_EXTRA_MODULES="$MCUI_EXTRA_MODULES" -DEXTRA_CONF_FILE="route3.conf;richui.conf" \
    -DSLINT_NOSTD_DIR=... -DNOSTD_PATCH_DIR=...
# M7 ファームウェア（起動時からパネルを持つ設定）
platform/fw_imx8mp/scripts/build.sh build/m7_route3 -DCONFIG_MCUI_M7_TAKEOVER_AT_BOOT=y
# loader のペイロード
platform/fw_imx8mp/scripts/route3-payload.sh "$YAKOGL_DIR" build/sup_route3 build/m7_route3 build/route3
```

`route3.conf` が足すもの:

- **M7 の起動**（`CONFIG_MCUI_M7_BOOT`、`supervisor/core/m7_boot.c` と `m7_boot_core.c`）。
  M7 のイメージは Supervisor に埋め込まない。`sdk/tools/m7split.py` が M7 の ELF を 1 つのファイル
  `m7_boot.img` にする（256 バイトのヘッダと、PT_LOAD ごとのレコード: M7 から見たアドレス、filesz、memsz。
  ヘッダとデータに CRC-32）。loader はこれをペイロードのセグメントとして `CONFIG_MCUI_M7_BLOB_ADDR`
  （既定 0x57000000）に置く。loader が書けるのは自分の領域（Supervisor の RAM、0x48000000 から 256 MiB）だけで、
  M7 が走る ITCM と 0x80000000 の carveout には置けないので、Supervisor がそこへ写す。
  順序は `m7_boot_core.c` にあり、yakogl の `board_route3.c` から理由ごと引き継いだ:
  すでに動いている M7 には触らない。前回の起動の M7 が DDR に残した status の magic とページの magic を消す。
  イメージ全体を検査してから書く。各レコードを remoteproc と同じ規則（filesz バイトを写し、memsz までを 0）で置き、
  TCM は 32 ビット単位で書いて読み戻す。ring の session を M7 の control ブロックに入れて heartbeat を 1 回進め、
  TF-A の SiP 呼び出しでコアを放す。放すのはロードの直後で、最初のフレームやパネルを待たない
  （M7 の起動と安全レイヤの最初の描画が、A53 の GPU の立ち上げと並行して進む）。
  ロード自体も GPU の立ち上げと並行に進む。ロードは link のスレッドの最初の仕事で、
  `platform_link_init()` は窓のマップと ring の準備だけをして戻る。
  以前は `platform_link_init()` の中でロードしており（実機で 18 ms、2026-11-15）、rich UI のスレッドが
  できるのはその後だったので、EGL の初期化（30 ms）がロードを待っていた。
  ロードが終わるまで ring の状態と窓に触れるのはロードだけ、という規則は link の gate
  （`link_ring_core.h` の `struct link_ring_gate`）が守る。
  その間に rich UI が渡したフレームは保持され（最新の 1 枚）、ロード後の最初の周回で publish される。
  heartbeat は書かず、スナップショットは空で、`shown` は gate が答える。
  バッファのアドレスは状態ではないので、ロード中でも答える。
- **パネルの立ち上げ**（`CONFIG_MCUI_PANEL_COLD`、`supervisor/core/panel_imx8mp.c`）。
  yakogl の表示ドライバの `imx8mp_display_on()` を直接呼ぶ。yakogl のボード層（`CONFIG_YAKOGL_BOARD`）は
  使わない。この SoC ではボード層がサンプル用の支援ライブラリ（fatal ハンドラ、SNVS への結果の記録、
  コンソールドライバを兼ねるパネルコンソール、サンプルの寿命で止まるウォッチドッグ）を選び、EGL の窓を
  GPU の carveout から配って flip するので、Supervisor の `fault.c`、`gpu_gl.c`、`rich_ui.c`、`display.c` と
  役割が重なる。立ち上げは専用スレッドで GPU の初期化と並行に進め、バックライトは点けない
  （`CONFIG_YAKOGL_DRV_DISPLAY_IMX8MP_BACKLIGHT_ON_FIRST_SHOW`）。LCDIF は Supervisor の黒いバッファを
  走査し、M7 が安全レイヤを重ねた最初のフレームへ flip してから自分でバックライトを点ける。
  パネルが動き出すまで、フレームは ring に publish しない（M7 は最初のフレームで flip し、flip は LCDIF を読む。
  表示の電源ドメインが落ちている間の LCDIF の読み出しは M7 のバスフォールトになる）。
- **ウォッチドッグ**（`CONFIG_MCUI_IMX_WDOG`、`supervisor/core/wdog_imx.c`）。PRE_KERNEL_1 で WDOG1 を
  60 秒、WDOG_B 付きで arm し、1 秒周期のカーネルタイマーから給餌する。AM62P の loader 経路が
  yakogl の `CONFIG_YAKOGL_AM62P_RTI_SELF_ARM` でしていることと同じ形である。レジスタの手順は yakogl の
  ドライバライブラリの `yd_imx_wdog_arm()` を使う。yakogl 側の Zephyr コード（`gc_wdog_arm.c`）はボード層の
  サンプル用ライブラリの一部なので使わない。給餌の上限は既定で無し（`CONFIG_MCUI_IMX_WDOG_SECONDS=0`）。
  AM62P は 3600 秒で止めてリセットさせるが、このボードでは direct イメージのウォームリセットが戻ることを
  まだ誰も見ていない。
- **起動タイムライン**。`include/cluster/boot_timeline.h` のページの A53 側を書く。ページは M7 を放す前に
  Supervisor が初期化し、`timeline.c` の各ステップ、パネルの立ち上げの開始と終了、M7 のロード、リリース、
  status ブロックの確認、loader が残した自分の時刻を入れる。M7 は `CLUSTER_TL_A53_APP_FRAME1` を読む。
- **`.bss` は loader が消す**（`CONFIG_MCUI_BSS_CLEARED_BY_LOADER`）。ペイロードのスクリプトが範囲を
  ELF から計算して loader に渡す。
- ログは警告とエラーだけ（`CONFIG_LOG_DEFAULT_LEVEL=2`）。この経路の報告は、最初のフレームがパネルに
  出たあと main ループから 1 回だけ出る（`[YKWD]`、`[YKM7]`、`[YKTL]`）。

失敗したとき: イメージが無い、壊れている、TCM の読み戻しが合わない、M7 が `CONFIG_MCUI_M7_WAIT_MS`
（3 秒）以内に上がらない、パネルが上がらない、のどれでも Supervisor は動き続け、理由を 1 回出し、
M7 はリセットに戻し（または放さず）、リンクは `no M7` を報告する。`mcui stats` に `m7 start: ...` の行が出る。

メモリの使い方:

| 範囲 | 内容 | 書くもの |
| --- | --- | --- |
| 0x40200000 から 32 MiB | loader とそのペイロード。0x41000000 に loader の時刻のページ | loader。Supervisor は時刻を読んで magic を消す |
| 0x48000000 から 約 148 MiB（0x51466000 まで） | Supervisor（イメージ、`.bss`、noinit） | loader（`.bss` とゼロ区間の消去を含む） |
| 0x57000000 から 1.5 MiB | `m7_boot.img` | loader。Supervisor は読むだけ |
| 0x58000000 から 64 MiB | GPU の carveout | GPU ドライバ |
| 0x007E0000 から 128 KiB（A53 から見た ITCM） | M7 のベクタテーブル | Supervisor |
| 0x80000000 から 16 MiB | M7 のコードとデータ | Supervisor（ロード時）、以後は M7 |
| 0x81000000 から 32 KiB | status、control、ring、fault、タイムラインの各ページ | ring とタイムラインの A53 側、control の session は Supervisor。ほかは M7 |
| 0x82008000 から 4 MiB × 4 | A53 のフレームバッファ | GPU、M7 が安全レイヤを重ねる |

0x57000000 は、loader の領域（0x48000000 から 0x58000000）の中で、Supervisor の末尾（0x51466000）より
上にある。カーネルは空きページを低いアドレスから配るので、領域の最後の 16 MiB には最後まで届かない。
イメージを読むのは main() の中の 1 回で、アプリが動く前に終わる。

ペイロード（`platform/fw_imx8mp/scripts/route3-payload.sh`）は yakogl の `tools/am62p-mkboot.py stage2img` の
version 3 で、Supervisor をゼロの連続で分けた部分、`.bss` までの消去、`m7_boot.img` のセグメントから成る。
スクリプトは `route3.conf` 無しの Supervisor と `TAKEOVER_AT_BOOT` 無しの M7 を拒否し、`stage2check` で
読み戻す。

圧縮はセグメントごとにスクリプトが選ぶ。
実機（2026-11-15）で loader は Supervisor の 8.94 MB を 72.9 MB/s（122.6 ms）、M7 の 1.55 MB を 69.3 MB/s
（22.3 ms）で inflate しており、loader の入口からジャンプまでの 180 ms のうち 145 ms がこれだった。
LZ4 は展開が数倍速いが、保存サイズが増える。
ペイロードを埋め込んだ loader はブートイメージの中で 3,682,304 バイトまでである
（上限 0x3FDE00 から SPL、FIT のヘッダ、4 KiB 境界に置かれる TF-A と devicetree を引き、4 KiB に切り捨てた値）。
loader 自身は約 86,016 バイトと見積もる（実測は 82,524 と 79,452）。
スクリプトは「両方 LZ4」「Supervisor が LZ4、M7 が deflate」「その逆」「両方 deflate」の順に作り、
16 KiB の余裕を残して入る最初のものを採る。
余裕を 16 KiB とするのは、このスクリプトが loader をビルドしないからである。
loader 自身のサイズは 2 回のビルドで 3 KiB 動いており、その 5 倍を見込んだ。
どれも入らないときは、各組み合わせのサイズと不足を表示して失敗し、ペイロードを残さない。
`ROUTE3_COMPRESS=<イメージ>[+<M7>]`（`deflate`、`lz4`、`none`）で組み合わせを指定できる。指定した場合も同じ条件で確認する。
2026-11-15 のビルドでは両方 LZ4 が選ばれ、3,549,696 バイトで、余りは 46,592 バイトだった
（`ROUTE3_COMPRESS=deflate` では 3,161,600 バイト）。

ブートパーティションのイメージまでは作っていない。残りは、このペイロードを埋め込んで yakogl の loader を
ビルドし（deflate のペイロードでの確認用のビルドで 3,227,740 バイト。yakogl が実機から読んだレイアウトでは
loader は 3,682,304 バイトまで）、yakogl の `tools/x2-mkflash.py build --base <boot0 のダンプ> --bl33 <loader> --limit 0x3FDE00`
で実機のブートイメージの U-Boot 本体と差し替えることである。これには実機の boot0 のダンプが要る。
ペイロードがこの枠に入らなくなった場合の行き先は loader の eMMC ソース（ユーザ領域の raw セクタ）だが、
i.MX8MP 向けの loader にはその構成（uSDHC のドライバと overlay）がまだ無く、ステージングバッファの既定
0x50000000 も Supervisor の範囲と重なるので移す必要がある。

最初の実機起動の手順、期待する出力、予測は [imx8mp-route3-first-run.md](imx8mp-route3-first-run.md) にある。


## Zephyr 公式 Rust サポート（2026-09-18、実機確認済み）

Zephyr の Rust 対応はオプションモジュール。ワークスペースに入れる:

```sh
west config manifest.project-filter +zephyr-lang-rust
west update                       # -> modules/lang/rust
scripts/apply-zephyr-patches.sh   # aarch64 対応パッチもここで当たる
```

64bit Arm はモジュールが対応していない（Cortex-M / RISC-V / x86_64 / POSIX だけ）ので、
`third_party/zephyr-lang-rust-patches/0001-aarch64-support.patch` を当てる。
`0002-alloc-honour-alignment.patch` も必須：crate のアロケータが 8 バイトより強い
アラインメントを拒否するため、u128 を含む型の Vec/Box が 64bit では確保できない
（モジュール同梱の `samples/bench` が aarch64 で即座に落ちる）。
`rustup target add aarch64-unknown-none` と、`zephyr` クレートの bindgen 用に
`LIBCLANG_PATH=/usr/lib/llvm/<version>/lib64` が要る。nightly は不要。

実機（Verdin AM62P、A53 4 コア、`CONFIG_SMP=y`）で確認したもの:

```sh
west build -p always -b verdin_am62p/am62p54/a53 -d build/rust_hello \
    $ZEPHYR_WORKSPACE/modules/lang/rust/samples/hello_world \
    -- -DZEPHYR_EXTRA_MODULES=$ZEPHYR_WORKSPACE/modules/lang/rust \
       -DCONFIG_SOC_AM62PX_A53_FEED_INHERITED_WDT=y \
       -DCONFIG_SOC_AM62PX_A53_FEED_INHERITED_WDT_SECONDS=60
# kexec 後: "Hello world from Rust on verdin_am62p"
```

GPU 込みの Rust アプリ（EGL、GL、ボード層の呼び出しをすべて Rust から行う）の例は
[yakogl](https://github.com/signal-slot/yakogl) の `examples/triangle-rust`。

### つまずくところ

- **アロケータのアラインメント**。`CONFIG_RUST_ALLOC` のアロケータは 8 バイトより強い
  アラインメントを拒否して abort する。64bit では `u128` が 16 バイト境界なので普通に
  踏む（モジュール同梱の `samples/bench` が即死する）。パッチ 0002 で `aligned_alloc`
  に回す。`rust_slint` はパッチに依存せず自前のアロケータを持っている。
- **embassy の tick レート**。`embassy-time` は指定しないと 1 MHz と仮定する。Zephyr の
  tick は `CONFIG_SYS_CLOCK_TICKS_PER_SEC`（この実機は 10000、`qemu_cortex_a53` は 100）。
  ずれると全部の待ちがその比率でずれ、ハングに見える。`features = ["tick-hz-10_000"]`。
- **clippy がビルドの一部**。モジュールが `-D warnings -D clippy::undocumented_unsafe_blocks`
  付きで clippy を `ALL` に入れているので、不要な `unsafe` や `SAFETY:` コメントのない
  `unsafe` はビルドが落ちる。
- **syscall は `zephyr::raw::`**。`k_busy_wait` などは C 側が static inline なので、
  自分で `extern "C"` 宣言してもリンクできない。bindgen 生成のラッパ経由で呼ぶ。

### 実機なしで試す

`qemu_cortex_a53/qemu_cortex_a53/smp` でモジュールのサンプルが動く（`west build -t run`）。
4 コアにするには `CONFIG_MP_MAX_NUM_CPUS=4` と `cpu@2`/`cpu@3` を足す DTS オーバーレイ。
GPU を使うサンプルはこの方法では動かない。
