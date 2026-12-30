# UPSTREAM.md — 上流追従の手順と記録

本家 zsh への変更は `patches/` のパッチ列だけで管理する。`upstream/zsh/` は「公式リポジトリの clone にパッチを当てた作業ツリー」であり、ローカルコミットは作成しない。

- **基準版**：`zsh-5.9.3`（`b028730f2476139d657ff4e329ff5c9a6f9781f7`）。`patches/BASE` に記録している
- **変更量**：27 ファイル、+410 行 / -116 行（基準版に対するパッチ 17 本の合計）
- **構成方針**：Windows 固有の処理は `win32/`（互換層）に置く。本家の `Test/` は変更していない

## 1. 新しい版へ追従する

```powershell
python scripts/sync_upstream.py try zsh-5.9.4 --test   # 1. 別ディレクトリで試す
python scripts/sync_upstream.py adopt zsh-5.9.4        # 2. 問題なければ基準版を更新する
pwsh scripts/build.ps1; pwsh scripts/test.ps1          # 3. 本体を作り直して検査する
```

- `try` は公式リポジトリから `fetch` し、`build/sync/zsh-<版>` に作業ツリーを取り出してパッチ（`patches/pending/` を含む）を当て、`build/sync/build-<版>` でビルドと検査まで行う。`upstream/zsh/` には触れない。タグ以外に `origin/master` などのブランチやコミットも指定できる。
- `adopt` は、現在の `upstream/zsh/` の変更が `patches/` に保存済みであることを `verify` で確かめたうえで、`upstream/zsh/` を新しい版へ移し、パッチ列を書き出し直して `patches/BASE` を更新する。本家に取り込まれたバックポートや `pending/` パッチは自動で整理される。

### パッチが衝突したとき

1. `try` が、衝突したパッチの名前と作業ツリーの場所（`build/sync/zsh-<版>`）を表示して停止する。
2. その作業ツリー内のコンフリクトマーカー（`<<<<<<<` など）を手動で解消する。各パッチファイルの先頭に記された目的が判断基準になる。
3. `python scripts/sync_upstream.py try <版> --test --keep` を実行し、手直ししたツリーをそのまま使ってビルドと検査をやり直す。
4. 検査に通ったら `python scripts/sync_upstream.py adopt <版>` を実行する。解消した内容が `patches/` のパッチ列へ反映される。

### ビルドや検査が失敗したとき

| 症状 | 確認・修正する場所 |
|---|---|
| 未宣言の関数でコンパイルが止まる | 本家が新しい POSIX 関数を使い始めた。`win32/include/` に宣言、`win32/src/` に実装を追加する |
| `config.h` の定義が足りない | `win32/include/config.h`（`configure` の生成物に相当する手書きの構成定義） |
| モジュールの追加・削除 | `scripts/gen_zsh_code.py` の `EXCLUDED_MODULES`。除外一覧に無いモジュールは自動で静的リンクされる（`zsh/pcre` は `cmake/pcre2.cmake`） |
| `C:/...` を相対パスと誤認する | 新しく追加された `== '/'` 判定。`IS_ABSPATH` に置き換える（`0008-absolute-paths`） |
| 検査が途中で止まる（ハング） | `python tools/stackdump.py <PID>` で停止位置のスタックを関数名付きで確認する（共有メモリ状態は `python tools/shmdump.py`） |

## 2. 本家ソースへの変更を編集するとき

`upstream/zsh/` 内のファイルを編集した後は、以下のコマンドでパッチ列へ書き出し、整合性を検証する。

```powershell
python scripts/sync_upstream.py export   # upstream/zsh の変更を主題別のパッチへ書き出す
python scripts/sync_upstream.py verify   # 基準版 + patches/ が upstream/zsh と一致するか検査する
```

