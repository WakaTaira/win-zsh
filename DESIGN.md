# DESIGN.md — 本家 zsh Windows ネイティブ移植アーキテクチャ設計書

## 1. 目的と設計原則

本プロジェクト（`win-zsh`）は、上流の本家 `zsh`（5.9.3 および最新 `master`）を、`cygwin1.dll` / `msys-2.0.dll` / WSL といった POSIX ランタイム DLL を一切介さず、**Windows NT ネイティブ API（`ntdll.dll`）と Win32 API だけ**で動作させる移植実装である。Windows Terminal などの ConPTY 端末上で動作する。

最優先の設計原則は次の 2 点にある。

1. **シェル意味論の再現**：サブシェル `(...)`、コマンド置換 `$(...)`、プロセス置換 `<(...)` `>(...)`、シェル関数を含む多段パイプライン、`&` / `fg` / `bg` / `jobs` / `Ctrl-C` / `Ctrl-Z` によるジョブ制御、`trap`、ZLE 行編集、`RPROMPT`、`compinit`、`oh-my-zsh` を本家 C コードのまま動作させる。Windows の仕組み上できないことは 5 章に列挙する。
2. **最小パッチと機械的な上流追従**：本家 `Src/` への `#ifdef _WIN32` 混入を最小限に抑える。コンパイラの `-Iwin32/include`（シャドウ POSIX ヘッダ群）および `-include winzsh_compat.h` によって POSIX 呼び出しを `win32/` 互換層（shim）へ透過的に差し替え、上流変更箇所は `patches/*.patch` として厳密に分離し、自動再適用できるようにする。

---

## 2. 方式選定と実機 PoC による実証結果

プロセス周りの設計を机上の推測で進めることを避け、`poc/` 配下の 3 つの実証プログラム（`poc_fork.c`、`poc_fork2.c`、`poc_conpty.c`）を実機（Windows 11 26H2 Build 26300 / `x86_64-w64-mingw32-gcc 15.2.0`）で実行し、以下の事実を確認した。

### 2.1 `fork()` 候補方式の比較

| 方式 | サブシェル・パイプ内関数の完全性 | 本家コード改変量 | 課題と評価 |
|---|---|---|---|
| A. 状態シリアライズ＋再 exec（busybox-w32 方式） | 低〜中（C スタック・ローカル状態・ヒープ上の AST `Eprog` を完全復元困難） | 極大（`exec.c` / `jobs.c` 全面書き換え） | 上流追従性と `list_pipe` / ジョブ制御再現性が破綻するため不採用 |
| B. スレッド＋状態分離 | 低（グローバル変数が数百個存在する本家 zsh では TLS 化が大規模改変になる） | 極大 | 上流追従不能のため不採用 |
| **C. `RtlCloneUserProcess` + Win32 Spawn Broker + Console Re-attach（本採用）** | **完全（ハードウェア CoW によりスタック・zsh ヒープ・AST・変数・FD をそのまま複製）** | **極小（`Src/exec.c` の `zfork()` 制御フロー無改変）** | 下記 2 つの NT / Win32 境界制約を PoC で特定し、解決済み |

### 2.2 実機 PoC で判明した NT カーネル挙動と解決策

1. **CoW メモリ複製・パイプ継承・多段 `fork()`（`poc/poc_fork.c`）**
   - `ntdll.dll!RtlCloneUserProcess(RTL_CLONE_PROCESS_FLAGS_INHERIT_HANDLES, ...)` は Windows 11 Build 26300 上で正常動作し、親に `STATUS_SUCCESS (0x0)`、子に `STATUS_PROCESS_CLONED (0x129)` を返す。
   - スタック・`malloc` ヒープ・グローバル変数の Copy-on-Write 分離、パイプハンドルの継承、子から孫への多段 `fork()`、`GetCurrentProcessId()` による新 PID 取得、`FindFirstFileW` 等の NT ファイル I/O がすべて無修正で動作することを確認した（一方、`GetSystemWindowsDirectoryW`・user32・Winsock は子では使えない。また、`kernelbase.dll!CreatePipe` は初回呼び出し時に `\Device\NamedPipe\` ハンドルを非継承でキャッシュするため、本番の `pipe()` 実装ではクローン子プロセス内での `ERROR_INVALID_HANDLE` を防ぐよう `CreateNamedPipeW` + `CreateFileW` を用いている）。

2. **制約①：クローン子プロセス内での `CreateProcessW` クラッシュと「Out-of-Process Win32 Spawn Broker」による解決（`poc/poc_fork.c`、`poc/poc_fork2.c`）**
   - **現象**：`RtlCloneUserProcess` で生成された子プロセスは Win32 サブシステム（`csrss.exe`）へ未登録であり、`CsrPortHeap` 共有セクションがマップされないため、子の中で直接 `CreateProcessW` を呼ぶと `0xC0000005 (STATUS_ACCESS_VIOLATION)` で異常終了する。
   - **解決策（Win32 Spawn Broker）**：
     - ルート `zsh.exe`（正規の Win32 プロセス）起動時に、軽量なヘルパープロセス `zsh.exe --winzsh-broker <pipe> <sentinel_handle>` を 1 つ起動する。
     - **別プロセス**にすることで、`zsh.exe` 本体は**シングルスレッド**に保たれ、`RtlCloneUserProcess` 実行時に別スレッドがヒープ `CRITICAL_SECTION` や `LdrpLoaderLock` を保持してデッドロックする問題を原理的に排除できる。
     - クローンされた任意階層の子・孫プロセスが `execve()` を呼ぶと、名前付きパイプ経由で Broker に起動要求を送る（パイプ通信は純粋な NT ファイル I/O のため `csrss.exe` 不要）。
     - Broker は `OpenProcess(PROCESS_DUP_HANDLE)` + `DuplicateHandle` で要求元の `stdin` / `stdout` / `stderr`（および非 `FD_CLOEXEC` ハンドル群）を取り出し、`EXTENDED_STARTUPINFO_PRESENT` + `PROC_THREAD_ATTRIBUTE_HANDLE_LIST` 付きで `CreateProcessW` を実行し、生成した `hProcess` を要求元へ `DuplicateHandle` で返却する。
     - **ハンドルリーク防止**：`PROC_THREAD_ATTRIBUTE_HANDLE_LIST` により明示リストのハンドルのみを外部コマンドへ渡すため、多段パイプライン（`builtin | python | (subshell | findstr)`）で不要なパイプ書き込み端が外部プロセスへ漏れて EOF にならない問題を防ぐ（`poc_fork2.c` Test B で実証済み）。
     - **孤児 Broker 防止（Session Sentinel Pipe）**：ルート `zsh.exe` が継承可能な書き込み端 `g_sentinel_write` を保持し、読み取り端のみを Broker に渡す。セッション内のすべての `zsh` プロセス（バックグラウンドのサブシェルやネスト起動された `zsh` を含む）が終了した瞬間に NT カーネルが最後の書き込み端を閉じ、Broker はパイプ切断を検知して即座に自動終了する。

3. **制約②：ConPTY / `\Device\ConDrv` ハンドルのクローン子プロセスでの無効化と `FreeConsole() + AttachConsole()` による解決（`poc/poc_conpty.c`）**
   - **現象**：`CreatePseudoConsole`（ConPTY）配下で `CONIN$` / `CONOUT$` ハンドルをそのまま `RtlCloneUserProcess` 子プロセスから `WriteFile` すると、`ConDrv.sys` のプロセス単位コンソール接続検証により失敗する。
   - **解決策**：Windows 10/11 の `ConDrv` アーキテクチャでは `AttachConsole(pid)` が `csrss.exe` ではなく `\Device\ConDrv` への NT デバイス接続で完結する。クローン直後の子プロセスで `FreeConsole()` の後に `AttachConsole(parent_real_pid)`（失敗時は `console_owner_pid`）を実行し、コンソール属性の FD（`WZSH_FD_CONSOLE_IN` / `WZSH_FD_CONSOLE_OUT`）のみ `CONIN$` / `CONOUT$` を再オープンして `_dup2` で差し替えることで、`WriteFile` / `GetConsoleMode` / `GetConsoleScreenBufferInfo` がすべて正常動作する。

4. **プロセス置換 `<(...)` / `>(...)` 用 Named Pipe FIFO（`poc/poc_fork.c`、`poc/poc_fork2.c`）**
   - Windows の名前付きパイプはスラッシュ区切りパス `//./pipe/winzsh-proc-<pid>-<seq>-<tick>` としても通常の Win32 ファイル API（`CreateFileW`、C `fopen`、Python `open()` 等）から直接オープン可能であることを `poc_fork2.c` Test C で実証した。
   - スラッシュ表記により zsh 構文上のバックスラッシュエスケープ干渉が起きず、`mkfifo()` のタイミングで親が `CreateNamedPipeW` を作成 → `fork()` で子がサーバハンドルを継承 → 親が自プロセス側サーバハンドルをクローズ、という手順で競合状態（race condition）なしにストリーミング EOF まで動作する。

