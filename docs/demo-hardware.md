# デモ用入力装置

デモの fault にはクラッシュ専用ボタン、隠しコマンド、ランダムタイマーを使わない。そのため、fault の原因になる入力はすべて platform（R5F）の実入力である。

## メータークラスター

| 入力 | 実装 | R5F 側の扱い |
| --- | --- | --- |
| イグニッション | トグルスイッチ（GPIO） | `plat_inputs.ignition` |
| アクセル / ブレーキ | ポテンショメータ（ADC）または `+/-` ボタン | `accel_pct` |
| 方向指示器 | レバー（GPIO ×2） | `indicator_left/right` |
| 給油ノズル | 模型の給油口に差すノズル。ノズル側の磁石とリードスイッチ（GPIO、`nozzle` キー） | `nozzle_inserted`。停車中のみ 400 mL/s で給油 |

燃料は走行距離と時間で減る（0.5 mL/m + アイドル 20 mL/s、タンク 4 L）。`0 L` になると R5F がエンジン停止と `FUEL EMPTY` 警告を表示する。サンドボックスのアプリ `apps/cluster` は、燃料 0 では航続指数を出さないだけで fault しない（2026-11-23 まで panic して fault していた）。本物の fault はパネルのタッチで起こす。

## 医療モニター

| 入力 | 実装 | R5F 側の扱い |
| --- | --- | --- |
| ECG シミュレータ | 市販の患者シミュレータ、または R5F 内蔵の合成波形（`simulator_connected`） | 250 Hz、3 誘導 |
| 電極線 | 着脱式スナップ電極。各線の導通を GPIO（`lead0..2` キー）で検出 | `lead_attached` ビット |
| SpO2 | シミュレータ設定値（別系統） | 電極が外れても有効なまま |

電極が外れると R5F は HR/RR を無効（`--`）にし、`LEAD OFF` 警告とブザーを出す。電極外れで fault するアプリは今は無い（以前の C の医療モニターアプリが持っていた）。電極を戻すと `input_gen` が進む。

人体には接続しない。

## QEMU での代替

すべての入力は `mcui plat ...`（Supervisor 側）または `plat set ...`（R5F firmware 側）のシェルで与えられる。`mcui plat fuel <mL>` はタンク残量を直接設定する試験用フックで、デモでは使わない。

## デモ操作（R5F シェル、UART_4）

```
plat set ignition on      # 点火
plat set accel 50         # アクセル 0〜100 %（-100〜-1 でブレーキ）。抵抗と釣り合う速度に収束:
                          # 100 % ≈ 200 km/h, 50 % ≈ 136 km/h, 20 % ≈ 75 km/h
plat set accel 0          # 惰行で減速
plat set blink l|r        # ウインカー
plat set nozzle on        # 停車中に給油（400 mL/s）
plat release              # 物理入力に戻す
```

燃料は 0.32 mL/m + アイドル 3 mL/s（4 L タンクが全開で約 3.5 分。テスト `tests/platform_core` が
「全開 220 s で空」を要求するため実車より大きい）。rpm は各シフト点で約 3000、6 速 200 km/h で約 4500。

A53 側のクラスタアプリは `CONFIG_MCUI_AUTOSTART_APP`（既定 `cluster`）で起動時に自動で起動する。手動では
`mcui app load cluster`（`MCUI_SD_STORE=n` の Verdin 構成では埋め込みパッケージから）。A53 は稼働中スロットの状態を 1 秒ごとに再送するので、ハートビート途切れ後の
「UI DOWN」表示は自動で復帰する。4 分の連続計測: ハートビート間隔最大 109 ms、受信スレッド起床間隔最大 31 ms。

### 2026-09-05 夜の修正（点滅・再起動多発）

- 原因 1: Dahlia に配線していない gpio-keys（給油ノズル・電極）がフローティングで揺れ、入力世代が頻繫に進んで
  Supervisor が fault したアプリを即再試行 → 燃料 0 の除算 fault と組み合わさって crash loop（faults 101）。
  配線するまで `demo_inputs` を `status = "disabled"` に。
- 原因 2: 2 枚のフレームバッファでは R5F の vsync フリップ前に A53 が表示中のバッファを上書きしてティアリング。
  3 枚（トリプルバッファ）に変更。
- 当時の cluster アプリは燃料 0 で除算しないようにした（"RANGE INDEX --"）。今の `apps/cluster`（何も描かない Rust アプリ）も
  燃料 0 mL では fault せず、パネルのタッチで fault する。触れている間は再起動しない（Supervisor が保留し、
  離すと再起動する）。2026-11-23 の AM62P（SBL 起動）で確認した：タッチで fault して再起動を 5 回、
  触れている間はリッチ UI が消えたままで離すと戻ることを所有者が画面で確かめ、燃料が空になる 6 回の間
  fault は 0 回。fault 試験用のアプリ
  `t_divzero` は `mcui app load t_divzero` で明示的に起動する（`hello_crash` は `-DMCUI_EXTRA_APPS=hello_crash` で
  埋め込んだときだけ）。
