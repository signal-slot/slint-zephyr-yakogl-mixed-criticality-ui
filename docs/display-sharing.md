# 表示共有（MIPI DSI での R5F / A53 分離）

R5F と A53 の表示所有分離を次の順で評価する。(1) R5F と A53 が DSS の別 pipeline を所有して DSI 出力で合成する。(2) それが不可能なら R5F が最終出力を所有し、A53 は GPU 描画済み buffer を R5F へ渡す。(3) いずれでも重要表示を A53 アプリから独立して継続できなければ、このハードウェア構成では主要要件を満たさないと判定する。以下はその現状。

## 方式 1: R5F と A53 が DSS の別パイプラインを所有し、DSI 出力で合成する

AM62P の DSS0 は複数の video pipeline（VID/VIDL）と overlay manager を持ち、TI の「Display Sharing」（MCU+HLOS）は VP/overlay 単位の所有分離を前提にしている。本 PoC の設計はこの方式を第一候補としている。

- R5F 層: 不透明の安全帯（上 128 px）と警告ランプ、アプリ停止時は全面の不透明背景。安全要素以外は透過。
- A53 層: アプリ surface（RGB565、1024×600）。
- 合成は overlay manager の z-order と color key（または alpha）で行う。A53 側が停止しても R5F 層はハードウェアで上に載り続ける。

未確認事項:

- DSI 経路（DSS0 → DSI TX → DSI Display Adapter）で overlay manager の pipeline 分割所有が成立するか。TI の display sharing 資料は主に DPI/LVDS/HDMI で説明されている。
- DSS の register 領域を R5F と A53 で分け、firewall（TI K3 firewall / ISC）で A53 から R5F 所有 pipeline のレジスタを遮断できるか。
- vsync 割り込みの分配（両コアで受ける必要がある）。

## 方式 2: R5F が最終出力を所有し、A53 は描画済み buffer を渡す

方式 1 が成立しない場合の代替。A53（GPU Service）は present 時に buffer の物理アドレスを共有メモリ経由で R5F に渡し、R5F がそれを DSS の A53 用 pipeline に設定する。A53 が停止すると buffer の更新が止まるだけで、R5F は最終出力と安全層を持ち続ける。

QEMU 実装（`supervisor/core/display.c`）は結果的にこの方式と同じ意味論であり、Supervisor 側から見た API（`mcui_surface_present`）はどちらの方式でも変わらない。

## 机上調査の結果（2026-09-05）

- **DSI は DSS1 の VP1 から出る**（DSS0 は OLDI/DPI）。DSI コントローラは Cadence（`ti,j721e-dsi`、0x30500000）、PHY は 0x301c0000。
- TI が文書化している display sharing は **DSS0 + OLDI** の例だけで、しかも RTOS 側は **WKUP/DM R5F**（FreeRTOS）で動く。MCU+ SDK の DSS ドライバは VP1（OLDI）/VP2（DPI）のみで **DSI をサポートしない**。DSI/DSS1 での sharing を示す TI 文書は見つからなかった。
- ハードウェア上は各 DSS に common/common1 の 2 つのレジスタ領域とホストごとの割り込み線があり、MCU R5F の VIM に DSS1（92/93）と DSI0（218）の割り込みが届く。したがって MCU R5F が DSS1 と DSI を所有すること自体は可能だが、R5F 側の DSS1/DSI/DPHY ドライバは自作になる。
- Toradex の 7 インチ DSI ディスプレイは基板上に SN65DSI83（DSI→LVDS）と ILI2132A（touch）を持ち、I2C_2_DSI（main_i2c1）で初期化する。DSI Display Adapter はパッシブ。

この結果、方式 1（pipeline 分割所有 + ハード合成）は DSS1 上で TI の前例がなく、方式 2（R5F が DSS1/DSI の最終出力を所有し、A53 は描画済み buffer を渡す）を第一候補に切り替える。方式 2 では A53 側に DSS ドライバが要らず、R5F 側の DSS1 ドライバに VID pipeline（A53 buffer）と VIDL pipeline（安全層）の 2 面を持たせて overlay manager で合成する。A53 が停止しても R5F が両 pipeline を持ち続けるので、リッチ UI アプリの停止中にも R5F 側の重要表示が更新され続ける。