- `export` は `scripts/sync_upstream.py` 内の `TOPICS` 定義に従って hunk ごとに主題を自動分類する。ほかの主題に一致しない変更は、`Src/` の中なら `0008-absolute-paths` に、`Completion/` と `Functions/` の中なら `0009-shell-functions` に入る。停止するのは、これら以外の場所のファイルを変更したときだけである。書き出した後に、無関係な変更が既存のパッチ（特に `0008` と `0009`）へ混ざっていないかを確かめ、必要に応じて `TOPICS` に分類規則と理由を追加する。
- 基準版にはまだ存在しないコード（`master` で新設された関数など）に対する変更は `patches/pending/` に置く。`try` の実行時のみ適用され、対象コードが存在しない版では見送られる。基準版を更新した際、通常パッチ列へ吸収されたものは `adopt` 時に自動削除される。

## 3. パッチ一覧

| パッチ | ファイル数 | 行数 | 目的 |
|---|---|---|---|
| `0001-path-macros` | 1 | +13 -0 | 絶対パスとドライブ名を判定するマクロ `IS_ABSPATH` / `IS_WIN_DRIVE` / `IS_WIN_CMDPATH`。Windows 以外では従来の `'/'` 判定と同じ式になる |
| `0002-utf32-literals` | 1 | +4 -0 | `wchar_t` を 32bit（`char32_t`）で扱うためのワイド文字列リテラル接頭辞（`U"..."`） |
| `0003-llp64-pointers` | 3 | +16 -16 | ポインタを `long`（64bit Windows の LLP64 では 32bit）へ格納している箇所を `intptr_t` / `uintptr_t` に修正する |
| `0004-runtime-init` | 1 | +3 -0 | `main()` の先頭で互換層（`wzsh_runtime_init`）を初期化する |
| `0005-crlf-input` | 2 | +25 -0 | CRLF 改行のスクリプト・関数ファイルと、CRLF を出力する外部プログラムの出力を受け入れる |
| `0006-executable-lookup` | 2 | +21 -6 | 実行ビットの代わりに拡張子（`.exe` `.com` `.cmd` `.bat`）でコマンドを探索・ハッシュ登録する |
| `0007-exec-hooks` | 1 | +45 -3 | プロセス置換の名前付きパイプパス生成と、組み込みコマンドだけのループでのシグナル配送フック。処理待ちの `Ctrl-C` を fork した子にも伝える。クリップボードへの反映の失敗を終了状態へ移す処理と、変数 `STTY` の適用に組み込みの `stty` を使う変更、`tee`・`timeout`・コマンド形の `flock` を外部コマンドと同じく fork して動かす変更を含む |
| `0008-absolute-paths` | 9 | +143 -62 | 先頭 `'/'` の絶対パス判定を `IS_ABSPATH` に置き換え、ドライブ文字をルートとして扱う |
| `0009-shell-functions` | 5 | +5 -5 | 付属シェル関数（補完・ユーティリティ）での絶対パス判定に `C:/` 形式を認める |
| `0010-upstream-read-fix` | 2 | +29 -15 | 本家 `workers/52468` の先取り。5.9.3 の `read -s` で入力が画面にエコーされる本家の不具合を修正する。取り込み済みの版には適用せず、`adopt` 時に自動除外される |
| `0011-rlimit-check` | 1 | +8 -0 | Windows で強制できない資源制限を `limit` / `ulimit` の時点でエラーにする |
| `0012-bgnice-default` | 1 | +5 -0 | `BG_NICE` を既定で無効にする |
| `0013-cheap-stat` | 3 | +75 -6 | 結果に影響しないときは実行ビットの判定を省き、`**/` の探索では `readdir` の種別を使う |
| `0014-pipeline-interrupt` | 1 | +6 -2 | パイプラインの先頭が先に終わっていても、`Ctrl-C` でループを止める。5.9.1 では止まり、5.9.3 で止まらなくなった動作を補う |
| `0015-reused-pid-status` | 1 | +4 -0 | 終わった背景ジョブと同じ PID が新しい子に使われたとき、`wait` が前の子の終了状態を返さないようにする。Windows は PID を短い間隔で使い回す |
| `0016-queued-signal-loss` | 1 | +5 -1 | 溜めておいたシグナルを処理する瞬間に別のシグナルが届くと、溜めた分が 1 つ消え、`trap` が動かないことがある問題を直す。本家の `master` にもある |
| `0017-long-glob-cwd` | 1 | +3 -0 | 4096 バイトを超えるパスの glob の後に、作業場所が別のフォルダへ変わる問題を直す。`master` のコードも同じである |
| `pending/9001-master-getmypath` | 1 | +1 -1 | 5.9.3 より後に追加された `getmypath()`（`$ZSH_EXEPATH` 算出）の絶対パス判定を `IS_ABSPATH` にする |

