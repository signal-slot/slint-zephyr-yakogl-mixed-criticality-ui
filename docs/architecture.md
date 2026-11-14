# アーキテクチャ

実行レイヤー（Platform Firmware、Application Supervisor、GPU Service、Rich UI Application）を、このリポジトリでは次のコンポーネントに対応させている。

| レイヤー | 実装 | 実行場所 |
| --- | --- | --- |
| Platform Firmware | `platform/fw`（Zephyrアプリ）+ `lib/platform_core`（移植可能な安全ロジック） | MCU R5F（AM62P） |
| Platform Firmware（i.MX 8M Plus） | `platform/fw_imx8mp`（同じ安全モデルと `platform/fw/ui/safety.slint`） | Cortex-M7 |
| Application Supervisor | `supervisor/core/`（app_runtime, fault, syscalls, sd_store, display） | A53 / Zephyr特権 |
| GPU Service | `supervisor/core/gpu_service.c`、`gpu_gl.c` | A53 / Zephyr特権 |
| リッチ UI | `supervisor/core/rich_ui.c` + crate `supervisor/rich_ui`（Slint、GPU） | A53 / Zephyr特権 |
| アプリ | `apps/*` + `sdk/runtime`（LLEXTとしてロード）。リッチ UI の表示はスロット 0 のアプリの生死に従う | A53 / Zephyr非特権 |
| アプリ ABI / capability API | `include/cluster/abi.h`, `include/mcui/app_api.h` | 両者の境界 |
| パッケージ形式・署名 | `include/mcui/pkg.h`, `lib/pkg`, `sdk/tools/pkgtool.py` | 検証はSupervisor |
| R5F–A53 メッセージ | `include/cluster/ipc.h`, `include/mcui/shm_link.h` | mailbox + 共有メモリ |
| M7–A53 の frame ring（i.MX 8M Plus） | `include/cluster/frame_ring.h`、A53 側は `supervisor/core/link_ring.c` と `link_ring_core.c`、M7 側は `platform/fw_imx8mp/src/app_frame.c` | 共有メモリのみ（割り込み無し）。A53 側はホスト試験まで、実機未確認 |
| M7 の起動、パネルの立ち上げ、WDOG1（i.MX 8M Plus、`route3.conf`） | `supervisor/core/m7_boot.c` と `m7_boot_core.c`、`panel_imx8mp.c`、`wdog_imx.c`。M7 のイメージは `sdk/tools/m7split.py` が作り、second-stage loader が DDR に置く | A53 / Zephyr特権。判断はホスト試験（`tests/m7_boot`）まで、実機未確認 |

## 隔離モデル

- アプリは Zephyr の user mode スレッドとして動く。`k_thread_create(..., K_USER)` で `K_INHERIT_PERMS` を付けないため、kernel object への権限は0個から始まる。
- スロットごとに `k_mem_domain` を1つ持つ。domain には、heap partition、surface partition、LLEXT がロードしたアプリの text/rodata/data/bss partition だけを入れる。周辺機器 MMIO、Supervisor のデータ、他スロットの partition はマッピングされない。
- アプリが利用できる kernel 機能は `app_api.h` の syscall だけである。各 syscall は呼び出しスレッドが属するスロットを引き、manifest で許可された capability を持つ場合だけ処理する。持たない場合は `-EPERM` を返す。
- アプリからのポインタは `k_usermode_from_copy` / `k_usermode_to_copy` / `k_usermode_string_copy` で検証してからしか触らない。不正なポインタは kernel oops となり、そのアプリの fault として処理される。
- kernel object をアプリに直接渡していないので、失効処理は「スレッド停止 + capability マスクの0クリア + イベント/キューの初期化」で完了する。

## 障害と回復

`supervisor/core/fault.c` が `k_sys_fatal_error_handler` を差し替える。