---

## 3. サブシステム詳細設計

### 3.1 fork と exec（`shim_proc.c`、`shim_broker.c`）

- **`fork()`**：`RtlCloneUserProcess` による CoW クローンである。親子とも本体は 1 スレッドで動作する。
- **`execve()`**：Windows にはプロセス置換型の `exec` が無いため、クローンされた zsh が**ラッパとして残り**、Broker に起動させた外部プロセスの終了を待って同じ終了コードで終了する。zsh から見える PID はラッパのものである。
- **強制終了への備え**：`fork()` した子は、親がプロセス表へ登録し終えるのを自分で待ち、登録前に親が消滅していれば即終了する。外部プロセスは `CREATE_SUSPENDED` で停止状態のまま起動し、ラッパが共有メモリを更新して合図を送ってから Broker が再開させる。合図の前にどちらかが消滅すれば、Job Object の `JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE` により外部プロセスも道連れで終了する。再開後はこのフラグを外す。Broker が終了して Job が閉じたときに、disown したジョブまで道連れにしないためである。代わりに Broker がラッパの終了を見張り（`shim_follow.c`）、中身より先にラッパが終わった場合は強制終了とみなして中身の Job を終了させる。中身が zsh なら、その zsh だけを終わらせる。端末が閉じられたことによる終了（`STATUS_CONTROL_C_EXIT`）では何もしない。
- **Broker の準備待ち**：起動時には Broker の準備完了を待たず、最初に使うプロセスが接続時に待つ。準備中の `Ctrl-C` で Broker だけが終了しないよう、「`Ctrl-C` を無視する」設定を継承させ、自分のハンドラを登録してから解除させる。作業フォルダは `System32` とし、zsh の終了直後に元の作業フォルダを消せるようにする。そのため、起動するプログラムの相対パスは、要求元で絶対パスに直して渡す。
- **ネストした zsh の起動**：外部プログラムとして `zsh.exe` 自身が起動された場合は、exec ラッパのスロット（PID・親 PID・プロセスグループ・無視シグナル状態）とセンチネルハンドルを引き継ぐ。`$$` と親の `$!` や `kill` の対象が食い違わないようにするためである。
- **FD 番号の引き継ぎ**：FD 0〜2 は `STARTUPINFO` の標準ハンドル、FD 3 以降（最大 64 個）は `STARTUPINFO.lpReserved2`（C ランタイムの FD 表）で渡す。MSVCRT / UCRT 製のプログラム、Python、ネストした zsh が同じ FD 番号のまま読み書きできる。
- **`FD_CLOEXEC`**：NT ハンドル自体は常に継承可能にしておき（`fork()` ではそのまま渡す）、`execve()` で Broker に渡すハンドル一覧から除外することで実現する。
- **カレントディレクトリ**：PEB（`ProcessParameters`）内の CWD ハンドルは既定で非継承のため、`fork()` の直前に継承可能フラグを付与する。
- **スタック**：起動時に、主スレッドの 8MB 全域をコミットする（`shim_stack.c`）。クローン子プロセスでは、ガードページによる自動拡張に頼れないためである。リンカで指定すると、OS が DLL の並列読み込みに使うスレッドにも 8MB ずつコミットされ、子にも複製される。外部プログラムを待つラッパは、使わないスタックを返却する。コミット量は zsh 1 個が約 9.8MB、ラッパが約 2.0MB、Broker が約 1.5MB である。
- **閉じた FD の確認**：MSVCRT の `_get_osfhandle` に閉じた FD を渡すと `OutputDebugString` が呼ばれ、クローン子プロセスでは固まることがある。`shim_crtfd.c` の `wzsh_osfhandle` へ置き換えて避ける。
- **環境変数**：CRT の環境変数表ではなく、UTF-8・大小文字区別対応の自前の表で管理する（`shim_env.c`）。クローン子プロセス内で CRT の環境ロックや ANSI コードページ変換に触れないためである。

### 3.2 プロセス表・ジョブ制御・シグナル（`shim_init.c`、`shim_signal.c`）

同一セッションの全 zsh プロセスが、名前付き共有メモリ `Local\winzsh-shm-<rootpid>` 上のプロセス表（最大 16384 スロット）を共有する。領域は予約だけしておき、256 スロットずつコミットする。**使用範囲（`procs_used`）より後ろは確保されておらず、走査してはならない。** 同じ PID を使っていたセッションのジョブが残っている場合、名前は `winzsh-shm-<rootpid>-<n>` になる。スロットは生成時刻を持ち、PID の再利用を見分ける。

