# jp-pii-sanitizer

A native, offline Japanese PII sanitizer for Windows.
Windows 向けの、ネイティブ・オフラインの日本語 PII サニタイザ。

**Language:** English (below) · [日本語](#日本語)

---

## English

It detects personal information in office documents, replaces it with
placeholders before you send text to an external AI, and can restore the real
values afterward. It runs on-device: **this application makes no network calls**,
and the UI is loaded from a single embedded page with navigation blocked and a
`default-src 'none'` CSP, so nothing can reach out even if the page were compromised.
(The WebView2 *runtime* is a Microsoft component and may talk to Microsoft on its own —
that is outside this application's control.) The detection core is a single Japanese
NER model (ONNX) plus rule-based recognizers.

> ⚠️ **This tool reduces the risk of leaking personal information. It does not
> guarantee that every piece of PII is removed.** See [Disclaimer](#disclaimer).

### What it does

1. **Load** one or more files (`.docx`, `.pptx`, `.xlsx`, `.pdf`, `.csv`, `.txt`, `.msg`, `.eml`).
   For `.msg` and `.eml`, the body and the *attachment file names* are processed; **attachment
   contents are deliberately not opened** — see [docs/cli.md](docs/cli.md#design-decisions).
2. **Detect** candidate PII — person names, organizations, addresses, e-mail
   addresses, phone numbers, postal codes. **File names are scanned too**, because
   they are included in the bundled text (`社員名簿_山田太郎_確認用.csv` leaks a name).
   E-mail addresses, phone numbers and postal codes are always masked automatically,
   including full-width digits, parenthesised and space-separated forms, and `+81`.
3. **Confirm** (opt-out): everything is masked by default; you only *uncheck*
   what should stay, and can *manually add* anything the detector missed.
   To mask only a few items, use the bulk **外す** (uncheck all, or one kind such as
   人名) and tick back just the ones to mask; the header shows "N candidates (M masked)"
   and turns red at zero, and the preview refreshes immediately.
   Each candidate shows **how many places it will mask**, and clicking it scrolls the
   preview to that spot — click again for the next one. The number is the mask count,
   not the detection count, so it always agrees with what you see highlighted.
4. **Sanitize** — replace detected PII with placeholders and download the result.
   - *Reversible*: `{{PERSON_1}}` with a mapping file (`.jsonl`) you keep private.
     It can optionally be **protected with a passphrase** (Argon2id +
     XChaCha20-Poly1305) — see [docs/mapping-encryption.md](docs/mapping-encryption.md).
   - *Irreversible*: redaction like `[人名1]` (no mapping kept).
   - A **safety gate** re-scans the output and warns if any raw value survived.
5. **Restore** — paste the AI's reply plus the mapping to get real values back.

The GUI and the CLI read and write the **same** mapping format, so a mapping saved
in the app can be passed straight to `jp-pii-sanitizer-cli restore --mapping`.

There is also an **Excel add-in** ([`excel/`](excel/README.md)): the same core, driven
cell by cell from a task pane. It adds **column rules** (a column *is* an attribute, so you
mark a column as 人名 / 住所 / 識別子 … and every cell in it becomes one token), writes the
sanitized sheet to a new workbook, and can restore real names either in pasted text or
directly in a sheet. It ships in the `excel\` folder of the release zip (with a small
per-user installer); see `excel\README.txt` there. Design and protocol:
[docs/excel-helper.md](docs/excel-helper.md).

The confirmation UI highlights exactly what will be masked (the same matcher the
sanitizer uses), so the preview and the result always agree.

### Design in brief

- Detection uses `tsmatz/xlm-roberta-ner-japanese` (MIT) exported to ONNX (fp16),
  plus PCRE2 recognizers and Sudachi morphology.
- **Opt-out, not opt-in.** Over-masking is safe; under-masking is dangerous.
- **No silent "nothing found".** Plain text is decoded as UTF-8, then cp932
  (Shift_JIS — the usual encoding of Japanese business CSV/TXT). Whatever reaches
  the detector is guaranteed valid UTF-8, and an encoding error is reported rather
  than degrading into a clean-looking zero-hit scan.

### Download and run (Windows 11+)

1. Download `jp-pii-sanitizer-vX.Y.Z-win-x64.zip` from [Releases](../../releases).
2. Extract it to a writable folder (Desktop, Downloads, …).
3. Double-click `jp-pii-sanitizer.exe`.

- **Windows 11 or later** — the WebView2 runtime ships with Windows 11.
- **No administrator rights required** — it writes only to `%LOCALAPPDATA%`.
- **Unsigned build.** SmartScreen may show "Windows protected your PC" on first
  launch; choose **More info → Run anyway** (no admin needed), or build it
  yourself.

### Command-line interface (CLI)

Besides the GUI there is a scriptable CLI, `jp-pii-sanitizer-cli`, for batch and
headless use. Unlike the GUI (Windows/WebView2), the CLI builds and runs on
Linux/macOS too. It ships in the portable ZIP next to the GUI.

```sh
# 1. detect candidates for review
jp-pii-sanitizer-cli detect report.docx notes.pdf -o candidates.jsonl

# 2. edit candidates.jsonl (delete false positives, add misses), then mask
jp-pii-sanitizer-cli mask report.docx notes.pdf --candidates candidates.jsonl \
    --reversible --mapping mapping.jsonl -o masked.txt

# 3. after the AI replies, restore real values
jp-pii-sanitizer-cli restore --mapping mapping.jsonl -i ai_reply.txt -o final.txt
```

- **The candidate file is the authority.** `mask --candidates f` masks exactly
  the terms in `f` (plus always-automatic e-mail/phone/postal) and needs no
  model. Human review is your workflow: edit the JSONL between `detect` and
  `mask`. With no `--candidates`, `mask` auto-detects and masks everything
  (opt-out).
- **Default is irreversible** (`[人名1]`-style, no mapping written). Add
  `--reversible --mapping map.jsonl` to keep a private mapping for `restore`.
- **Candidate JSONL** is one object per line —
  `{"type":"PERSON","text":"田中 太郎"}` (`type` ∈ PERSON/ORGANIZATION/LOCATION).
- **Data tables (csv/xlsx).** Prose and tables are masked in one invocation so
  they share one mapping (the same person in a document and a spreadsheet gets
  the same token). Give columns per file via a `--tables` JSONL —
  `{"file":"list.csv","header_row":1,"name_cols":["氏名"],"company_cols":["取引先"]}`
  — or for a single table use flags: `--table --header-row N --sheet NAME
  --name-cols A,B --company-cols C` (columns by header name or 1-based index).
  `detect … --tables-out tables.jsonl` writes a starter you can edit. Table
  output is a count summary only; raw rows never reach the AI.
- Formats: `.docx .pptx .xlsx .pdf .csv .txt .msg .eml`. Run `--help` for all options.
  The mapping file is your most sensitive artifact — treat it like a password
  and delete it when done.

**Sanitizing a whole folder in place (`sanitize-tree`).** For thousands of files
that must be kept in their original format, the CLI can walk a folder
recursively and overwrite each file with PII masked, loading the model once:

```sh
jp-pii-sanitizer-cli sanitize-tree D:\archive --dry-run     # count only, nothing written
jp-pii-sanitizer-cli sanitize-tree D:\archive                # backup to D:\archive_backup_<timestamp>, then overwrite
jp-pii-sanitizer-cli sanitize-tree D:\archive --resume       # continue an interrupted run
```

- Irreversible, masks everything it detects (over-detection is accepted; there is
  no per-file review). `.txt .md .csv .docx .xlsx .pptx` (+ `.docm .xlsm .pptm`)
  are rewritten in their own format: Word/PowerPoint text runs, headers, footers,
  footnotes, comments, notes, document properties (author/company), Excel shared
  strings and furigana. Spreadsheet columns whose header says name/phone/
  e-mail/address/company/ID are masked cell by cell. `.pdf` cannot be edited and is
  written out as `<name>.pdf.txt` next to it (the PDF moves to the backup).
  `.msg .eml` are left untouched and reported.
- **A backup is taken by default** into `<dir>_backup_<timestamp>` (same relative
  paths); `--backup DIR` chooses the place, `--no-backup` skips it. Files are
  replaced through a temp file, so an interrupted run never leaves a half-written
  document.
- **A file that fails the safety gate is not overwritten** (status `failed`,
  exit code 3). Each file gets one JSONL line in `report.jsonl` (status, counts,
  warnings such as "18 images could not be inspected"); raw PII never goes to the report.
- Images, embedded objects and macros inside Office files cannot be inspected —
  the report warns about them.

> Design & implementation notes (why the CLI is shaped this way): [docs/cli.md](docs/cli.md).

### Build from source

See [cpp/README.md](cpp/README.md). In short: Linux/WSL (for the conformance
tests) or Windows/MSVC (for the shipping app); fetch the C++ dependencies and
the model/dictionary bundle, then `cmake --build`. The large assets (~530 MB
ONNX model, tokenizer, Sudachi dictionary) are **not** in this repository — they
are attached to the Release and fetched by a script.

### Disclaimer

This software is provided under the Apache License 2.0 on an "AS IS" basis,
without warranties of any kind. It assists with masking personal information but
**does not guarantee that all PII is detected or removed.** False negatives and
false positives both occur. Structured identifiers (account numbers, employee
IDs, dates of birth, card numbers) are **out of scope.** The default is to mask
everything and let the operator opt out — **a human must review the output
before it is sent anywhere.** You are solely responsible for verifying the
result.

### License

Apache License 2.0 — see [LICENSE](LICENSE) and [NOTICE](NOTICE). Third-party
components and the NER model remain under their own licenses; see [NOTICE](NOTICE).
All sample and test data is synthetic — no real personal information is included.

---

## 日本語

オフィス文書に含まれる個人情報を検出し、社内外の AI に渡す前にプレースホルダへ置き換え、
後から実名に戻せます。端末内で完結します。**本アプリはネットワーク通信を行いません**。
UI は埋め込みの 1 枚を読むだけで、遷移を全拒否し、CSP を `default-src 'none'` にしてあるので、
万が一 UI を乗っ取られても外へ出る先がありません。（WebView2 の**ランタイム自体**は Microsoft の
部品で、独自に Microsoft と通信し得ます。そこは本アプリの制御外です。）
検知の中核は単一の日本語 NER モデル（ONNX）＋ルールベース認識器です。

> ⚠️ **本ツールは個人情報の漏えいリスクを下げますが、すべての PII の除去を保証しません。**
> [免責事項](#免責事項)を参照してください。

### できること

1. **読み込み**: 1つ以上のファイル（`.docx` / `.pptx` / `.xlsx` / `.pdf` / `.csv` / `.txt` / `.msg` / `.eml`）。
   `.msg` と `.eml` は本文と*添付ファイル名*が対象で、**添付の中身は意図的に開きません**
   （理由は [docs/cli.md](docs/cli.md#日本語)）。
2. **検出**: 人名・組織名・住所・メールアドレス・電話番号・郵便番号の候補。
   **ファイル名も検出対象**です（束ねたテキストに載るため。`社員名簿_山田太郎_確認用.csv` は氏名の漏洩になります）。
   メール・電話・郵便番号は常時自動でマスクします。全角数字、括弧区切り、空白区切り、
   `+81` の国番号付きも対象です。
3. **確定（opt-out）**: 既定は全マスク。残すものだけ*チェックを外し*、検出漏れは*手動で追記*できます。
   一部だけ伏せたいときは、一括の **外す**（すべて、または 人名 など種別ごと）で全部外してから
   伏せる語だけチェックを付け直します。見出しに「N 件（マスク M 件）」が出て 0 件なら赤くなり、
   プレビューはすぐ更新されます。
   候補ごとに**何箇所マスクするか**が出て、クリックするとプレビューのその箇所へ飛びます
   （続けて押すと次へ）。この数はマスク箇所数で、検知回数ではありません。画面のハイライトと
   必ず一致します。
4. **サニタイズ**: 検出した PII をプレースホルダに置換して結果をダウンロード。
   - *可逆*: `{{PERSON_1}}` ＋ 対応表ファイル（`.jsonl`・厳重管理）。
     任意で**パスフレーズ保護**できます（Argon2id + XChaCha20-Poly1305。
     詳細は [docs/mapping-encryption.md](docs/mapping-encryption.md)）。
   - *不可逆*: `[人名1]` の墨消し（対応表なし）。
   - **安全ゲート**が出力を再走査し、生の値が残っていれば警告します。
5. **逆置換**: AI の返答と対応表を貼り付けて実名に戻します。

GUI と CLI は**同じ**対応表フォーマットを読み書きします。アプリで保存した対応表は、
そのまま `jp-pii-sanitizer-cli restore --mapping` に渡せます。

**Excel アドイン**（[`excel/`](excel/README.md)）もあります。同じコアをタスクペインから
セル単位で動かすもので、**列指定**（表では列＝属性なので、列を 人名／住所／識別子… と
決めるとその列のセルが丸ごと 1 トークンになる）、サニタイズ済みシートの別ブック出力、
貼り付けた文章でもシート上でも実名に戻せる復元を備えます。配布 zip の `excel\` フォルダに
入っています（小さな per-user インストーラ付き。入れ方はそこの `README.txt`）。設計とプロトコル:
[docs/excel-helper.md](docs/excel-helper.md)。

確定画面は、実際にマスクされる箇所（サニタイザと同じマッチャ）をハイライトするので、
プレビューと結果が常に一致します。

### 設計の要点

- 検知は `tsmatz/xlm-roberta-ner-japanese`（MIT）を ONNX(fp16) 化
  したもの＋ PCRE2 認識器＋ Sudachi 形態素。
- **opt-in ではなく opt-out。** 過剰マスクは安全側、取りこぼしは危険側。
- **「0件」を黙って返さない。** 平文は UTF-8 →
  cp932（Shift_JIS。日本語の業務 CSV/TXT は普通にこれ）の順に復号します。検知器に渡る
  テキストは正当な UTF-8 であることを保証し、文字コードの異常は「検出0件」に化けさせず
  エラーとして報告します。

### ダウンロードと実行（Windows 11 以降）

1. [Releases](../../releases) から `jp-pii-sanitizer-vX.Y.Z-win-x64.zip` をダウンロード。
2. 書き込みできる場所（デスクトップ、ダウンロード等）に展開。
3. `jp-pii-sanitizer.exe` をダブルクリック。

- **Windows 11 以降**（WebView2 ランタイムが標準搭載）。
- **管理者権限は不要**（`%LOCALAPPDATA%` にのみ書き込み）。
- **未署名**のため初回に SmartScreen 警告が出ることがあります。［詳細情報］→［実行］で起動
  できます（管理者権限不要）。あるいは自分でビルドしてください。

### コマンドラインインターフェース（CLI）

GUI とは別に、バッチ・ヘッドレス用途向けの CLI `jp-pii-sanitizer-cli` があります。
GUI（Windows/WebView2）と違い、CLI は Linux/macOS でもビルド・実行できます。
ポータブル ZIP に GUI と同梱されています。

```sh
# 1. 候補を検出（レビュー用）
jp-pii-sanitizer-cli detect report.docx notes.pdf -o candidates.jsonl

# 2. candidates.jsonl を編集（誤検知を削除・漏れを追記）してマスク
jp-pii-sanitizer-cli mask report.docx notes.pdf --candidates candidates.jsonl \
    --reversible --mapping mapping.jsonl -o masked.txt

# 3. AI の返答を実名に戻す
jp-pii-sanitizer-cli restore --mapping mapping.jsonl -i ai_reply.txt -o final.txt
```

- **候補ファイルが権威。** `mask --candidates f` は `f` の語（＋常時自動のメール／電話／
  郵便）だけをマスクし、モデルは不要。レビューはあなたのワークフロー＝`detect` と `mask`
  の間で JSONL を編集します。`--candidates` 無しの `mask` は自動検出して全マスク（opt-out）。
- **既定は不可逆**（`[人名1]` 形式・対応表を書かない）。`--reversible --mapping map.jsonl`
  で `restore` 用の対応表を残します。
- **候補 JSONL** は 1 行 1 オブジェクト —
  `{"type":"PERSON","text":"田中 太郎"}`（`type` は PERSON／ORGANIZATION／LOCATION）。
- **データ表（csv／xlsx）。** prose と表を 1 回の呼び出しでマスクするので対応表を共有します
  （文書と表で同じ人物は同じトークン）。列はファイルごとに `--tables` JSONL で指定 —
  `{"file":"list.csv","header_row":1,"name_cols":["氏名"],"company_cols":["取引先"]}`
  — 単一表ならフラグ `--table --header-row N --sheet NAME --name-cols A,B
  --company-cols C`（列は見出し名 or 1始まり番号）。`detect … --tables-out tables.jsonl`
  で編集用の雛形を出力できます。表の出力は件数要約のみで、生の行は AI に渡りません。
- 対応形式: `.docx .pptx .xlsx .pdf .csv .txt .msg .eml`。全オプションは `--help`。
  対応表ファイルは最も機微な成果物です。パスワードのように扱い、不要になったら削除してください。

**フォルダ配下をまとめて上書き（`sanitize-tree`）。** 数千件のファイルを元の形式のまま
残したい場合、フォルダを再帰的に辿り、モデルを 1 回だけ読み込んで 1 件ずつ上書きできます。

```sh
jp-pii-sanitizer-cli sanitize-tree D:\archive --dry-run     # 件数だけ数える（何も書かない）
jp-pii-sanitizer-cli sanitize-tree D:\archive                # D:\archive_backup_<日時> に退避してから上書き
jp-pii-sanitizer-cli sanitize-tree D:\archive --resume       # 中断した続きから
```

- 不可逆で、検出したものはすべてマスクします（過検出は許容。ファイルごとのレビューは
  ありません）。`.txt .md .csv .docx .xlsx .pptx`（＋`.docm .xlsm .pptm`）は元の形式のまま
  書き戻します。Word／PowerPoint の本文・ヘッダー・フッター・脚注・コメント・ノート・
  文書プロパティ（作成者・会社）、Excel の共有文字列とふりがなが対象です。見出しが
  氏名・電話・メール・住所・会社・番号の列はセル丸ごと伏せます。`.pdf` は編集できないので
  隣に `<名前>.pdf.txt` を書き出します（元の PDF はバックアップへ移動）。`.msg .eml` は
  触らずに記録だけ残します。
- **既定でバックアップ**を `<フォルダ>_backup_<日時>` に取ります（相対パスはそのまま）。
  `--backup DIR` で場所を指定、`--no-backup` で省略できます。置き換えは一時ファイル経由なので、
  途中で止まっても書きかけの文書は残りません。
- **安全ゲートに残ったファイルは上書きしません**（status `failed`、終了コード 3）。
  結果は `report.jsonl` に 1 ファイル 1 行（状態・件数・「画像 18 件は確認できません」などの警告）。
  生の個人情報は report に書きません。
- Office ファイル内の画像・埋め込みオブジェクト・マクロの中身は確認できないため、
  report に警告として残します。

> 設計・実装メモ（なぜこの形か）: [docs/cli.md](docs/cli.md)。

### ソースからのビルド

[cpp/README.md](cpp/README.md) を参照。要約: Linux/WSL（適合試験）または Windows/MSVC
（配布アプリ）で、C++ 依存とモデル/辞書を取得して `cmake --build`。容量の大きいアセット（約 530MB の
ONNX モデル・トークナイザ・Sudachi 辞書）は**リポジトリに含めず**、Release に添付して取得
スクリプトで配置します。

### 免責事項

本ソフトウェアは Apache License 2.0 のもと「現状有姿」で提供され、いかなる保証もありません。
個人情報のマスクを支援しますが、**すべての PII の検出・除去を保証するものではありません。**
検出漏れ（誤陰性）も過検出（誤陽性）も起こり得ます。口座番号・社員番号・生年月日・カード番号
などの構造的な識別子は**対象外**です。既定は全マスク＋opt-out ですが、**送信前に必ず人が出力を
確認してください。** 結果の検証責任は利用者にあります。

### ライセンス

Apache License 2.0（[LICENSE](LICENSE) / [NOTICE](NOTICE)）。第三者コンポーネントと NER モデルは
各自のライセンスに従います（[NOTICE](NOTICE)）。サンプル・テストデータは全て合成で、実在の
個人情報は含みません。
