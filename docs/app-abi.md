# アプリ ABI と capability API

## パッケージ（`include/mcui/pkg.h`）

| フィールド | 内容 |
| --- | --- |
| `magic` | `MCUIPKG1` |
| `format_version` | 1 |
| `elf_offset/size` | ARM64 relocatable ELF（LLEXT） |
| `assets_offset/size` | 任意の静的 asset |
| `key_id` | 署名鍵の識別子 |
| `manifest` | app_id、version、ABI、heap/stack/thread/surface/GPU 上限、capability、entry、restart policy |
| `content_hash` | SHA-512(elf ‖ assets) |
| `signature` | Ed25519（署名フィールド直前までの全ヘッダに対して） |

manifest は `apps/<name>/app.json` から `pkgtool.py sign` が生成する。

## エントリポイント

```c
int cluster_app_main(const struct cluster_app_context *ctx);
```

`ctx` には ABI 版、app_id、version、許可 capability、heap の base/size、再起動回数、前回の fault 理由が入る。`ctx` と heap はアプリ domain の RW partition にある。

## capability と syscall

| capability | syscall |
| --- | --- |
| display | `mcui_surface_get`, `mcui_surface_present` |
| input | `mcui_input_read` |
| sensor | `mcui_sensor_read`, `mcui_snapshot_read`, `mcui_ecg_read` |
| storage | `mcui_store_read`, `mcui_store_write` |
| time | `mcui_time_get` |
| log | `mcui_log` |
| gpu | `mcui_gpu_ctx_create`, `mcui_gpu_submit`, `mcui_gpu_ctx_destroy` |
| threads | `mcui_thread_create` |
| （常時） | `mcui_wait`, `mcui_exit` |

`mcui_wait` は VSYNC / INPUT / SENSOR / ECG / TERMINATE のイベントを待つ。TERMINATE は Supervisor からの終了通知で、アプリはこれを受けたら戻り値で終了する（capability API の「アプリ終了通知」）。

## SDK ランタイム（`sdk/runtime`）

アプリ domain 内で完結する最小ランタイム: `memcpy/memset/memmove/strlen/strcmp`、first-fit heap、`mcui_logf/snprintf`、RGB565 描画、`mcui_div`（チェック付き除算）。

`mcui_div` について: AArch64 の整数除算は 0 除算で例外を出さず 0 を返す。デモが要求する「実際のゼロ除算 fault」は、Rust の checked arithmetic と同じ方法（0 除算を検出して `BRK` 命令を実行）で本物の CPU 例外にしている。Slint/Rust アプリでは Rust の標準の挙動がそのままこれに当たる。

## 互換性ルール

- ABI major が違うパッケージは起動しない。minor は platform 側が新しければ起動する。
- syscall の追加は minor を上げる。既存 syscall の引数変更・削除は major を上げる。

## Rust アプリ（`apps/slint_demo`）

- `#![no_std]`、`crate-type = ["staticlib"]`、target `aarch64-unknown-none`（relocation model は static、panic は abort）。
- syscall は C の `sdk/runtime/rust_shim.c`（`rt_*` 関数）経由で呼ぶ。Zephyr の syscall スタブは inline C なので、Rust から直接は呼べない。
- `#[global_allocator]` は SDK の `mcui_malloc/free`（結合型 first-fit、アプリ partition 内）に載せる。
- `#[panic_handler]` はメッセージをログして `mcui_trap()`（`BRK`）を実行する。Rust の整数 0 除算 panic はこれで本物の CPU 例外になる。
- リンク: cargo の staticlib と SDK ランタイムを `ld -r -T sdk/cmake/app_relocatable.ld` で 1 つの relocatable ELF にまとめる。スクリプトは LLVM が出す関数ごとの `.text.*` などを LLEXT が扱う 4 領域に畳み、`.eh_frame`、`.llvmbc` などを捨てる。
- 使われる再配置は `CALL26/JUMP26`、`ADR_PREL_PG_HI21`、`ADD_ABS_LO12_NC`、`LDST*_ABS_LO12_NC`、`ABS64` で、いずれも Zephyr の ARM64 LLEXT が対応する。
- サイズ: Slint software renderer 込みで text 318 KB、rodata 138 KB、パッケージ約 960 KB。