上流の更新時に最も衝突しやすいのは `0008-absolute-paths` だが、機械的な条件式の置き換えであるため、衝突解消はほぼ「同様の `IS_ABSPATH` 判定に揃える」だけで済む。

## 4. クリーン環境からの構築手順

必要なツール：MinGW-w64 GCC、CMake、Ninja、Python 3.10 以降、Git、PowerShell 7。管理者権限は不要である。

```powershell
git clone --config core.autocrlf=false https://github.com/zsh-users/zsh.git upstream/zsh
python scripts/sync_upstream.py apply
pwsh scripts/build.ps1
```

ビルドすると `build/bin/zsh.exe` と `build/share/zsh/functions/` が生成される。両者の相対的な位置関係を保てば、任意の場所へ移動して動作させることができる（普段使いの場所への配置には `pwsh scripts/install.ps1` も利用できる）。

なお、`pwsh scripts/build.ps1 -Clean` は `build/` ディレクトリ全体を削除する（`build/sync/` や動作確認用の `build/compat/` も含めて削除されるため注意）。

## 5. 動作確認の記録

- **確認日**：5.9.3 は 2026-12-30（`5.9.3-windows.5`）、master は 2026-12-22
- **確認環境**：Windows 11 Home (Build 26300)、`x86_64-w64-mingw32-gcc` 15.2.0

| 検査項目 | 5.9.3（基準版） | master `9f2a94f1a`（1162 コミット先） |
|---|---|---|
| パッチの適用 | 17 本すべて適用 | 衝突なし（`0008` のみ 3-way マージ、`0010` は取り込み済みでスキップ）＋ `pending` 1 本 |
| 公式テスト（スイート） | 合格 56 / 失敗 7 / スキップ 2 / 停止 0 | 合格 67 / 失敗 9 / スキップ 3 / 停止 2 |
| 公式テスト（ケース） | 成功 2100 / 失敗 12（すべて既知） | 成功 2779 / 失敗 16（途中停止する 2 スイートの分だけ成功数は実行ごとに変動） |
| 対話テスト（ConPTY 経由） | 71 項目すべて合格 | 19 項目すべて合格（追加前の項目） |
| Linux の zsh との突き合わせ（`tests/compat/`） | 91 本中、合格 87 / 既知の差 4 | 未実施 |
| Windows 固有の検査（`tests/test_windows.py`） | 113 項目すべて合格 | 未実施 |

### master で停止（タイムアウト）したことのあるスイート

1 回の全体実行で停止するのは 2 スイート前後である。

- **W02jobs**：外部の `sh` が自分自身を停止させる検査。MSYS プロセスのシグナルは互換層へ届かないため停止する。
- **X03zlebindkey**（散発）：確認した時点（2026-12-22）では `stty` が外部コマンドだったため、検査冒頭の `stty ... susp undef` が `zpty` の中で効かず、`^Z` が停止シグナル（`SIGTSTP`）として扱われることがあった。`susp` を最初から無効化した一時ビルドでは 75 回中 0 回の停止だった。同じ原因により、同じ仕組みを使う **X02zlevi** と **X05zleincarg** も停止することがあった（X05 は 16 回中 2 回）。現在は内蔵の `stty` でこの設定が効くが、master での再検査はまだ行っていない。
- **X01zleemacs**（散発）：30 回中 2 回ほど、貼り付けの取り消し（undo）検査で停止する。原因は未特定。`^Z` を使わない検査であるため、上記とは別原因の可能性がある。

