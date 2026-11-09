# セキュリティ設計

## 信頼境界

| 主体 | 信頼 | 根拠 |
| --- | --- | --- |
| R5F Platform Firmware | 信頼 | 書き換え不可の platform イメージ。安全表示と重要データを所有 |
| A53 Supervisor / GPU Service | 信頼 | platform イメージの一部 |
| アプリパッケージ | 署名検証後に限定的に信頼 | capability で許可した API とマッピング済み partition しか触れない |
| SD カードの内容 | 信頼しない | 署名・ハッシュ・ABI・資源上限を検証してから使う |

## パッケージ検証（`lib/pkg`）

1. ヘッダの magic、format version、サイズ整合、文字列終端を検査する（`-EBADMSG`）。
2. `key_id`（公開鍵の SHA-512 先頭 8 byte）で信頼鍵表を引く（`-ENOKEY`）。信頼鍵は `sdk/keys/*.pub` からビルド時に `trusted_keys.inc` として platform イメージに埋め込まれる。
3. Ed25519 署名をヘッダ先頭から署名フィールド直前までの領域に対して検証する。manifest と content hash はこの領域に含まれる（`-EACCES`）。
4. `SHA-512(elf || assets)` を content hash と比較する（`-EILSEQ`）。
5. ABI major の一致と minor の後方互換を検査する（`-ENOTSUP`）。
6. manifest の資源要求（heap、stack、thread 数、surface）が platform の上限内かを検査する（`-E2BIG`）。

検証が通るまで ELF の 1 byte も loader に渡さない。Supervisor は検証済みパッケージのコピーを保持し、再起動のたびに再検証する（メモリ破損があれば再起動時に拒否される）。

`sdk/tools/pkgtool.py tamper` で作った改ざん版（ELF、manifest、署名、鍵 ID）を `tests/pkg` と `tests/supervisor` が拒否することを確認している。

## 鍵管理

- 開発用の鍵 `sdk/keys/dev_ed25519.pem` と公開鍵 `dev_ed25519.pub` はリポジトリに含めない。最初のビルドで `sdk/tools/devkey.sh` がチェックアウトごとに作る（`.gitignore` 済み）。そのチェックアウトからビルドしたボードは、そのチェックアウトの鍵で署名したアプリだけを受け付ける。別のボードと鍵を揃えたいときは、この 2 ファイルを手で配る。**製品では使わない。**
- 製品鍵は HSM か署名サーバに置き、`sdk/keys/` には公開鍵（`.pub`）だけを入れて platform をビルドする。`MCUI_KEYS_DIR` で場所を変えられる。
- 複数鍵を同時に信頼できるので、鍵のローテーションは「新鍵の公開鍵を追加した platform を配布 → アプリを新鍵で署名 → 旧鍵を除去」の順で行う。

## 実行時の隔離

`docs/architecture.md` の隔離モデルを参照。加えて:

- ログは 1 秒あたり `CONFIG_MCUI_APP_LOG_RATE` 件に制限し、120 byte で切る。
- 永続領域は `/data/<app_id>/<key>` に限定し、key は `[A-Za-z0-9_-]{1,16}`、値は 512 byte 以下。
- GPU コマンドは Supervisor 側のステージングバッファへコピーしてから検証し、範囲外の座標や未知の op は一括で拒否する。
- スレッド生成は manifest の `max_threads` を上限とし、生成したスレッドもアプリのライフサイクルで一括停止する。

## 既知の弱点

- AArch64 の kernel text は user mode から読み出し・実行可能である（Zephyr の設計）。アプリは Supervisor の**コード**を読めるが、データは読めない。
- Zephyr LLEXT は relocatable ELF を kernel 側 heap に配置する。ELF 自体の構造検査は LLEXT に依存する。署名検証がその前段にあるため、署名済みの悪意あるアプリでも「自分の partition 内」で暴れる以上のことはできない設計だが、LLEXT loader の堅牢性は監査対象である。
- CI の成果物は CI がその場で作った開発鍵で署名されており、配布物ではない。