R5F 側に必要なドライバ: DSS1（common/VIDL/VID/OVR/VP）、Cadence DSI + DPHY、SN65DSI83 の I2C 初期化、パネルタイミング（1024×600、HSYNC 周期 typ 1344 DCLK、VSYNC 周期 typ 635 ライン）、backlight PWM。touch（ILI2132A）は A53 側の Zephyr input ドライバで扱う。

## 判定

いずれでも重要表示を A53 から独立して継続できない場合、本ハードウェア構成では主要要件を満たさないと判定する。ソフトウェア合成（A53 が最終出力を持つ）は「アプリ停止中も R5F 側の重要表示が更新され続ける」という要件を満たさないため採用しない。

## 実測フレームレート（2026-09-05、Verdin AM62P 実機）

| 経路 | 値 | 備考 |
|------|----|------|
| パネル vsync | 59.3 Hz | 51.2 MHz / (1349 × 645) |
| A53 コンポジタ | 58.9 fps | R5F からの `CLUSTER_IPC_VSYNC` に同期（フォールバックは 3 周期のタイマ） |
| cluster アプリ描画（当時は C のアプリが描いていた） | 58.8 fps | コンポジタごとの `CLUSTER_EV_VSYNC` で描画 |
| R5F フリップ | 全フレーム | doorbell 割り込み → 受信スレッド（協調優先度 -2）が即フリップ。複数溜まれば最新のみ |
| R5F 安全帯 | 25 fps | 128 行だけ再描画（3.8 ms）+ 変換/フラッシュ（5.6 ms）。稼働中は帯以外は透明のまま |

つまづき: 最初は A53 が 25 fps 固定スリープ、R5F は 10 ms 周期のポーリングで受信、安全層は全画面 600 行を毎回変換して
3.3 fps だった。vsync 駆動化・受信スレッド優先度・帯のみ描画・GO 二重発行の排除（`enable_app_plane` を毎フレーム呼ぶと
GO が 2 回出て 1 vsync 停止）・GO 待ちを短いポーリングに、で上記に到達。

## 安全層の描画（2026-09-05 改訂）

安全層は DSS のオーバーレイプレーン（ARGB8888、非プリマルチプライ）に直接描く。DSS がアプリプレーンと
ピクセル単位のアルファでハード合成するので、R5F 側の合成コストはゼロ。

- `lib/platform_core/ui_draw.c`: 整数演算のみのアルファ合成（source-over）、丸角矩形（角 2×2 サブサンプル）、
  AA テキスト。ARGB8888 と RGB565（アプリ面）の両ターゲット。
- フォント: `sdk/tools/fontgen.py` が Noto Sans（Regular 16 px、SemiBold 20/30/48 px）を Pillow の FreeType で
  ラスタライズして 8 bit カバレッジのグリフ表 `include/mcui/font_sans.h`（約 142 KB）を生成。OFL フォントの
  ビットマップのみを埋め込む。
- デザイン: 上 128 px の半透明バー（α 0xE6→0xB4 のグラデーション、ヘアライン）、大きい数値 + 小さい単位、
  丸ピルの状態表示（消灯時は白 α 0x38）。アプリ停止時は下部を α 0xC8 で暗くし、中央カードに
  "Rich UI restarting" とドットアニメーション。
- 実測: 帯 128 行の描画 12 ms + フラッシュ 0.5 ms（R5F、25 fps）。
- QEMU/シミュレータに安全レイヤは無い。R5F が存在しないので描く主体が無い。GPU も無いのでリッチ UI も無く、画面には
  アプリが自分の surface に描いたもの（例: `apps/slint_demo`）だけが出る。
- アプリ SDK: `mcui_text_aa()`, `mcui_text_aa_width()`, `mcui_round_rect()`（`sdk/runtime/mcui_app.h`）。
  当時の C の cluster アプリのラベルを AA 化した（今の `apps/cluster` は何も描かない）。

### 点滅の修正（2026-09-05 深夜）

- 安全層はシングルバッファに「消して描く」方式だったため、DSS がスキャン中に描画途中（ラベル・ピルが欠けた帯）が
  見えていた（カメラのバースト撮影で確認）。DSS ドライバでダブルバッファ化（`am62p_dss_safety_buffer()` が
  裏バッファを返し、`am62p_dss_safety_flip()` で BA を差し替え）。稼働/停止の切り替え時は 2 フレーム連続で
  全面描画して両バッファを揃える。