- **プロセスグループ**：PGID と端末のフォアグラウンドグループ（`fg_pgid`）はこの表の上で管理する。バックグラウンドジョブや `SIGINT` 無視状態の外部コマンドは `CREATE_NEW_PROCESS_GROUP` で分離して起動し、コンソールの `Ctrl-C` から保護する。
- **Job Object**：外部プロセスの起動 1 回につき 1 つの Job Object を作成する。一時停止・再開・強制終了は、その Job に属する子孫プロセスまで含めて適用する（`NtSuspendProcess` / `NtResumeProcess` / `TerminateJobObject`）。
- **シグナル配送**：共有メモリ上の `pending_sigs` にビットを立て、対象プロセスのシグナル待機イベントを起床させて通知する。受け手はブロッキング待機からの復帰時、またはコマンド実行ループの安全点（`wzsh_poll_signals_hook`）で本家のハンドラを呼び出す。実行中の C スタックには非同期割り込みをかけない。相手がパイプへの書き込みで待っている場合は、送り手がその書き込みを中断する（3.3）。シグナルの既定動作で終わるときは、stdio に残った出力を書かずに捨てる。
- **端末をまたぐシグナル（`shim_relay.c`）**：プロセス表はセッションごとに分かれ、相手の版によって配置も異なるため、他のセッションの表には直接触れない。シグナル用イベントの有無で相手が zsh かを見分け、各 Broker が待ち受ける `\\.\pipe\winzsh-kill-<Broker の PID>` へ固定長の伝文を送り、担当の Broker に配送させる。伝文の配置は版をまたいで変えてはならない。担当が見つからない zsh（中継に未対応の版など）へは存在確認と `KILL` だけを行い、それ以外は `ENOSYS` で失敗させる。待ち受けパイプは利用者の既定の権限と自分の整合性レベルを持ち、権限の低い送信元は `EPERM` になる。
- **資源制限（`shim_limit.c`）**：上限はプロセスごとに持ち、fork ではメモリの複製で、ネストした zsh へはスロットで引き継ぐ。CPU 時間は、zsh 自身は実行ループの安全点で、外部プログラムは exec ラッパ（ユーザー + カーネル時間）と Job Object（孫まで、ユーザー時間のみ）で監視する。`-v` と `-d` は Job Object でコミット量を制限する。fork した子は自分の Job を作り直し、上限のある外部プログラムは Job から抜け出せない。
- **`nice`**：1〜9 は `BELOW_NORMAL`、10 以上は `IDLE` の優先度クラスに対応する。優先度を下げたプロセスが共有ロックを持ったまま後回しにされないよう、保持中だけスレッドの優先度を上げる。
- **シグナル用イベント**：`NtCreateEvent` / `NtOpenEvent` に `\Sessions\<n>\BaseNamedObjects\winzsh-sig-<pid>`（セッション 0 の場合は `\BaseNamedObjects\...`）の絶対パスを渡して開く。`kernelbase.dll` が名前空間のディレクトリハンドルを非継承でキャッシュしているため、クローン子プロセス内で Win32 の `CreateEventW` / `OpenEventW` を呼ぶと失敗するためである。
- **`SIGCHLD` と回収済み PID**：`SIGCHLD` は子の状態が変化した瞬間に 1 回だけ保留にする。回収し終えた子は直近 32 件のプロセスハンドルを手元に保持して OS による PID の即時再利用を防ぎ、カーネル上のプロセス消滅が完了する前でも `kill(pid, 0)` に `ESRCH` を返す。zsh は子を回収するたびに `killpg(pid, 0)` で確かめるため、直前に回収した子については、他の端末の zsh へ問い合わせずに答える。
- **終了時に停止中のジョブ**：停止した子を残して zsh が終わるときは、POSIX のカーネルが孤立したプロセスグループにするのと同じく `SIGHUP` と `SIGCONT` を送る。送らないと、再開させる者のいないプロセスがコンソールを使い続け、端末が閉じない。
- **制御ハンドラと fork**：コンソールの制御ハンドラが動いている間、OS は内部のロックを握っている。その間に fork した子では `FreeConsole()` が戻らないため、`Ctrl-C` の配送が終わるのを待ってから fork する。待ち終えてから写し取るまでの間にハンドラが動いた場合は、その子を捨ててやり直す（子は登録を待っており、まだ何も実行していない）。端末が閉じられようとしている間（ハンドラは終了まで戻らない）に fork した子は、コンソールを使わずに動く。
- **`Ctrl-C` と `Ctrl-Z`**：`Ctrl-C` は `SetConsoleCtrlHandler` で捕捉し、Unix 端末の既定動作（`NOFLSH` なし）と同様に未読のコンソール入力を破棄してからフォアグラウンドグループへ配送する（破棄しないと中断前の先行入力が次のプロンプトに漏れる）。`Ctrl-Z` に相当するコンソールイベントは Windows に無いため、フォアグラウンドジョブ待機中かつコンソールが加工入力モード（`ENABLE_PROCESSED_INPUT`、非 raw モード）のときだけ `CONIN$` を覗いて `SIGTSTP` を送出する。

### 3.3 待機の方式（`shim_fd.c`、`shim_proc.c`、`shim_signal.c`）

ブロックするシステムコール（`sigsuspend`、`waitpid`、`read`、`poll`、`select`、`nanosleep`）は、対象ハンドルとシグナル用イベントを同時に監視する。名前付きパイプの同期ハンドルなど `WaitForMultipleObjects` で直接入力待機できない対象は、高分解能タイマ（`CREATE_WAITABLE_TIMER_HIGH_RESOLUTION`）とシグナルイベントを併用し、ポーリング間隔を 0.2ms から最大 5ms まで段階的に延ばしながら待機する。負荷は 1 コアの約 0.5% である。`FSCTL_PIPE_ASSIGN_EVENT` は未対応で、0 バイトの読み取りを発行して待つ方式は、同じ端を共有する別プロセスの確認を止めるため使えない。

**パイプへの書き込み（`shim_pipe.c`）** は同期の書き込みで行い、待っている間は `IO_STATUS_BLOCK` の番地とスレッド ID を自分のスロットへ公開する。シグナルを送る側は、保留ビットを立てたあと `NtCancelSynchronousIoFile` でその書き込みを取り消す。1 回に書く量をパイプの容量以下に分けるため、取り消した書き込みは 1 バイトも渡っていない。途中まで書けていれば部分書き込み、1 バイトも書けていなければ `EINTR` を返す。読み手が読んでいる最中の取り消しはデータが重複しうるため、20 ミリ秒以上進んでいない書き込みだけを取り消す。CRT の stdio は中断を扱えないため、パイプへ向いたストリームの掃き出しは `shim_stdio.c` が行う。中断された `print` は glibc と同じくエラーになり、残りのバッファを捨てる。