1. fault したスレッドがいずれかのスロットのスレッドで、reason が `K_ERR_KERNEL_PANIC` でなければ、fault を記録して handler から戻る。Zephyr の `z_fatal_error()` はそのスレッドだけを abort する。
2. それ以外（Supervisor 自身、compositor、platform link）の fault は `k_fatal_halt()` で A53 を停止する。R5F の heartbeat 監視が第二段階の回復主体であり、A53／GPU 実行環境を単位として回復させる。アプリ障害を理由に A53 全体を再起動することはしない。

fault 記録後、system workqueue 上の reclaim 処理が次の順序で資源を回収する。

1. fault 記録（例外コンテキストで実施済み）
2. アプリの全スレッドを `k_thread_abort`
3. capability マスクを0にし、イベント・入力キューを初期化
4. GPU context を全破棄（`gpu_ctx_destroy_all`）
5. heap partition と surface partition を 0 クリア、スタックをプールへ返却
6. LLEXT の partition を domain から外し、`llext_unload`
7. restart policy に従って再ロードを予約

再起動は backoff（500 ms → 1 s → 2 s → 4 s → 8 s）を持ち、60 秒以内に 5 回 fault すると `CRASH_LOOP` 状態になる（8 秒間隔で再試行は続く）。platform 側の `input_gen` が変わると待機中でも即時に再試行する。アプリが `CONFIG_MCUI_APP_STABLE_MS` 走り切ると backoff をリセットする。

## 表示

- 安全表示層は R5F 上の Slint（`platform/fw/ui/safety.slint`、ソフトウェアレンダラ）が DSS のオーバーレイプレーンへ ARGB8888 で描く。安全要素以外はアルファ 0 の透明で、アプリが停止すると不透明な背景に切り替えて古いフレームを隠す。Platform core はその元になるモデルと状態だけを持つ。
- 実機では R5F が DSS1 全体（安全層 plane と A53 用 plane、overlay manager、VP1 → DSI）を所有し、A53 は描画済みフレームを物理アドレスで渡す（方式 2、`docs/display-sharing.md`、`docs/display-bringup.md`）。QEMU には R5F が無いので安全層も無く、`supervisor/core/display.c` はアプリのフレームをそのまま出す。
- 安全表示層はフレームカウンタ（`snapshot.safety_frame`、R5F が 1 枚描くごとに +1）を持つ。QEMU の試験（`tests/supervisor` の `test_memfault_terminates_only_the_app`）は安全層が無いので、代わりにスナップショットの世代が進み続けることで platform 側の生存を確認する。

## GPU

`gpu_service.c` は「アプリごとの context、投入前のコマンド検証、fault 時の context 破棄」というサービス境界を実装している。バックエンドは CPU の参照実装と、yakogl の GPU ドライバ（AM62P は PowerVR、i.MX8MP は Vivante）と YakoGL がビルドに入っているとき（`CONFIG_MCUI_GPU_GL`）の GPU 実装（`gpu_gl.c`）。`gpu_gl.c` と `rich_ui.c` は EGL と GL ES 2.0 だけを使い、GPU の種類を名指ししない。リッチ UI はアプリではなく Supervisor の中で GPU で描く。詳細は `docs/gpu.md`。

## SD カード更新

`sd_store.c` は FAT 上に `/apps/<app_id>/{a,b}/app.pkg` と `boot.cfg` を持つ。activate で trial が始まり、trial 中に crash loop になれば元のスロットへ戻す。署名不正や ABI 不一致のパッケージは起動せず、他方のスロットへフォールバックする。詳細は `docs/security.md`。

## 実行スレッド（A53、QEMU 構成）

| スレッド | 優先度 | 役割 |
| --- | --- | --- |
| r5f_sim | 2 | platform core の実行（実機では R5F 側に移る） |
| system workqueue | -1（協調） | fault 後の回収、再起動、rollback |
| main | 0 | 起動、heartbeat 送信 |
| compositor | 8 | 合成、vsync 通知 |
| アプリ | 10 | 非特権、time slice 10 ms |
| shell | 14 | 操作 |
