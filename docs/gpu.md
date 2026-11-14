# GPU（IMG BXS）対応の状況

## いま実装されているもの

- アプリ向け GPU API: `mcui_gpu_ctx_create / submit / destroy`。コマンドは `struct cluster_gpu_cmd`（clear, fill rect, line, vertical gradient, arc）。
- GPU Service（`supervisor/core/gpu_service.c`）: アプリごとの context 上限、投入前の全件検証、fault 時の context 破棄。
- バックエンド: CPU の参照実装がアプリ自身の surface に描く（QEMU と、GPU 無しのビルド）。yakogl の GPU ドライバと YakoGL がビルドに入っていると（`CONFIG_MCUI_GPU_GL`: `CONFIG_YAKOGL` と、`CONFIG_YAKOGL_DRV_GPU_PVR` か `CONFIG_YAKOGL_DRV_GPU_VIVANTE`）、同じコマンドを `supervisor/core/gpu_gl.c` が GPU で描く。実機で動かしたのは PowerVR（AM62P）だけで、Vivante（i.MX8MP）はビルドまで。検証、context の所有、fault 時の破棄は同じ。
- リッチ UI: Supervisor（信頼側）の `supervisor/core/rich_ui.c` が Slint の FemtoVG レンダラーを YakoGL の GL ES 2.0 で動かす（`CONFIG_MCUI_RICH_UI_SLINT`、`supervisor/richui.conf`）。FemtoVG は GL ES 2.0 の API 全体を自分のアドレス空間に要るので、非特権アプリの中では動かない。
- 以下の「机上調査の結果」と「調査項目」は 2026-09-05 時点の記録で、GPU ドライバは今は yakogl が持つ。

## 机上調査の結果（2026-09-05）

- GPU は **BXS-4-64 MC1、BVNC 36.53.104.796**、レジスタ 0x0fd80000、GIC 241。
- **オープンソース経路**: firmware は linux-firmware の `powervr/rogue_36.53.104.796_v1.fw`（LICENSE.powervr: バイナリの再配布可、逆解析禁止、IMG ライセンス製品との組み合わせに限る）。カーネルドライバは mainline `drivers/gpu/drm/imagination`（`ti,am62p-gpu` binding あり）、ユーザ空間は Mesa `pvr`（BXS-4-64 で Vulkan 1.2 conformant、Imagination は kernel 6.16 以降を要求）。TI の mainline DT には gpu/dss/dsi ノードがまだ無く、TI kernel 6.12 にある。
- **TI 経路**: `ti-img-rogue-driver` は MIT または GPLv2、`ti-img-rogue-umlibs`（EGL/GLES/Vulkan と firmware 同梱）は TI-TFL のバイナリで TI デバイス限定、Linux 専用。Zephyr には持ち込めない。
- firmware と公開ドライバの有無への答え: 再配布可能な firmware と公開ソースのドライバ（mainline powervr + Mesa pvr）は存在する。Zephyr 化はこの経路で行い、TI の UM ライブラリは使わない。

## 調査項目

1. ~~BXS-4-64 の firmware の入手と再配布条件~~ → 上記のとおり確定。
2. Zephyr 上での要件: GPU の電源・クロック（TISCI 経由）、割り込み（GIC SPI）、GPU MMU 用ページテーブル（4 KiB、DDR 上）、キャッシュ一貫性（GPU は non-coherent、明示的 clean/invalidate が必要）、firmware ロード。
3. 移植元は TI の `pvrsrvkm` ではなく mainline の `drm/imagination`（`pvr_*.c`、DRM/GEM/scheduler に依存）にする。Zephyr へは DRM 抽象を剥がして、firmware ロード、MMU ページテーブル、ジョブ投入、割り込み、context/リセットの中核を持ち込む。規模は大きい。
4. UM 側: Mesa `pvr` は Vulkan のみ（GLES は Zink 経由）。Slint 側は Vulkan（wgpu）レンダラーを使うか、本 PoC の GPU Service に Slint の描画プリミティブを直接載せる。
5. Slint 側: Slint は Vulkan（wgpu 経由）と OpenGL ES 2.0（FemtoVG）のレンダラーを持つ。**software renderer は本 PoC で非特権アプリの中で動いている**（`apps/slint_demo`、Rust `no_std`、`unsafe-single-threaded` + `libm`、Slint 1.18.0）。GPU レンダラーに替える作業は、Slint の `Platform`/`WindowAdapter` 実装を差し替える範囲で済み、アプリ側のプラットフォーム API は変わらない。

## GPU をアプリ生存単位に結び付ける

- 各アプリの context は GPU MMU の独立したアドレス空間にし、アプリの surface と GPU メモリだけを写像する。
- fault 時: 当該 context のジョブをキャンセル（firmware の kick/abort インタフェース）し、完了か timeout 後に context を破棄、GPU メモリを回収する。GPU hang の場合は GPU リセット（firmware 再ロード）を GPU Service が行い、他アプリの context も再生成する。
- 検証: 非特権アプリから GPU レジスタや他 context のメモリへ直接アクセスできないこと（MMU/firewall）。

## 判定基準

GPU で描画できても、上記の分離と回収が成立しなければ（非特権アプリから安全に使えなければ）GPU 対応は完了としない。