### 3.4 コンソール（`shim_fd.c`、`shim_term.c`、`shim_termcap.c`）

- **他のプログラムが残した設定**：コンソールの設定は全プロセスで共有される。ZLE が入力を始めるたびと、ウィジェットから起動したプログラムが終わるたびに、win32-input-mode（`ESC [ ? 9001 l`）を解除する。TUI がこれを残して終わると、キー入力が「`ESC [` 仮想キー `;` … `_`」の列で届くためである。解除の列は conhost が受け取り、外側の端末へは届かない。
- **行単位の入力モードの復旧**：MSYS 製プログラムは起動時の設定を終了時に書き戻すため、背景で終わると `Ctrl-C` が効かなくなる。前面のジョブを始める瞬間（`tcsetpgrp()` で前面が替わるとき）と、対話シェル自身が前面にいる間に背景のジョブが終わったときに限って戻す。外部プログラムを起動するたびに戻すと、同じパイプラインで先に動いている fzf などの設定を壊す。`read -k` が残した 1 文字ずつの入力は、次に外部プログラムを起動するときに一度だけ行単位へ戻す。サブシェルや入れ子の zsh が残したものも対象とし、端末の入力を待っている zsh がいる間（プロセス表の `terminal_reads`）は触らない。`stty -icanon` のように利用者が選んだ設定は保つ（`WZSH_EXPLICIT_RAW` で区別する）。この設定でも、`isig` が残っていれば `Ctrl-C` は効く。
- **背景からの設定の変更**：前面でないグループからの `tcsetattr()` は `EIO` で拒む。Unix の `SIGTTOU` による停止に相当する。`SIGTTOU` を無視しているプロセスは変更できる。
- **クローン時の再接続**：クローン直後に `FreeConsole()` → `AttachConsole()` を行う。`FreeConsole()` は OS が起動時に内部記憶した標準ハンドル値を**無条件に閉じる**仕様がある。そのため、起動時に元のコンソールハンドルを複製へ差し替えて保護しておき、クローン時はコンソール系 FD を切り離し前にいったん閉じ、再アタッチ後に `CONIN$` / `CONOUT$` を開き直す。これを怠ると、標準入力を閉じた状態での `$(...)` 等でパイプに再利用されたハンドル番号が勝手に閉じられ、出力欠落が起きる。
- **キー入力**：ZLE 編集中（非カノニカルモード）は `ENABLE_VIRTUAL_TERMINAL_INPUT` と `ReadConsoleInputW` を用いて UTF-16（サロゲートペア対応）を UTF-8 へ変換する。`ECHO` が有効なら、Linux と同じく互換層がエコーする。絵文字入力や Alt+テンキー入力は、押下ではなく Alt キー（`VK_MENU`）の**キー離上イベント**に文字が載る仕様に対応する。
- **行単位の入力（`shim_lineedit.c`）**：カノニカルモードの行編集は、`ReadConsoleW` に任せず自前で行う。`ReadConsoleW` は、待つ間にシグナルも時間切れも処理できないためである。文字の表示幅は、画面へ出したときのカーソル移動量から求める。打ちかけの行は、fork・exec・終了の前に端末の入力へ返し、次に読むプロセスへ引き継ぐ。`Ctrl-C` による入力の破棄は、共有メモリの通し番号 `input_discards` で各プロセスへ伝える。
- **端末設定**：コンソールの `termios` は共有メモリ（`console_tio`）に置く。サブシェルの `stty` が元のシェルに効き、同じセッションの入れ子の zsh は終了時に設定を戻さない。
- **`TMOUT`**：プログラムの終了やパイプの出力を 0.5 秒以上待っている間は、端末を操作しているものとみなす。ZLE ウィジェットから起動したプログラムを使っている間にログアウトしないようにするためである。
- **端末が閉じられたとき**：Broker はコンソールから離れて動き続け、全 zsh が終わった時点で終了する。以後に起動する外部プログラムは `CREATE_NO_WINDOW` とし、端末を指していた標準入力は直ちに EOF、標準出力は書き込みエラーになる。
- **リサイズ**：`WINDOW_BUFFER_SIZE_EVENT` を検知して `SIGWINCH` を発生させ、`ioctl(TIOCGWINSZ)` で `GetConsoleScreenBufferInfo` の表示領域サイズを返す。
- **端末能力**：外部ライブラリに依存しない `xterm-256color` 相当の Termcap / Terminfo データベースとパラメータ展開器を内蔵する（`shim_termcap.c`）。既知の端末系統以外の `TERM` 名には「不明」を返し、`TERM` が未設定のときのみ既定値 `xterm-256color` を設定する（空文字列や `dumb` が明示されている場合はそのまま尊重する）。

**起動時の割り当てと `--headless`（`shim_console.c`）**

- **自動割り当ての停止**：通常のコンソールプログラムは、親にコンソールが無いと `main()` より前に OS がウィンドウを作る。後から隠す方式では一瞬表示され、既定の端末が Windows Terminal の場合は隠せない。そこでマニフェスト（`win32/res/zsh.manifest`）の `consoleAllocationPolicy=detached` で自動割り当てを止め、`AllocConsoleWithOptions` で自ら割り当てる。`--headless` ではウィンドウ無し、それ以外では起動元の指定（`CREATE_NO_WINDOW` 等）に従う。親のコンソールを継承できる場合は、どちらも何もしない。
- **ハンドルの継承**：割り当て後に OS が標準ハンドル欄へ置くハンドルは、継承可能にする。fork 先に同じハンドルが無いと、`FreeConsole()` が同じ値の無関係なハンドルを閉じるおそれがある。
- **`stdout` の結び直し**：MSVCRT は起動時に標準ハンドルが無いと `stdout` 等を無効な番号に固定し、後から FD 1 を用意しても `print` の出力を捨てる。FD の初期化後に本来の番号へ戻す（`bind_stdio_streams`）。コンソールも無い場合、FD 0〜2 は `NUL` で埋める。
- **子孫の寿命**：`--headless` では自身を `KILL_ON_JOB_CLOSE` の Job に入れ、ハンドルを非継承で自身だけが持つ。強制終了では Job が閉じて子孫も終了する。通常の終了では直前に設定を外し、バックグラウンドジョブを残す。

`conhost.exe --headless zsh.exe` でもウィンドウは出ないが、終了コードが常に 0 になり、`conhost.exe` を強制終了しても zsh が残る。

### 3.5 擬似端末（`shim_pty.c`）