- 5 分の連続試験（満タン→空）: rich UI の断絶 0 回、fault 0 回、ハートビート警告 0 回。

## シーン切り替えとデモモード（2026-09-06）

画面全体のデザインを 1 枚に統合し、安全要素だけを R5F が描く方式にした（詳細は docs/display-sharing.md）。

- **クラスター**: `mcui app load cluster`（A53 シェル）。R5F: `plat set ignition on; plat set accel 55`。
- **医療モニター**: UI は `supervisor/rich_ui/ui/medmon.slint`。app_id が `medmon` で始まるアプリは無いので、
  デザインは R5F シェルの `plat scene medical` で切り替える。`plat set lead 0 off` などでリード外れ、
  `plat set hr <n>` / `plat set spo2 <n>` で値を変更。
- **デモモード（自動給油）**: R5F シェルの `plat demo on`。燃料 0 で停車後に自動でノズルを挿し、満タンに
  なったら元のアクセル開度に戻して再発進する。`plat demo off` で解除。既定 y（Kconfig
  `MCUI_FW_DEMO_AUTOREFUEL`）。実機で満タン→空→自動給油→再発進の 1 サイクルを確認済み。
  燃料 0 mL で panic していたころの `apps/cluster` は、空になるたびに給油されるまで fault を繰り返した
  （2026-11-23 の AM62P で、起動から 5 分 15 秒後に空になり、約 14 秒に 14 回。2026-11-21 には 24 分で 53 回）。
- **安全層のデザイン強制**: `plat scene auto|cluster|medical`。

注意: 実機ではアプリの再ロード（stop→start / フォールト再起動）が MMU 権限フォールトになる既知問題がある
（docs/display-sharing.md 末尾）。デモ中はブートごとに 1 アプリのみをロードすること。

## 動的ゲージ・起動時走行・タッチで停止/再開（2026-09-06）

- **ゲージ**: クラスターの 2 つのダイヤルはリッチ UI（`supervisor/rich_ui/ui/cluster.slint`）が描き、値の変化を
  150 ms の ease-out アニメーションで追う。
- **起動時から自律走行（ドライブサイクル）**: 車両モデルは R5F 上で Full UI と無関係に常時動く。デモモード
  （既定 on）は 60 秒周期のスロットルプロファイル（`drive_cycle_accel`, inputs.c）を与えるので、電源投入直後から
  シェル操作なしで車が走り、**速度が全域を連続的に上下する**（一定スロットルだと終端速度で頭打ちになり変化しない
  ため）。加速→高速巡航→減速→ほぼ停止→再加速…を繰り返す。`plat set accel N` を打つと自律走行は一時停止し
  手動運転になる（`plat demo on` で自律走行に復帰）。
- **画面タッチで停止/再開**: R5F は ILI2132A の IRQ ドライバが R5F では `gpio_add_callback` に失敗するため、
  I2C で直接ポーリング（`fw_touch_poll`, 30 ms 周期）してタッチを A53 へ送る。A53 は INPUT ケーパビリティを
  持たないアプリ（cluster など）に対し、**タッチ押下でそのアプリを停止**（R5F の安全層だけが残り、速度など
  現在値はライブのまま "RICH UI RESTARTING" 表示）、**指を離すと再開**（`app_touch_press`/`app_touch_release`）。
  フォールト隔離とアプリ再ロードの実機経路でもある。MMU 問題（下記）解決済みなので停止→再開はクラッシュしない。

## 電源投入から即メーター（2026-09-06）

- **U-Boot 永続化**で電源投入 → 直接 Zephyr → **Supervisor が cluster を自動起動**（`CONFIG_MCUI_AUTOSTART_APP`）
  → フルメーター。Torizon のスプラッシュ／黒画面は経由しない（詳細と Linux への戻し方は docs/uboot-boot.md）。
- **初回起動から満メーター**: R5F は初回起動時（アプリがまだ一度も生きていない間）、安全層にメーターの外枠
  （背景・目盛り・数字・ENGINE/DRIVE INFO ラベル・現在値）をフル描画するので、最初に見えるフレームから
  メーターとして成立する。アプリ起動後は R5F は安全要素のみを描く。
  アプリがフォールト／停止したときだけ "FULL UI RESTARTING" を出す（初回起動では出さない）。
  （外枠と動くダイヤルは、リッチ UI の構成（`richui.conf`）では Supervisor のリッチ UI が GPU で描く。
  `apps/cluster` は何も描かない。）