- 再描画はスナップショット更新（10 Hz）・ウインカー位相・稼働状態の変化時のみ。停止中はカードのアニメのため毎回。
- GO は待たない。保留中なら書いた値はその GO に乗り、無ければ立てるだけ。アプリ（毎 vsync）と安全層（10 Hz）が
  同じ VP の GO を共有しても停止しない。以前は安全層のフリップ 1 回に 39 ms 待ち、アプリフレームの取りこぼしが出ていた。
- 結果: 帯の描画 7.4 ms + フラッシュ 0.5 ms、バースト 8 枚すべて完全な帯。

### フレームバッファの所有権（枚数で誤魔化さない）

- R5F の DSS ドライバは vsync 割り込みで GO ビットがクリアされたことを確認してから「表示中フレーム番号
  （`app_seq_shown`）」を更新する（コミット直後に vsync が来てラッチされなかった場合は据え置き）。コミット中に
  vsync を跨いだ場合は影レジスタを再度書いてラッチの半端を防ぐ。
- A53 は毎 vsync の `CLUSTER_IPC_VSYNC` でその番号を受け取り、「表示中」と「送信済み未表示」の 2 枚を避けて
  3 枚目に描く。フリップ遅延が伸びても表示中のバッファには書かない。3 枚で必要十分。
- 安全層のフリップは、アプリが毎 vsync GO を出している間は BA だけ書いてその GO に乗り、アプリフレームが 50 ms
  来ないときだけ自分で GO を立てる（GO の二重書き手を排除）。
- バースト撮影 8 枚 × 2 回で欠けたフレーム無し、`go_waits` 4 / 3700 フレーム。

## 一枚の画面を安全側と非安全側で分担する（2026-09-06）

「安全な帯」と「非安全な下半分」という領域分けはやめ、**画面全体のデザインを先に決めてから、その中で安全に
かかわる要素だけをマイコン（R5F）が描く**方式にした。デザインは `include/cluster/ui_layout.h` に一元化し、R5F の
安全層レンダラ（Slint の `platform/fw/ui/safety.slint`。実機 R5F だけが描く）と Full UI（Supervisor のリッチ UI
`supervisor/rich_ui` の `cluster.slint` / `medmon.slint`）が同じ座標定義を共有する。
R5F は安全要素だけを所定の位置に描き、それ以外は透明のまま残す。アプリが落ちても絵は形を
保ったまま装飾だけが消え、安全要素は同じ位置に残る。
（QEMU/シミュレータには安全層もリッチ UI も無い。）

- **メータークラスター**: 速度の数字・ギア・READY・燃料残（5 セグメント＋リットル）・ウインカー/エンジン/燃料灯が R5F。
  2 つのダイヤル（目盛り・グラデーションの円弧）、DRIVE INFO、TRIP/ODO/RANGE INDEX、時計、パワーバー、
  ブランドはリッチ UI。
- **医療モニター**: 現在値（HR・SpO2・RESP の大きな数字とアラーム状態、LEAD OFF / SIGNAL メッセージ）が R5F。
  波形履歴（ECG I/II/III・SpO2 プレチスモ・呼吸の掃引トレース）と患者バー、アラーム上下限がリッチ UI。日本光電
  ベッドサイドモニターの構成に合わせた。**要件: 履歴グラフは死んでもよいが現在値は絶対に死なない** ——
  現在値は R5F の安全層にあるので、アプリがクラッシュしてリッチ UI が消えても数値は消えない。

### どちらのデザインを描くか（シーン選択）

`plat_scene()`（`platform_core.c`）が決める。Supervisor が報告するアプリのうち、最後に LOADED/RUNNING に
なったものの ID で判定し、`medmon*` なら医療、それ以外はクラスター。そのアプリが fault/restart しても
デザインは維持されるので、アプリ不在の間も安全値はその位置に残る。R5F シェルの `plat scene auto|cluster|medical`
で手動上書きもできる。

### 描画コストと差分描画

安全層・アプリとも整数演算＋自前の平方根/三角関数（libm なし。アプリは llext なのでカーネル公開シンボルしか
使えない）で、`ui_draw.c` にアンチエイリアスの円弧・線・センタリング/右寄せテキストを実装した。円弧は掃引外の
画素を角度計算なしで外積 2 回だけで捨て、塗り帯は平方根を省く。差分描画版 `ui_*_arc_clip()` は変化した角度
範囲だけを塗り直す。ホスト計測（CPU 時間）で当時の C のクラスターアプリ 1 フレーム約 0.5 ms、医療アプリ約 0.9 ms。