`zsh/zpty` 用の擬似端末は **ConPTY ではなく自作実装**である。ConPTY は画面バッファの再描画結果をエスケープシーケンス込みで出力するため、書き込んだバイト列をそのまま読み返す `zpty` の用途（`zsh-async` や補完テスト等）に適さず、クローンした zsh をそのまま内部で走らせることもできないためである。2 本の名前付きパイプと共有メモリ上の `termios` に行規律（エコー、UTF-8 対応の行編集、`^C` / `^\` / `^Z` シグナル生成、`^D`、`ICRNL` / `ONLCR` 等）を組み合わせて実現している。zsh 同士では端末（`/dev/pts/N`）として振る舞うが、外部プログラムからはパイプに見える。

同時確保枠は 16 個とし、マスター FD を閉じる前に `kill` されたプロセスの枠は次回確保時に自動回収する（`zsh-autosuggestions` が候補計算中の子プロセスを打鍵のたびに `kill` するため）。

### 3.6 プロセス置換と FIFO（`shim_fifo.c`）

`<(...)` および `>(...)` は名前付きパイプ `//./pipe/winzsh-proc-...` に置き換わる。外部プログラムのコマンドライン引数へ渡すときだけ `\\.\pipe\...` に書き換える（Git for Windows 付属の MSYS 製コマンドがバックスラッシュ表記でしか名前付きパイプを開けないため）。

- Windows の名前付きパイプは 1 インスタンスにつき 1 回しか接続できないが、外部コマンドの多くは本来の読み書きの前に `stat` 等の属性確認でパイプを複数回開閉する。そこで 8 インスタンスを同時に待ち受けさせ、**実際に読み書きを開始した接続**（または同一セッションの zsh からの接続、もしくは一定時間維持された接続）だけを本命として採用する。相手が読み取り待ちに入ったことは、`NtQueryInformationFile`（`FilePipeLocalInformation`）の書き込みクォータ残量の減少で検知する。
- MSYS / Cygwin の `stat()` は実行形式判定のために先頭 3 バイトを覗き読みしようとするため、要求サイズ 3 バイトの読み取りは即座に `DisconnectNamedPipe` で切断して失敗させ、本命へのデータが奪われるのを防ぐ。
- コマンドが引数のパイプを一度も開かずに終了した場合（`true <(cmd)` や `true >(cat)` など）は、待ち受けインスタンスへ空接続を行って子プロセスを終了させる。解放の契機は `unlink()`・作成者プロセスの終了・「パイプ作成後に生まれた生存中の子がすべて FIFO 接続待ちになった時点」の 3 つである。

### 3.7 文字・時刻・ロック・標準入出力・ソート

- **`wchar_t` とロケール**（`shim_wide.c`、`shim_dir_user.c`）：Windows の `wchar_t` は 16bit で補助面文字（絵文字等）を 1 要素に収められないため、zsh 本体では `wchar_t` を 32bit（`char32_t`）に差し替え、`unicase_table.h` による静的 Unicode 大小変換表と自前の UTF-8 マルチバイト変換を用いる。MSVCRT の `setlocale` はクローン後に `0xC0000005` を起こす NLS セクションをマップするため使用せず、`C.UTF-8` を既定とするフォーク安全な自前ロケール管理（`C` / `POSIX` への切り替えにも対応）を行う。
- **時刻**（`shim_time.c`）：MSVCRT の `_tzset` もクローン子プロセス内でアクセス違反を起こすため、起動時に一度だけシステムのタイムゾーン情報を読み取り、`localtime` / `mktime` / `strftime`（および `TZ` 環境変数の IANA 名・POSIX TZ 形式解釈）をすべて自前で計算する。高分解能時計は、Hyper-V / VBS 環境のクローン子プロセスでクラッシュすることがある `QueryPerformanceCounter` を避け、`NtQueryPerformanceCounter` システムコールで補間する。
- **助言ロック**（`shim_lock.c`）：Win32 の `LockFileEx` は「ハンドル単位の強制ロック」であるため、ロック専用に非継承ハンドルを `ReOpenFile` で開き直し、通常の読み書きが到達しないファイル末尾の遥か先（`OffsetHigh = 0x7fffffff`）の 1 バイトだけをロックする。これにより通常の読み書きを妨げず、POSIX `fcntl` の「同一プロセス内の再ロック許容」「いずれか 1 つの FD を閉じたらロック解放」「fork した子への非継承」を再現する。
- **`flock`**（`shim_lock.c`）：開いたファイルを単位として所有を判定する。FD の同一性は `NtCompareObjects` で調べる。`LockFileEx` の上に作るため `zsystem flock` とも排他になる。exec した外部プログラムが動く間は、ラッパがロックを保つ。
- **stdio と qsort**（`shim_stdio.c`、`shim_sort.c`）：`FILE*` 出力関数の失敗時に `_doserrno` を検査し、パイプ切断時は `SIGPIPE` 送出と `EPIPE` 設定、`/dev/full` 書き込み時は `ENOSPC` 設定を行う。また、補完候補などの同順位順序を保つため、`qsort` を安定なマージソートで置き換えている。

### 3.8 パス・PATH・実行ファイル（`shim_fs.c`、`shim_env.c`、`shim_proc.c`）

