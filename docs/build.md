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

既存の Zephyr workspace を使う場合は、`ZEPHYR_WORKSPACE`（必須）、`ZEPHYR_SDK_INSTALL_DIR`、`MCUI_SLINT_DIR`、実 GPU 構成では `YAKOGL_DIR`（[yakogl](https://github.com/signal-slot/yakogl) のチェックアウト）を設定してから `scripts/env.sh` を `source` する（各変数の意味は `scripts/env.sh` の先頭）。このリポジトリは Zephyr module（`zephyr/module.yml`）で、各アプリの `CMakeLists.txt` が自分自身を `ZEPHYR_EXTRA_MODULES` に追加するため、`west build` にモジュール指定は不要である。FAT ファイルシステムだけは Zephyr の `fatfs` module が必要で、workspace に無い場合は `MCUI_EXTRA_MODULES` で場所を渡す。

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
  `cluster` は何も描かないアプリで、燃料と走行距離を読み、燃料 0 mL で検査付き除算が panic して fault する（`apps/cluster/src/lib.rs`）。
- 実機向け（コンパイル確認のみ）: `west build -b verdin_am62p/am62p54/a53 -d build/sup_verdin supervisor -- -DZEPHYR_EXTRA_MODULES="$MCUI_EXTRA_MODULES"`。ボード設定（`supervisor/boards/verdin_am62p_am62p54_a53.conf`）は GPU サービスを YakoGL で動かす（`CONFIG_YAKOGL=y`、yakogl の PowerVR ドライバ `CONFIG_YAKOGL_DRV_GPU_PVR` はボードの GPU ノードで既定 y）。PowerVR ドライバは yakogl の gitignore されたファームウェア `driver/src/fw/pvr_fw_blob.h`（yakogl の `driver/tools/mkfwblob.sh` が実機の `rgx.fw` から作る）が無いとコンパイルできないので、それが無いホストでは `-DCONFIG_YAKOGL=n -DCONFIG_YAKOGL_DRV_GPU_PVR=n` を足してソフトウェアの GPU サービスでビルドする（CI はこの形）。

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
| `tests/link_ring` | native_sim | Supervisor の frame ring producer（`supervisor/core/link_ring_core.c`）を M7 の consumer（`platform/fw_imx8mp/src/app_frame.c`、`frame_policy.c`）と 1 つのメモリブロック上で動かす。publish と shown、バッファ再利用の規則、双方向の heartbeat 喪失、車両ページからスナップショットへの写像、別のマップや別の ring version の M7、連番の折り返し |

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
アプリの停止は A53 シェルの `mcui app stop cluster`、パネルのタッチ（押している間停止し、離すと再開）、
または燃料切れ（燃料 0 mL で `apps/cluster` の検査付き除算が panic して fault する）で起こす。
R5F シェルに燃料を直接設定するコマンドは無い（`mcui plat fuel` は QEMU の構成だけ）ので、実機では走って使い切る。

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
yakogl は上の書き出し（yakogl `9f592545`）+ ブロブ:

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
  yakogl `9f592545` の `examples/slint/ui/` から写し、以後このリポジトリで持つ（Apache-2.0、各ファイルの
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
ビルドでき、platform link は M7 への frame ring の producer になっている。M7 の起動とパネルの立ち上げは
まだ無いので、このイメージはまだ route 3 として動かない。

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
- まだ無いもの: M7 イメージのロードと起動、パネルの立ち上げ（このボード変種の devicetree は表示チェーンを
  有効にしているので yakogl の表示ドライバはリンクされるが、Supervisor は `imx8mp_display_on()` を
  呼ばない）、A53 の再起動（`include/cluster/a53_power.h`）、起動タイムラインのページへの記録、
  ウォッチドッグ、ブートイメージ。それぞれをどこにつなぐかは `link_ring.c` の先頭のコメントにある。
- `CONFIG_KERNEL_VM_SIZE` はボード設定で 0x14000000 にしてある（`richui.conf` 付きのイメージは
  RAM 約 145 MiB、GPU carveout の写像が 64 MiB、ring のバッファ 4 枚の写像が 16 MiB）。
- 確かめたのはビルドとホスト試験（`tests/link_ring`）まで。producer の相手は M7 の実コード
  （`app_frame.c`、`frame_policy.c`）だが、M7 の main ループ、LCDIF、GPU は試験に入っていない。
  実機では動かしていない。`CONFIG_SMP=y`（ボードの defconfig、4 コア）と `CONFIG_FPU_SHARING=y`
  （`richui.conf`）の組み合わせ、ボード層無しでの GC7000 ドライバの初期化、carveout の外にある
  ring のバッファへ GPU が描けること、500 µs のポーリングでフレームが vsync に間に合うことは、
  実機で確かめる必要がある。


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