なお、スキップされるスイートは、特権ユーザー前提の検査および除外モジュール `zsh/db/gdbm`の検査である。

### その他の動作確認

- **oh-my-zsh**（`robbyrussell` テーマ、`git`・`zsh-autosuggestions`・`zsh-syntax-highlighting` 有効）：ディレクトリ移動 40 回で Git ブランチ表示の欠落 0 回
- **pure** プロンプト：ブランチ名・変更有無・コマンド実行時間を正常表示。依存する **zsh-async** の付属テストスイートも合格
- **強制終了耐性**：`fork()` と外部プログラム起動の最中を狙ってプロセスツリーごと 200 回強制終了し、残留（孤児）プロセス 0 件（`tests/repro/kill_during_fork.py`）

### 個別の再現試験（`tests/repro/`）

過去に修正した個別の不具合・境界条件を単体で検証するスクリプト群を `tests/repro/` に置いている。実行方法と期待値は各ファイルの先頭コメントに記載している。

### Linux の zsh との突き合わせ（`tests/compat/`）

常駐、FD 操作、引数渡しなどの台本と、Linux の zsh で記録した出力（`.out`）を置いている。`python tests/test_compat.py --record` は、WSL の zsh で出力を記録し直す。未対応の台本は `tests/compat/known_failures.json` に理由と issue 番号を記す。

### 自動検査（GitHub Actions）

`.github/workflows/test.yml` が、push と pull request のたびに `windows-latest`（Windows Server 2025）と `windows-2022` でビルドと `scripts/test.ps1` を実行する。x64 の Windows 11 のイメージは提供されていない。

- GCC と基本コマンドは `scripts/ci_tools.ps1` が版とハッシュを固定して取得する。CMake・Ninja・Python と action も版を固定している。
- この環境で動かない検査は、`tests/ci_skip.json` に理由を添えて登録すると外れる（書き方は `tests/skips.py`）。

### 既知の失敗管理

Windows の仕様上避けられない公式テストの失敗は、`tests/expected_failures.json` にスイート名・テストケース名・理由を 1 件ずつ記録している。`scripts/test.ps1`（`run_tests.py --check`）は、この一覧に無い新規の失敗またはタイムアウトが発生した場合に終了コード `1` を返す。Windows 上の制約と代替手段は [DESIGN.md](DESIGN.md) の 5 章を参照。

## 6. 取得物の出所

| 取得物 | 出所 | 確認した版・コミット |
|---|---|---|
| zsh | https://github.com/zsh-users/zsh | `zsh-5.9.3`（基準版）/ 追従確認は `master` `9f2a94f1a`（2026-12-21） |
| PCRE2 | https://github.com/PCRE2Project/pcre2 | `pcre2-10.50`（公式リリースの `pcre2-10.50.tar.bz2`） |
| oh-my-zsh | https://github.com/ohmyzsh/ohmyzsh | `0893db3e715c` |
| zsh-autosuggestions | https://github.com/zsh-users/zsh-autosuggestions | `85919cd1ffa7` |
| zsh-syntax-highlighting | https://github.com/zsh-users/zsh-syntax-highlighting | `0c549153c86f` |
| zsh-async | https://github.com/mafredri/zsh-async | `ee1d11b68c38` |
| pure | https://github.com/sindresorhus/pure | `d88d3653f578` |

`zsh` と PCRE2 以外の取得物は動作確認のみに使用した（`build/compat/`）。ビルド成果物には含まれない。

PCRE2 の版と SHA256 は `cmake/pcre2.cmake` で固定している。版を上げるときは、次の順に行う。

1. `PCRE2_VERSION` と `PCRE2_SHA256` を書き換える。ハッシュは GitHub のリリースに表示される値と照合する。
2. 書庫の `NON-AUTOTOOLS-BUILD.md` にあるソースの一覧を `PCRE2_SOURCES` と見比べる。
3. `python scripts/run_tests.py V07` と `python tests/test_compat.py -k pcre` を通す。