- zsh 内部での標準パス表記は `C:/...` とし、`/c/...`、`C:\...`、`//server/share`、`/tmp`、`/dev/...` も透過的に受け付ける。対応一覧は 6 章を参照。
- `/dev/zero`・`/dev/full`・`/dev/random`・`/dev/urandom` は、`NUL` を開いた FD にデバイス種別を記録し、zsh 内部の読み書き内容を互換層が合成する（`shim_device.c`）。外部プログラムの標準入力（FD 0）にリダイレクトされた場合は、exec ラッパがパイプ経由でデータを供給する。
- シバン（`#!`）に記された Unix パスにインタープリタが存在しない場合は、`PATH` 上の同名コマンドを探索する。`bash` の探索時は `C:/...` を解釈できない WSL ランチャー（`System32\bash.exe` / `WindowsApps\bash.exe`）を除外し、`PATH` になければ `git` の位置（Scoop の `.shim` 解決を含む）から Git for Windows 付属の `bash.exe` を探し出す。`#!/usr/bin/env -S ...` の引数分割と、シバンのない `.ps1` の PowerShell（`pwsh` 優先、無ければ `powershell`）起動にも対応する。
- MSYS / Cygwin 製プログラムがシグナルで終了すると、終了コードは `シグナル番号 * 256` になる。下位 8bit だけを見ると `0`（成功）に化けるため、上位バイトからシグナル番号を復元して `128 + シグナル番号` として扱う。その副作用として、ネイティブプログラムが `256`〜`7936`（`1 * 256`〜`31 * 256`）の 256 の倍数で通常終了した場合もシグナル終了扱いとなる。これ以外で下位 8bit が 0 になる失敗（`65536` や `0x80070000` など）は `1` とし、成功に化けないようにする。
- 外部プログラムの引数は、空白・引用符に加えて `'` `*` `?` `[` `{` `}` `(` `)` のいずれかを含むか、`~` `@` で始まるときも二重引用符で囲む。MSYS / Cygwin 製プログラムは、親が MSYS 製でないとき引用符の外にあるこれらの文字を自分で展開するためである。独自にコマンドラインを読む `cmd.exe`・`wsl.exe`・WSL の `bash.exe` には、空白と引用符だけを基準に囲む。`/?` は、Windows 付属コマンドの多くが引用符付きではヘルプの指定と認めないため囲まない。
- 相手が MSYS / Cygwin 製かどうかは、PE のインポート表に `msys-2.0.dll` か `cygwin1.dll` があるかで判定する（`shim_msys.c`）。scoop の shim と Git for Windows の `bin\bash.exe`・`bin\sh.exe` は実体で判定する。MSYS 製は引用符の中の `\\` を 1 つと読むため、バックスラッシュを 2 倍にして渡す。
- 引数全体が `/dev/fd/N`・`/dev/stdin`・`/dev/stdout`・`/dev/stderr` の場合は、相手が開ける名前へ置き換える（`shim_fd_arg.c`）。ファイルは実ファイル名、コンソールは `CONIN$` / `CONOUT$`（MSYS 製には `/dev/conin` / `/dev/conout`。このため、MSYS 製の `env` などを挟んでネイティブ製へ渡した場合は開けない）、パイプは名前付きパイプ、ヒアドキュメントのように名前の消えたファイルは一時ファイルへの写しになる。Python・bash・node などはパイプから台本を読めないため、台本の位置にある引数だけは末尾まで一時ファイルに写してから渡す。
- `C:\dir\tool.exe` と `\\server\share\tool.exe` は、`/` を含まなくてもパスとして扱う（`IS_WIN_CMDPATH`）。それ以外のバックスラッシュを含む名前は、通常のコマンド名である。
- `stat` / `lstat` は、Windows 11 24H2 以降では `GetFileInformationByName` でファイルを開かずに済ませる（`shim_stat.c`）。結果は保存せず毎回 OS へ尋ねるため、直前の変更も反映される。リンクなどの再解析ポイント、ディスク以外、古い Windows では開いて調べる。環境変数 `WINZSH_NO_STAT_BY_NAME` を設定して起動すると、常に開いて調べる（検査用）。
- 実行ビットの判定はファイルを開いて先頭を読むため、結果に影響しない場面（`[[ -f ]]` や `*(.)` など）では省く。`**/` の探索では、フォルダかどうかを `readdir` が返す種別で判断し、リンクだけを `stat` で調べる。
- `/etc/zshenv`・`zprofile`・`zshrc`・`zlogin`・`zlogout` は、ドライブ直下ではなく設置先の `etc/`（`zsh.exe` の一つ上のフォルダの `etc`）から読む。Windows の既定の権限ではドライブ直下に一般ユーザーがフォルダを作れるため、他人の置いたファイルを読み込まないようにする意味もある。
- ストアアプリの別名（`winget` など、中身の無い再解析ポイント）は、リンクを解決せずそのまま起動する。管理者権限を要求するプログラムは `permission denied`（終了コード `126`）になる。
- 環境変数 `PATH` は、zsh 内部では `:` 区切り（スラッシュ表記）、外部プログラム起動時の環境ブロックでは `;` 区切りの Windows パス形式へ相互変換する。`command -p` 用の既定パスは `/c/Windows/System32:/c/Windows` に加え、起動時の `PATH` 上で最初に `cat.exe` が見つかったディレクトリを含める。
- ファイルの実行可否は拡張子（`.exe`、`.com`、`.cmd`、`.bat`、`.ps1`）および先頭 2 バイト（`MZ` または `#!`）で判定する。`npm` のように拡張子なしの Unix 用シェルスクリプトと同名の `.cmd` 等が並置されている場合は、拡張子付き実行ファイルを優先する。`.cmd` / `.bat` への引数は `cmd.exe` のメタ文字解釈や `%` 展開を防ぐエスケープを施して渡す。
- NTFS シンボリックリンクとジャンクションは `readlink()` および POSIX セマンティクス準拠の `realpath()`（`..` の事前リンク解決対応）で解決する。オープン中・ロック中のファイルの削除と上書きリネームには Windows 10 以降の POSIX 削除・リネームセマンティクス（`FileDispositionInfoEx` / `FileRenameInfoEx`）を使用し、ロック中履歴ファイルの更新に対応する。
- `compinit` などの付属関数は、`zsh.exe` からの相対パス（`share/zsh/functions` または `../share/zsh/functions`、開発時は `../upstream/zsh/Functions`）へ仮想マッピングして読み込む。
- ドライブ直下の親ディレクトリは `/` とする（`${dir:h}` で `C:/` → `/`）。「`/` に到達するまで親をたどる」シェルスクリプトの定番ループが停止するようにするためである。

### 3.9 ソケット（`shim_socket.c`、`shim_socket_client.c`、`shim_socket_broker.c`）

- クローンした子では Winsock が動かない（`socket()` は 10106、継承したソケットへの操作は 10038）。作成・`bind`・`listen`・`connect`・`accept`・名前解決は Broker が行い、ハンドルを要求元へ複製する。入出力は `ReadFile` / `WriteFile`、待機は `\Device\Afd` への `IOCTL_AFD_POLL` で行う。`WSAStartup` は最初の要求で行うため、使わない限り起動時間は変わらない。
- ソケットは非 overlapped で作る。overlapped では、CRT や外部プログラムの `ReadFile` / `WriteFile` が失敗するためである。その代わり、同じ接続への入出力は直列になる。
- 最後の持ち主がプロセスの終了に任せて閉じると、接続が RST で切れる。zsh は終了前に明示的に閉じ、exec のラッパは外部プログラムの終了までソケットを持ち続ける。
- `bind` は `SO_EXCLUSIVEADDRUSE` を付ける。`listen` の待ち行列は 128 以上にする（Windows はあふれると RST を返すため）。ループバックへの接続は SYN の再送を止め、拒否を即座に返す。

### 3.10 クリップボード（`shim_clipboard.c`、`shim_clipboard_helper.c`）

user32 はクローンした子で使えず、他のアプリの応答待ちで固まることもある。そのため、1 回の読み書きごとに `zsh.exe --winzsh-clipboard <操作> <形式>` を Broker 経由で起動し、FD はそのプロセスとのパイプにする。書き込み側を持つプロセスがすべて閉じると、補助プロセスがクリップボードへ反映する。zsh は `NtQueryObject` のハンドル数で自分が最後の 1 つかを判定し、最後なら反映を待つ。本家は `close` の失敗を見ないため、`exec.c` の末尾で `wzsh_clipboard_take_failure()` を確かめて終了状態を 1 にする。外部プログラムの引数には一時ファイルを渡し、終了後に書き換えられていれば反映する。