### 合成エンジン経由の提示

R5F は 2 枚のプレーンを、ハードウェア合成エンジン [hwlayer-manager](https://github.com/signal-slot/hwlayer-manager) を通して出す（`platform/fw/src/compositor.c`）。
エンジンのバックエンドは、2 枚のプレーンを持つ表示ドライバー用の `ce_twoplane.c` である。
このファイルは hwlayer-manager の `backends/twoplane/` にあるものをビルドする（2026-11-23 までの実機確認では、このリポジトリの `platform/fw/src/` に写しがあった）。Zephyr との接続（割り込みの禁止、vsync ごとのセマフォ、バッファの表、ドライバーの関数表）は `platform/fw/src/twoplane_zephyr.c` と `twoplane_zephyr.h` が持つ。
エンジン本体（`composition-ffi`）は、ファームウェアの Rust クレートに rlib として入る。hwlayer-manager の Zephyr モジュールの `CONFIG_COMPOSITION_ENGINE` は使わない（Rust のコードを持たないファームウェア用である）。
hwlayer-manager のコミットは `west.yml` が固定する。2026-12-21 に `3ec4792b` にした。この組み合わせでは、AM62P の R5F と Verdin iMX95 の M7 がビルドできる（2026-12-21）。AM62P では Torizon から kexec で 1 回動かした（2026-12-22）。2 層がパネルに出て、リッチ UI は 120 フレームを約 2021 ms で描き続け（2 分あまり、フレームの抜けなし）、アプリの fault でリッチ UI が消えて戻った。この回は R5F のコンソールをつないでいないので、最初の絵の時刻と、プランナーが載るスレッドのスタックは測り直していない。eMMC の boot1 からの起動と iMX95 は、この組み合わせでは動かしていない。下の実機の値は、`4e698d3` と写しのバックエンドで測ったものである。hwlayer-manager の側では、`backends/twoplane/` のバックエンドを `0f4cca01` で AM62P の R5F に載せて動かしている（2026-11-30、hwlayer-manager の `docs/m3-am62p-report.md`）。
AM62P では、`platform/fw/src/display_port_am62p.c` が DSS ドライバーの API をそのまま渡す。

実機（Verdin AM62P、SBL からの電源投入起動）での結果：

- 2026-11-21：約 2 万回の提示で、拒否 0、ラッチのタイムアウト 0。アプリを止めると安全層が不透明になってアプリ面が消え、アプリを起動し直すとアプリ面が戻った。
- 2026-11-22：起動から 207 秒で、提示 16267 回、拒否 0、ラッチのタイムアウト 0、アンダーフロー 0。最初の絵（合成）は R5F の 241 ms で、2026-11-19 と同じだった。
- 2026-11-22（`display_port.h` と `ce_twoplane.c` に分けたあと）：最初の絵（合成）は R5F の 241 ms で、分ける前と同じだった。vsync 3506 回の時点で、提示 4594 回、拒否 0、ラッチのタイムアウト 0、アンダーフロー 0、同期の喪失 0。提示と破棄の比率と、スレッドのスタックの使用量は、分ける前の測定と同じだった。

- **1 回の提示は両方のプレーン**：安全層の描き直しも、アプリのフレームの到着も、「アプリ面（あれば）＋安全層」の 1 フレームとしてエンジンに渡す。GO の相乗りは上のとおりで変わらない。
- **画面にある絵は、エンジンが presented と報告した絵**：ドライバは GO を立てたあとにコミットを数え（`am62p_dss_commit_count`）、vsync で GO が下りていればそこまでを「載った」とする（`am62p_dss_latched_count`、GO ビットを直接読むので割り込みの前でも正しい）。バックエンドは、コミット後の数に「載った数」が届いた提出を LATCHED とする。報告が 1 vsync 遅れることはあっても、早まることはない。
- **安全層のバッファの所有権**：エンジンが「提出済みでも表示中でもない」と言うバッファにだけ描く（以前の `safety_back_free` と同じ判定）。
- **最初の絵の点灯**：以前は vsync 割り込みの中でバックライトを点けていた。今は vsync ごとに起きるスレッド（優先度 -1、協調）が、エンジンのイベントを受け取った直後に同じ判定で点ける。A53 への `CLUSTER_IPC_VSYNC` もこのスレッドが送り、`app_seq_shown` は presented になった提出のフレーム番号である。
- **差し替え**：未ラッチの提出は新しい提出で置き換わる（`replace_pending`）。置き換わる直前にラッチされていた提出は、置き換えより先に presented として記録される（hwlayer-manager の `Engine::commit`）。

### アプリフレームの受け渡し（描きかけを絶対に出さない）

Supervisor はアプリごとに自分専有の front バッファを持ち、アプリの `present()` で完成フレームをそこへコピーする
（`supervisor/core/display.c`）。コンポジタはこの front だけを読み、アプリが今まさに描いているサーフェスは
決して読まない。ロックは 8 ms のタイムアウト付きで、`present()` が長引く vsync はスキップして前フレームを保持
（`front_busy` で計数）。安全層は R5F 自身の DSS プレーンなので、コンポジタは受け取った RGB565 フレームを
そのまま 1 回コピーで出す（画素ごとの合成は不要）。アプリが居ない間は黒で埋める。

### 安全層とアプリ面の切り替え（中間の絵を出さない、2026-11-12）

電源投入時、R5F の絵が出たあと一度ちらつき、リッチ UI が合成されるまで安全層の要素だけが黒地に出ていた
（2026-11-11、SBL 経由の起動）。原因は切り替えの条件にあった。

- 以前の条件: Supervisor が「アプリが RUNNING」と知らせた時点で安全層を透明にしていた
  （`plat_rich_ui_alive()`）。リッチ UI の最初のフレームはその約 1 秒後に来る。その間アプリ面は無効で、
  透明な安全層の下は DSS の既定色（黒）だった。
- 逆方向も同じ形だった。`app_alive = 0` のフレームでアプリ面を即座に無効にし、安全層が不透明に描き直される
  のは次の描画（最大 33 ms 後 + 描画時間 + vsync）だった。アプリの fault のたびに数フレーム黒が見えた。

今の規則（`platform/fw/src/display_hw.c`、`drivers/display/display_am62p_dss.c`）:

- 安全層を透明にするのは、(1) Supervisor がアプリを RUNNING と報告し、(2) 最新の `CLUSTER_IPC_FRAME` が
  生きたフレームで、(3) DSS がアプリ面の有効化を vsync でラッチした
  （`am62p_dss_app_plane_on_screen()`）あと。最初のフレームは不透明な安全層の下で有効になるので、
  ラッチ前後で画面は変わらない。
- アプリ面を無効にするのは、不透明な安全層のフリップがラッチされたあと（`front_opaque`）。
- A53 のハートビートが途絶えたら、次の生きたフレームが来るまでアプリ面の絵は使わない。
- 切り替えが必要になったら 30 Hz の描画周期を待たずに次の 10 ms tick で描く
  （`fw_display_transition_due()`）。

電源投入後に最初に見える絵（`platform/fw/src/first_picture.h`、`CONFIG_MCUI_FW_FIRST_PICTURE_COMPOSED`）:

- R5F は DSS、DSI、ブリッジを起動直後に立ち上げるが、バックライト（`main_gpio1` 16、パネルドライバの
  `panel_sn65dsi83_backlight()`）は点けない。パネルは暗いまま走査されている。
- 待つあいだ、安全層は透明な形（アプリが生きているときの形）で描いてラッチしておく。値が変わったら
  その矩形だけ描き直す。不透明なメーター枠（1 枚 60〜110 ms）は描かない。
- アプリの 1 フレーム目のラッチ（アプリ面の有効化とバッファが同じ GO でラッチされた vsync）で、
  DSS の割り込みの中からバックライトを点ける。最初に光る 1 枚が、安全層とリッチ UI を重ねた絵になる。
- `CONFIG_MCUI_FW_FIRST_PICTURE_DEADLINE_MS`（既定 1500 ms、R5F の uptime）までにアプリの絵が
  ラッチされなければ、安全層を不透明に描き直し、そのフリップがラッチされた vsync でバックライトを点ける
  （これまでの起動時の絵）。期限のあとに来たアプリのフレームは、点灯後に通常の切り替えで加わる。
- 点灯後の規則（A53 の停止、再起動）は上のとおりで変わらない。バックライトは消さない。
- 判断は `first_picture.c` にあり、`tests/first_picture` がホストで確かめる。

Supervisor 側は、リッチ UI の 1 フレーム目（GPU が描き終えたもの）をそのまま R5F に渡す
（`supervisor/core/rich_ui.c`）。以前は 1 フレーム目を捨てて描き直しており、3 vsync 遅れていた。

#### 起動時刻の記録（1 回の起動で両コンソールに出る）

- SBL stage2（A53 のコンソール）: `[YKTL] s1in 0 sini ... mcur N` と
  `[YKTL] us since stage1 entry = GTC us + N`。stage1 の先頭からの µs と、GTC との差。
- Supervisor（A53 のコンソール、最初のフレームが R5F の面に載ったあと 1 回）:
  `[YKTL] a53 us of the system counter ...: entry kernel main app`、
  `[YKTL] a53 rich UI: thread egl built rendered gpu sent vsync shown`、
  `[YKTL] a53 shaders: N compiled on the board, M taken from the precompiled table`。
  値は GTC の µs（A53 の generic timer は GTC を数える）。SBL の行の N を足すと stage1 先頭からの時刻になる。
- R5F（R5F のコンソール、パネルが点灯し安全層が透明になったあと 1 回）:
  `[YKTL] r5f uptime ms: display up, safety layer latched, first A53 frame latched, backlight on (composite | own picture ...), seen, layer first rendered transparent A to B, layer transparent over the A53 frame; longest main loop pass L ms (K locked) from U, longest touch poll P ms from Q`。
  R5F の uptime（SBL が R5F を放した時点が 0）。`first A53 frame latched` は Supervisor の `shown` と同じ
  ラッチなので、`shown` − `first A53 frame latched` が R5F の 0 点の GTC 時刻になる。
  `backlight on` が最初に光った時刻で、`composite` ならその vsync は `first A53 frame latched` と同じ。
  `seen` はメインループがアプリの絵を初めて認めた時刻、`longest main loop pass` はその時点までで
  最も長かった 1 周（うちモデルのロックを持っていた時間、始まった時刻）、`longest touch poll` は
  タッチコントローラの I2C 読み出しで最も長かった 1 回。
- R5F はメインループの 20 周目に、DM が断った TISCI 要求を 1 行で出す
  （`tisci_poll: N request(s) refused (NACK), msg dev [arg arg]: ...`）。以前は 1 件ごとに即座に 1 行出しており、
  パネルの立ち上げ中に 5 行（約 27 ms）かかっていた。

### 解決済み: 実機でのアプリ再ロード（2026-09-06）

**症状**: アプリの stop→start やフォールト再起動で、再ロードしたアプリの `.text` を EL0 実行しようとして
命令アボート（EC 0x20, IFSC 0x0f = level 3 権限フォールト）になる。初回ロードは正常、再ロードで非決定的に発生。

**原因**: xlat テーブル枯渇でも `CONFIG_ASSERT` 握りつぶしでもない（この Zephyr の `new_table()` は枯渇時に
`k_panic()` するので枯渇なら停止する）。実体は arm64 の userspace メモリドメインのライフサイクルのバグで、
本ツリー（af17c0c8, 2026-07-29）は直後（2026-08）の upstream 修正を含んでいなかった:
- **805054b**: `arch_mem_domain_init()` の ASID 割り当てが単純ラウンドロビンで、生存中の別ドメインと
  ASID が衝突しうる → TLB（ASID タグ）が新ドメインに旧ドメインの権限を返す。
- **f2dee5f**: `arch_mem_domain_deinit()` がページテーブルを破棄するのに TLB を無効化していない → ASID を
  再利用した次のドメインが旧エントリを踏む。

**修正**: 上記 2 コミットを Zephyr workspace の `zephyr/arch/arm64/core/mmu.c` にバックポート
（`arch_mem_domain_init` は domain_list を走査して未使用 ASID を選ぶ、`arch_mem_domain_deinit` は破棄後に
`invalidate_tlb_all()`）。さらに Supervisor は**インカーネーションごとにメモリドメインを作り直す**
（`domain_setup`/`domain_teardown`, app_runtime.c）: 再ロードした llext を必ず新品のページテーブルに載せ、
永続ドメインでの add/remove パーティション churn（globalize/privatize の不整合）を完全に回避する。

**検証**: シェル再ロード 4 回＋タッチ再ロード 3 回で faults=0・クラッシュ無し（実機）。twister 40/40 パス
（qemu_cortex_a53 が同 mmu.c を通す）。