### 3.11 ファイル監視（`shim_watch.c`、`win32/modules/Src/Win/winwatch.c`）

クローンした専用の子プロセスが `ReadDirectoryChangesW` で監視し、結果を名前付きパイプへ書く。zsh が持つ FD は普通のパイプなので、`select`・`poll`・`read`・サブシェルへの継承がそのまま働く。zsh 本体で重複 I/O を待つ方式は、受信バッファが fork の複製の対象になり変更を失うため採らない。子は FD・コンソール・作業フォルダを手放し、パイプの読み手がすべて閉じると終了する。

### 3.12 専用モジュール（`win32/modules/`）

`zsh/win/tools`（小道具）と `zsh/win/watch` は、本家と同じ `.mdd` + `.c` の形で `win32/modules/Src/Win/` に置く。`gen_zsh_code.py --extra-root` が本家のモジュールと合わせて登録する。小道具は、対応しない指定を同名の外部コマンドへ渡す。`tee`・`timeout`・コマンドを実行する形の `flock` は、外部コマンドと同じく fork した子で動かす。親の `trap`・変数・ジョブ制御に影響を残さず、`Ctrl-Z` やシグナルでの終了も外部コマンドと同じになる。

---

## 4. リポジトリ構成とビルド

```text
win-zsh/
├── CMakeLists.txt        ビルド定義 (CMake + Ninja + MinGW-w64 GCC)
├── upstream/zsh/         公式リポジトリの clone に patches/ を当てた作業ツリー
├── patches/              本家への変更 (主題別 13 本) と、基準版の記録 BASE
│   └── pending/          基準版より新しいコードに必要な変更
├── win32/include/, src/  Win32 / NT POSIX 互換層 (shim)
├── win32/modules/        win-zsh 専用のモジュール (zsh/win/tools、zsh/win/watch)
├── scripts/              コード生成・ビルド・テスト・設置・上流追従スクリプト
├── tests/, tools/        テスト一式・ネイティブ補助コマンドと、稼働中プロセスの診断ツール
└── poc/                  方式選定時の実証コード
```

本家のビルドが必要とする `autoconf`・`awk`・`sed`・`sh` は一切使用しない。プロトタイプ宣言（`.epro` / `.pro`）、モジュールヘッダ（`.mdh`）、シグナル・エラー名表、ZLE ウィジェット表などのコード生成はすべて `scripts/gen_zsh_code.py`（Python 標準ライブラリのみ）が担う。パッチ管理と上流追従の手順は [UPSTREAM.md](UPSTREAM.md) を参照。

---

## 5. 制約と代替

| できないこと | 理由 | 代替 |
|---|---|---|
| 外部の `tee`（MSYS 製・Rust 製）への `>(cmd)` と、パイプを指す `/dev/stdout` | 名前付きパイプは「切り詰めて開く」操作（`TRUNCATE_EXISTING` 等）を拒否する | 内蔵の `tee` を使う（`command tee` としない）。`fopen("w")` 等で切り詰めずに開くプログラムはそのまま動く |
| `mkfifo` コマンドで作る永続 FIFO | NTFS に FIFO ファイル種別が無い | `<(...)` `>(...)`、`coproc` |
| `chmod +x` だけで実行可能にする | NTFS に POSIX 実行ビットが無い | 拡張子を付けるか先頭に `#!` 行を書く |
| `chmod` による読み取り禁止、setuid / setgid / sticky | Windows の権限は ACL で管理される（`chmod` は読み取り専用属性のみ反映） | `icacls` |
| 使用中（カレント）ディレクトリの改名・削除 | OS がディレクトリハンドルで保護する | 先に `cd` で外へ出る |
| `zpty` の中で外部プログラムを端末として動かす（`stty` を含む） | 自作の擬似端末は外部プログラムからは名前付きパイプに見える | 対話が必要な外部プログラムは通常の端末上で動かす |
| 外部プログラムが自分自身を停止する（`sh -c 'kill -TSTP 0'`） | MSYS のシグナルは MSYS プロセス間だけで処理され互換層へ届かない | Windows ネイティブのプログラムなら `Ctrl-Z` と `kill -STOP` が使える |
| MSYS 製プログラムの `Ctrl-Z` | 端末入力を自前で処理し、親が MSYS でなければ停止シグナルを捨てる。外から強制停止すると、同じ端末で次に動かす MSYS 製プログラムの `Ctrl-C` が効かなくなる（実測）ため、あえて止めない | 初めから `&` を付けて動かすか、ネイティブ版コマンド（uutils など）を使う |
| 約 240〜260 文字を超える長いパス | 互換層が従来の Win32 `MAX_PATH` 基準のバッファと API 制限に従っている | `subst` やジャンクションでパスを短くする |
| `/dev/full` を外部プログラムに渡したときのエラー文言 | Windows に相当する実デバイスが無い（読み取り専用 `NUL` で代用） | 書き込み自体は失敗するが、エラー文言は `No space left` にならない |
| ネットワーク上のフォルダ（UNC）を作業場所にした `.bat` / `.cmd` | `cmd.exe` が UNC パスをカレントディレクトリにできない | ドライブ文字を割り当てる（`net use`） |
| MSYS 製プログラムがソケットを標準入力として読む | MSYS がソケットのハンドルを端末・パイプ・ファイルのいずれとも認めない（`Invalid argument`） | `while sysread -i $fd -o 1; do :; done \| cat` |
| 外部プログラムがソケットの読み取り待ちの間に、同じ接続へ書く | 同じ接続への入出力は直列になる（3.9）。相手からデータが届くまで待たされる | zsh だけで読み書きする |
| MSYS 製プログラムへ FD 3 以降を渡す | MSYS は CRT の FD 表を読まず、親が MSYS 製でなければ FD 0〜2 しか受け取らない | 標準入出力かファイル名で渡す |
| `ulimit` の `-f` `-n` `-u` `-m` `-l` `-s` に有限の値を設定する | 外部プログラムまで確実に制限する手段が無い | エラーになる。`-t`、`-v`、`-d` は使える（`-v` はコミット量で制限し、zsh 自身が約 10MB を使う） |
| `BG_NICE` の既定での有効化 | 優先度は厳密な優先順で、CPU が埋まっている間、優先度を下げたジョブは全く進まない（実測で 5 秒間に 0.00 秒） | 必要なら `setopt bgnice` |
| 外部プログラムへの `kill -INT` による穏やかな終了 | `Ctrl-C` は同じコンソールの全員に届き、特定の相手だけに送れない。`TERM` と `INT` は即座の強制終了になる | 端末の前面で動かして `Ctrl-C` を押す |
| 中継に未対応の古い版の zsh へ、別の端末から `KILL` 以外のシグナルを送る | 相手に配送させる手段が無い | 相手の zsh を起動し直す |
| 外部プログラムと zsh が同じパイプへ同時に書いて詰まっているときの、即座の中断 | 外部プログラムの書き込みを取り消すとデータが失われる | 読み手が読み進めた時点でシグナルが届く |
| `alarm`（`SIGALRM`）による、詰まったパイプへの書き込みの中断 | 期限は待機する側が確かめるため、書き込み中は気付けない | 別のプロセスから `TERM` などを送る |
| 監視中のフォルダの親フォルダの改名 | Windows が、開いているフォルダの上位の改名を拒む | 監視をやめてから改名する |
| すぐ戻るプログラム（`code` など）へ `/dev/clipboard` を引数で渡して編集する | 内容は、そのプログラムの実行中だけ一時ファイルに置かれる | `code --wait` のように終了を待たせる |
| サブシェルで取った `flock` を親へ残す、親のロックを子が変える、フォルダをロックする | `LockFileEx` の所有者はプロセス単位で、フォルダは扱えない | ロックするプロセスの中で処理を終える |
| コンソールでの `stty intr`・`stty cols` など、MSYS 製プログラムに効く `stty -echo` | コンソールに相当する設定が無い。MSYS は端末の設定を自分で戻す | `zpty` の中では変えられる。設定できないものはエラーになる |
| 引用符で囲んだ `*` を一部の MinGW 製プログラムへそのまま渡す | 相手側 CRT の起動処理が引数のワイルドカードを独自展開する | 相手プログラム側の仕様。MSVC 製と MSYS 製の多く、および同梱のテスト補助コマンド（`_CRT_glob = 0` 指定済み）は影響を受けない |
| 未対応モジュール：`attr`, `cap`, `curses`, `db/gdbm`, `pcre`, `watch`, `example` | 外部 C ライブラリまたは Unix 固有カーネル機構に依存する | 正規表現は内蔵の `zsh/regex`（`=~` 演算子）を使用する |

---

## 6. Linux との対応一覧

実機で動作を確認した結果である。制約の詳細は 5 章を参照。

### 6.1 写像して動くもの

| Linux の書き方 | Windows での実体 |
|---|---|
| `/` へのパス（`cd /` など） | 現在のドライブのルート。UNC パス上にいるときは `%SystemDrive%` |
| `/c/...` 〜 `/z/...` | 実在するドライブの `C:/...` 〜 `Z:/...` |
| `~`、`$HOME` | 環境変数 `HOME`。未設定時は `USERPROFILE`（ネスト起動で意図的に `unset` された場合を除く） |
| `/tmp` | `%TEMP%`（`GetTempPathW`）。外部プログラムへの引数も `/tmp` または `/tmp/...` なら実パスへ変換する |
| `/dev/null` | `NUL`。外部プログラムへの引数も、引数全体が `/dev/null` なら `NUL` に置き換える |
| `/dev/tty` | コンソール（`CONIN$` / `CONOUT$`）、または制御端末となっている `zpty` スレーブ |
| `/dev/stdin`、`/dev/stdout`、`/dev/stderr`、`/dev/fd/N` | 該当する FD の複製（リダイレクト・条件式・外部プログラムの引数で使用可能。引数は全体が一致する場合） |
| なし（`/dev/clipboard`、`/dev/clipboard/{text,png,html,files,formats}`） | Windows のクリップボード。リダイレクトと、外部プログラムの標準入出力・引数で使える |
| `/dev/zero`、`/dev/full`、`/dev/random`、`/dev/urandom` | 互換層が内容を合成する。外部プログラムへは標準入力（FD 0）のリダイレクトとして渡せる |
| `/bin/sh`、`/usr/bin/sh`、`/bin/zsh`、`/usr/bin/zsh`、`/usr/local/bin/zsh` | `zsh.exe` 自身 |
| `/usr/bin/env`、`/bin/env` | 互換層による内蔵エミュレーション（`-i`、`-u`、`-S`、`--`、`NAME=VAL` 対応） |
| `/etc/zshenv`、`/etc/zshrc` など | 設置先の `etc/` にある同名のファイル |
| `#!/bin/bash`、`#!/usr/bin/python` など | 指定パスに無ければ `PATH` 上の同名コマンド（`bash` は WSL を除外し Git Bash も探索） |
| シンボリックリンク、ハードリンク、助言ロック、開いたままのファイルの削除・上書きリネーム | NTFS の機能および Windows 10+ POSIX セマンティクス |
| `kill`、`trap`、`jobs`、`fg`、`bg`、`$!`、終了コード `128 + 番号` | 共有メモリのプロセス表、シグナルイベント、Spawn Broker の Job Object |

### 6.2 近似で動くもの

| 項目 | Linux との違い |
|---|---|
| 実行可能判定（`[[ -x ]]`） | 拡張子（`.exe` `.com` `.cmd` `.bat` `.ps1`）または先頭 2 バイト（`#!` / `MZ`）で決まる。`chmod +x` は効かない |
| 権限の表示 | 読み取り専用属性（`FILE_ATTRIBUTE_READONLY`）のみが実属性と連動する。`umask` は設定値を記憶・返却するのみ |
| 所有者（UID / GID） | 常に `1000`。`chown` / `fchown` / `lchown` は存在確認のみで成功を返す |
| 大文字と小文字 | ファイルの存在・オープン判定は区別しない（NTFS 既定）。glob パターン照合は区別する |
| ファイル名に使えない文字 | `\` `/` `:` `?` `*` `"` `<` `>` `\|` は NTFS 上のファイル名に使えない |
| 環境変数 | 親から引き継ぎ、`Path` のみ `PATH` に正規化する。zsh 内部では変数名の大文字小文字を区別する（例：環境により `$SystemRoot` と `$SYSTEMROOT` は別扱い） |
| CRLF 改行 | スクリプト・関数ファイルの読み込みとコマンド置換 `$(...)` は `\r\n` を自動処理する。パイプラインの `\| while read` では外部コマンドが出力した `\r` が行末に残る |
| `$PPID` | ルートとして起動した最上位の zsh では `1` |
| シグナル番号 | Linux に合わせる。ただし MSVCRT の定義と衝突する `SIGABRT` は `22`、`SIGTTIN` / `SIGTTOU` は `30` / `31`（`21` は `SIGBREAK`） |
| `ulimit -t` `-v` `-d`、`nice` | Job Object と優先度クラスで近似する（3.2）。強制できない資源への有限値はエラーになる |
| `pgrep`・`pkill` | 現在の利用者のプロセスだけを扱い、呼び出し元のシェルを含めない |
