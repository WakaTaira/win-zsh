/*
 * winzsh_internal.h - Win32/NT POSIX 互換層 (shim) 内部共有ヘッダ
 */
#ifndef WINZSH_INTERNAL_H
#define WINZSH_INTERNAL_H

#define WINZSH_SHIM_IMPL 1
#define WIN32_LEAN_AND_MEAN
#define _WIN32_WINNT 0x0A00
#define NTDDI_VERSION 0x0A000006

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <winioctl.h>
#include "winzsh_compat.h"
#include <sys/resource.h>

/* 開いていない FD を調べても安全な代用品へ差し替える (shim_crtfd.c) */
intptr_t wzsh_osfhandle(int fd);
#define _get_osfhandle(fd) wzsh_osfhandle(fd)

/*
 * パスを置く領域の大きさ。zsh が扱うパスの上限 (PATH_MAX = 4096 バイト) に合わせる。
 * UTF-16 の 1 単位は、UTF-8 で最大 3 バイトになる。
 */
#define WZSH_PATH_CHARS PATH_MAX
#define WZSH_PATH_BYTES (WZSH_PATH_CHARS * 3)

/* --- NT カーネル未公開 API 型定義 --- */
typedef LONG NTSTATUS;
#define STATUS_SUCCESS                ((NTSTATUS)0x00000000L)
#define STATUS_PROCESS_CLONED         ((NTSTATUS)0x00000129L)
#define STATUS_INSUFFICIENT_RESOURCES ((NTSTATUS)0xC000009AL)

#define RTL_CLONE_PROCESS_FLAGS_INHERIT_HANDLES  0x00000002

typedef struct _WZSH_CLIENT_ID {
    HANDLE UniqueProcess;
    HANDLE UniqueThread;
} WZSH_CLIENT_ID;

typedef struct _WZSH_SECTION_IMAGE_INFORMATION {
    PVOID TransferAddress;
    ULONG ZeroBits;
    SIZE_T MaximumStackSize;
    SIZE_T CommittedStackSize;
    ULONG SubSystemType;
    ULONG SubSystemVersion;
    ULONG GpValue;
    USHORT ImageCharacteristics;
    USHORT DllCharacteristics;
    USHORT Machine;
    BOOLEAN ImageContainsCode;
    UCHAR ImageFlags;
    ULONG LoaderFlags;
    ULONG ImageFileSize;
    ULONG CheckSum;
} WZSH_SECTION_IMAGE_INFORMATION;

typedef struct _WZSH_RTL_USER_PROCESS_INFORMATION {
    ULONG Length;
    HANDLE ProcessHandle;
    HANDLE ThreadHandle;
    WZSH_CLIENT_ID ClientId;
    WZSH_SECTION_IMAGE_INFORMATION ImageInformation;
} WZSH_RTL_USER_PROCESS_INFORMATION;

typedef NTSTATUS (NTAPI *PFN_RtlCloneUserProcess)(
    ULONG ProcessFlags,
    PSECURITY_DESCRIPTOR ProcessSecurityDescriptor,
    PSECURITY_DESCRIPTOR ThreadSecurityDescriptor,
    HANDLE DebugPort,
    WZSH_RTL_USER_PROCESS_INFORMATION *ProcessInformation
);
typedef NTSTATUS (NTAPI *PFN_NtTerminateProcess)(HANDLE ProcessHandle, NTSTATUS ExitStatus);
typedef NTSTATUS (NTAPI *PFN_NtSuspendProcess)(HANDLE ProcessHandle);
typedef NTSTATUS (NTAPI *PFN_NtResumeProcess)(HANDLE ProcessHandle);
typedef NTSTATUS (NTAPI *PFN_NtQueryPerformanceCounter)(PLARGE_INTEGER Counter, PLARGE_INTEGER Frequency);
typedef NTSTATUS (NTAPI *PFN_NtQueryInformationFile)(HANDLE FileHandle, PVOID IoStatusBlock,
    PVOID FileInformation, ULONG Length, int FileInformationClass);

extern PFN_RtlCloneUserProcess g_RtlCloneUserProcess;
extern PFN_NtTerminateProcess   g_NtTerminateProcess;
extern PFN_NtSuspendProcess     g_NtSuspendProcess;
extern PFN_NtResumeProcess      g_NtResumeProcess;
extern PFN_NtQueryInformationFile g_NtQueryInformationFile;
extern PFN_NtQueryPerformanceCounter g_NtQueryPerformanceCounter;

/* 写し取ったプロセスに残る ntdll のロックの後始末 (shim_clone.c) */
void wzsh_clone_find_stale_locks(HMODULE ntdll);
void wzsh_clone_release_stale_locks(void);

/* fork した子のコンソールへの接続 (shim_attach.c) */
void wzsh_attach_init(void);
void wzsh_attach_console_of(DWORD parent_real_pid);
void wzsh_prepend_console_input(const INPUT_RECORD *records, DWORD count);
HANDLE wzsh_open_process(DWORD access, DWORD pid);

/* --- ファイルディスクリプタ・メタデータ --- */
#define WZSH_MAX_FDS 2048

typedef enum {
    WZSH_FD_NONE = 0,
    WZSH_FD_FILE,
    WZSH_FD_PIPE,
    WZSH_FD_CONSOLE_IN,
    WZSH_FD_CONSOLE_OUT,
    WZSH_FD_DEVNULL,
    WZSH_FD_DEV_ZERO,
    WZSH_FD_DEV_FULL,
    WZSH_FD_DEV_RANDOM,
    WZSH_FD_FIFO_SERVER,
    WZSH_FD_PTY_MASTER,
    WZSH_FD_PTY_SLAVE,
    WZSH_FD_SOCKET
} wzsh_fd_type_t;

typedef struct {
    wzsh_fd_type_t type;
    int cloexec;
    int fl_flags;
    int pty_id;
    DWORD pipe_unit;    /* 1 回に書く上限。0 なら未調査 (shim_pipe.c) */
    void *extra;
    int is_watch;                   /* フォルダの監視結果が届くパイプ (shim_watch.c) */
    HANDLE clip_commit;             /* クリップボードへの書き込みを担う補助プロセス (shim_clipboard.c) */
    HANDLE append_writable;         /* 追記の FD で、MSYS 製と子の zsh へ渡す書き込み可能なハンドル (shim_append.c) */
    HANDLE fifo_write;              /* 読み書き両用で開いた FIFO の書き込み側。FD 自身は読み取り側を指す (shim_mkfifo.c) */
} wzsh_fd_meta_t;

extern wzsh_fd_meta_t g_fd_meta[WZSH_MAX_FDS];

/* --- セッション共有メモリプロセステーブル --- */
/*
 * スロット数の上限。領域は予約だけしておき、使う分を WZSH_PROCS_CHUNK 個ずつコミットする。
 * 走査は procs_used までで足りる。
 */
#define WZSH_MAX_PROCS   16384
#define WZSH_PROCS_CHUNK 256

typedef enum {
    WZSH_PROC_UNUSED = 0,
    WZSH_PROC_RUNNING = 1,
    WZSH_PROC_STOPPED = 2,
    WZSH_PROC_EXITED  = 3,
    WZSH_PROC_SIGNALED = 4
} wzsh_proc_state_t;

/* 端末のクローズ・ログオフ・シャットダウンの通知を、どこまで受け取ったか */
enum {
    WZSH_HANGUP_NONE,           /* 受け取っていない */
    WZSH_HANGUP_TERM,           /* HUP 以外のシグナルとして受け取った */
    WZSH_HANGUP_HUP,            /* HUP として受け取った */
    WZSH_HANGUP_HUP_REPEATED    /* 対話シェルが重ねて送った HUP を、1 回省いた */
};

/* 資源の使用量 (shim_usage.c) */
typedef struct {
    uint64_t utime_100ns;
    uint64_t stime_100ns;
    uint64_t peak_memory;           /* 最も多く使ったプロセスの、物理メモリの最大量 (バイト) */
    uint64_t page_faults;
} wzsh_usage_t;

/* 終わった外部プログラムの記録 */
typedef struct {
    uint64_t started_at;            /* 時刻は FILETIME */
    uint64_t ended_at;
    int is_lone_cmd;                /* cmd.exe が、他のプログラムを 1 つも起動せずに終わった */
    int by_interrupt;               /* SIGINT で終わった。共有メモリへ記録するときに決める */
} wzsh_program_end_t;

/* スロットの印 (flags)。複数のプロセスが同時に変えるため、Interlocked で操作する */
enum {
    WZSH_FLAG_FIFO_WAITING = 1,     /* 自分が中身を担うプロセス置換のパイプを、相手が開くのを待っている */
    WZSH_FLAG_FIFO_RELEASED = 2,    /* そのパイプを、もう誰も開かないと作り手が知らせた */
    WZSH_FLAG_CONTAINS = 4          /* exec 先の win-zsh も、起動するプログラムの子を Job から抜けさせない (timeout の中) */
};

typedef struct {
    volatile LONG in_use;
    DWORD pid;
    DWORD ppid;
    DWORD pgid;
    DWORD left_pgid;                /* 起動した後に自分でグループを作った zsh が、それまでいたグループ (無ければ 0) */
    DWORD win32_exec_pid;           /* execve() で置き換わった実プロセスの PID (未 exec なら 0) */
    volatile int exec_is_shell;     /* exec 先が win-zsh 自身で、このスロットの身元を引き継いでいる */
    volatile int exec_ignores_interrupt; /* 端末の Ctrl-C を受け取っても無視する (標準入力が端末でない MSYS 製) */
    volatile int exec_new_group;    /* CREATE_NEW_PROCESS_GROUP で起動した (端末の Ctrl-C が届かない) */
    volatile DWORD suspended_pid;   /* NtSuspendProcess で直接止めた zsh プロセスの実 PID (Job 単位の停止なら 0) */
    volatile int state;
    volatile int exit_code;
    volatile int term_sig;
    volatile int stop_sig;
    volatile int stop_reported;
    volatile int cont_reported;
    volatile uint64_t pending_sigs;
    volatile uint64_t ignored_sigs;
    volatile uint64_t caught_sigs;
    uint64_t interrupted_at;        /* 外部プログラムの実行中に、最後に Ctrl-C が押された時刻 (FILETIME)。無ければ 0 */
    volatile int feeds_procsubst;   /* 別のプログラムが読む <(...) の中身を書いている */
    LONG birth_seq;                 /* 生成順。fifo_seq と同じ列から採番する */
    volatile LONG flags;            /* WZSH_FLAG_* の組み合わせ */
    wzsh_usage_t usage;             /* 自身と待ち終えた子孫の使用量。終了したときに書く */
    struct rlimit rlimits[RLIM_NLIMITS];    /* exec 先の win-zsh へ引き継ぐ資源制限 */
    uint64_t start_time;            /* pid のプロセスの生成時刻。PID の再利用を見分ける (不明なら 0) */
    volatile uint64_t write_status; /* 実行中のパイプ書き込みの IO_STATUS_BLOCK (0 = 書いていない) */
    volatile DWORD write_tid;       /* 上記の書き込みを行うスレッド */
    volatile LONG write_seq;        /* 書き込みのたびに増える */
    volatile LONG terminal_reads;   /* 端末からの 1 文字ずつの入力を待っている深さ (トラップの中の read で 2 以上になる) */
    volatile int stdio_ptys[3];     /* exec 先の win-zsh へ引き継ぐ FD 0〜2 のうち、擬似端末であるものの番号 (それ以外は 0) */
    volatile DWORD starter_pid;     /* Broker を起動し直せる正規の Win32 プロセスの実 PID (fork した子では 0) */
    volatile DWORD wrapper_pid;     /* win32_exec_pid の終了を待つラッパの実 PID */
    volatile uint64_t exec_job;     /* win32_exec_pid の Job の、ラッパでのハンドル値 */
    volatile int ctty_pty;          /* exec 先の win-zsh へ引き継ぐ、制御端末の擬似端末の番号 (無ければ 0) */
    volatile DWORD ctty_holder;     /* 次の 2 つのハンドルを持つプロセスの実 PID。exec を重ねると pid とは異なる */
    volatile uint64_t ctty_read;    /* 上記の擬似端末のスレーブ側 */
    volatile uint64_t ctty_write;
    volatile LONG hangup_delivered; /* 終了を求める通知を受け取ったか (WZSH_HANGUP_*) */
    volatile uint64_t held_sigs;    /* 停止中の外部プログラムへ届いたシグナル。再開したときに届ける */
    volatile int notified_sig;      /* 外部プログラムへ制御イベントとして届けた、最後のシグナル (無ければ 0) */
    volatile LONG awaits_session;   /* 別のセッションで動くコマンドを待つ setsid。グループは異なるが、timeout の対象に含める */
} wzsh_proc_slot_t;

/* zpty 用の擬似端末 (shim_pty.c) */
#define WZSH_MAX_PTYS 16
typedef struct {
    volatile int id;                /* 0 = 未使用 */
    DWORD owner_pid;                /* マスターを開いたプロセス */
    volatile DWORD fg_pgid;
    DWORD leader_pid;               /* この擬似端末を制御端末にしたプロセス (無ければ 0) */
    uint64_t leader_start;          /* 上記の生成時刻。PID の再利用を見分ける */
    volatile LONG eof_count;        /* 空行での ^D により、スレーブへ報告すべき EOF の数 */
    struct termios tio;
    struct winsize ws;
    uint32_t line_len;              /* カノニカルモードで組み立て中の行 */
    unsigned char line[4096];
} wzsh_pty_t;

/*
 * 読み書き両用で開いたままの FIFO (shim_mkfifo.c)。世話役の Broker が消えたときに、セッションの Broker がここから端を
 * 受け取って引き継ぐ。
 */
#define WZSH_MAX_FIFO_HOLDS 16
typedef struct {
    LONG64 holder;                  /* 開いた zsh (wzsh_owner_id。0 = 未使用) */
    uint64_t read_end, write_end;   /* holder の中で有効なハンドル */
    wchar_t name[80];               /* 世話役が待ち受けるパイプの名前 */
} wzsh_fifo_hold_t;

typedef struct {
    uint32_t magic;
    volatile LONG64 lock;           /* 0 = 未取得、それ以外 = 保持者 (wzsh_owner_id) */
    volatile LONG fifo_seq;
    DWORD root_pid;
    DWORD console_owner_pid;
    volatile DWORD fg_pgid;
    volatile DWORD shell_pgid;      /* 最後に自分のグループを前面にしたシェルのグループ。まだ無ければ 0 */
    volatile LONG interrupts;       /* Ctrl-C を配った回数 */
    volatile DWORD interrupted_pgid; /* 最後の Ctrl-C を受け取ったグループ */
    volatile DWORD zle_pid;         /* 最後に ZLE で入力を待った zsh */
    volatile LONG zle_interrupt_lent; /* ZLE のウィジェットが動く間、コンソールの Ctrl-C を有効にしている */
    volatile LONG input_discards;   /* Ctrl-C で未読の入力を捨てた回数。各プロセスは手元の分を捨てる契機にする */
    uint64_t sentinel_write;        /* 全 zsh プロセスが同じ値で継承しているセンチネルのハンドル値 */
    uint64_t sentinel_read;         /* 同じく読み取り端。Broker を起動し直すときに渡す */
    volatile DWORD broker_pid;
    volatile uint64_t broker_start_time;    /* broker_pid の生成時刻。PID の再利用を見分ける */
    volatile LONG64 broker_starter; /* Broker を起動し直している zsh (wzsh_owner_id。0 = なし) */
    volatile LONG broker_wanted;    /* 自分では起動できない zsh が、起動し直しを求めている */
    volatile LONG no_ctty;          /* setsid で始めたセッション。見えないコンソールを制御端末とみなさない */
    uint64_t owner_handle;          /* このセッションを待っている setsid のハンドル (無ければ 0)。代表のプロセスの中で有効な値 */
    volatile LONG console_closing;  /* 端末が閉じられた、または閉じられようとしている */
    volatile LONG termination_forwarded; /* 終了を求める通知を、fork した子へ伝え終えた */
    volatile LONG hangup_seq;       /* 上記の時点の fifo_seq。それより後に生まれた zsh には伝えない */
    volatile DWORD early_exit_pgid; /* zsh が Ctrl-C を配る前に終わった、前面の外部プログラムのグループ (無ければ 0) */
    wzsh_program_end_t early_exit;  /* 上記のプログラムの記録 */
    volatile LONG fork_works;       /* fork した子が、一度でも初期化を終えた */
    volatile LONG64 last_interrupt; /* 最後に端末の Ctrl-C が届いた時刻 (GetTickCount64) */
    volatile int console_tio_ready; /* console_tio を初期化済み */
    struct termios console_tio;     /* コンソールの端末設定。同じ端末を使う全 zsh プロセスが共有する */
    volatile DWORD console_modes_set[2]; /* このセッションが最後に設定した入力と出力のモード (WZSH_MODE_SET 付き。0 = 変えていない) */
    wchar_t broker_pipe[128];       /* Broker を起動するたびに変わる。ロックを取って読み書きする */
    wchar_t shm_name[128];
    uint32_t pty_serial;
    wzsh_pty_t ptys[WZSH_MAX_PTYS];
    wzsh_fifo_hold_t fifo_holds[WZSH_MAX_FIFO_HOLDS];
    volatile LONG procs_used;       /* 使用中のスロットは全てこの番号より前にある */
    LONG procs_committed;
    wzsh_proc_slot_t procs[];
} wzsh_shm_t;

/* 端末のクローズなどの通知 (shim_hangup.c) */
int wzsh_hangup_signal(DWORD ctrl_type, const wzsh_proc_slot_t *target);
void wzsh_hangup_forward(DWORD ctrl_type, DWORD own_pgid);
void wzsh_hangup_watch_console(void);

/* 異なるビルドの zsh.exe が同じセッションへ接続しないよう、共有する構造体と Broker への要求の大きさを識別子へ含める */
#define WZSH_SHM_BYTES (sizeof(wzsh_shm_t) + WZSH_MAX_PROCS * sizeof(wzsh_proc_slot_t))
#define WZSH_SHM_MAGIC (0x575A0000U ^ (uint32_t)WZSH_SHM_BYTES ^ (uint32_t)(sizeof(wzsh_broker_req_hdr_t) << 8))

/* --- Spawn Broker RPC パケット --- */
#define WZSH_BROKER_MAX_HANDLES 64
#define WZSH_CMDLINE_MAX        32767   /* CreateProcessW の上限 (wchar_t 数、終端込み) */

typedef enum {
    WZSH_BROKER_REQ_SPAWN   = 1,
    WZSH_BROKER_REQ_KILL    = 2,
    WZSH_BROKER_REQ_SUSPEND = 3,
    WZSH_BROKER_REQ_RESUME  = 4,
    WZSH_BROKER_REQ_NOTIFY  = 6,    /* Job の全員へ、シグナルに当たる制御イベントを届ける (shim_notify.c) */
    WZSH_BROKER_REQ_NOTIFY_PID = 7, /* 同じことを、job_key に入れた PID のプロセス 1 つへ行う */
    WZSH_BROKER_REQ_FIFO_HOST = 8,  /* app_path に入れた名前の FIFO の世話を始める (shim_mkfifo.c) */
    WZSH_BROKER_REQ_FIFO_GUARD = 9, /* job_key に入れた番号の fifo_holds の、世話役が消えないかを見張る */
    WZSH_BROKER_REQ_RELAY_INT = 10, /* 端末の Ctrl-C を、Job のうち、無視して動く MSYS 製だけへ届ける */
    WZSH_BROKER_REQ_LOGINS  = 5,    /* 応答は shim_logins.c が送る */
    WZSH_BROKER_REQ_SOCKET  = 64    /* 続けて wzsh_socket_req_t を送る (winzsh_socket_rpc.h) */
} wzsh_broker_op_t;

typedef struct {
    uint32_t op;
    DWORD requester_pid;            /* ハンドルを複製する相手の実 PID */
    DWORD job_key;                  /* Job Object の識別子 (exec ラッパのスロット PID) */
    uint32_t new_group;
    int sig;
    DWORD priority_class;           /* 0 なら既定 */
    uint64_t cpu_limit_100ns;       /* プロセスごとの CPU 時間の上限 (0 = 無制限) */
    uint64_t memory_limit;          /* プロセスごとのコミット量の上限 (0 = 無制限) */
    uint32_t contained;             /* 中のプロセスが Job から抜け出すことを禁じる */
    uint32_t console_lost;          /* 要求元が、端末が閉じられたことを既に知っている */
    uint32_t new_session;           /* 見えない新しいコンソールを持たせ、要求元の Job からも切り離す (shim_session.c) */
    uint64_t h_stdin;
    uint64_t h_stdout;
    uint64_t h_stderr;
    uint32_t extra_handle_count;
    uint64_t extra_handles[WZSH_BROKER_MAX_HANDLES];
    int32_t extra_fds[WZSH_BROKER_MAX_HANDLES];     /* extra_handles に対応する FD 番号 (3 以上) */
    wchar_t app_path[WZSH_PATH_CHARS];
    wchar_t cwd[MAX_PATH];          /* CreateProcessW の上限。超える場合は shim_long_cwd.c が扱う */
    uint32_t cmdline_len;
    uint32_t env_wchars;
    /* 続けて cmdline (wchar_t[cmdline_len]) + env_block (wchar_t[env_wchars]) を送信 */
} wzsh_broker_req_hdr_t;

typedef struct {
    DWORD win32_err;
    DWORD child_pid;
    uint64_t h_process_in_requester;
} wzsh_broker_resp_t;

/*
 * SPAWN の応答の後に続く手順。
 *   要求元 → Broker: 1 バイト (応答を受け取った)
 *   Broker → 要求元: wzsh_broker_ready_t (Job の寿命を Broker から切り離した)
 *   要求元 → Broker: 1 バイト (プロセスを走らせた)
 * ready を受け取るまでは走らせないため、途中で Broker が落ちても、二重に実行せずに起動をやり直せる。
 */
typedef struct {
    uint64_t h_job_in_requester;
} wzsh_broker_ready_t;

/* --- グローバルランタイム状態 --- */
extern wzsh_shm_t *g_shm;
extern HANDLE g_shm_handle;
extern HANDLE g_sentinel_write;
extern HANDLE g_sentinel_read;
extern HANDLE g_my_sig_event;
extern DWORD g_my_pid;              /* POSIX としての PID ($$)。exec で起動された zsh ではラッパの PID を引き継ぐ */
extern DWORD g_real_pid;            /* Win32 としての実 PID */
extern DWORD g_main_tid;            /* zsh 本体が動くスレッド。シグナルハンドラはこのスレッドでのみ実行する */
extern wzsh_proc_slot_t *g_my_slot;
extern DWORD g_my_ppid;
extern DWORD g_my_pgid;
extern int g_is_forked_child;
extern int g_is_broker;             /* Spawn Broker として動いている */
extern wchar_t g_self_exe_w[MAX_PATH];
extern char g_self_exe_posix[MAX_PATH * 3];
extern char g_share_zsh_posix[WZSH_PATH_BYTES];
extern wchar_t g_sysconf_dir_w[MAX_PATH];
extern wchar_t g_temp_dir_w[MAX_PATH + 1];      /* /tmp の実際の場所。末尾に \ が付く */
int wzsh_query_profile_dir(wchar_t *out, DWORD cap);
void wzsh_temp_dir_init(void);
extern char g_account_name[128];                /* 利用者の名前とホーム。環境変数が無いときに使う */
extern char g_account_home[MAX_PATH * 3];
void wzsh_account_init(void);
int wzsh_is_app_exec_link(const wchar_t *wpath);
time_t wzsh_console_last_input(void);
void wzsh_console_note_wait(ULONGLONG since);
void wzsh_console_check_busy_widget(void);
DWORD wzsh_alarm_limit_wait(DWORD limit);

/* 直接追跡中の子プロセスハンドル配列 (waitpid / SIGCHLD 高速検知用) */
typedef struct {
    DWORD pid;
    HANDLE hProcess;
} wzsh_child_handle_t;

extern wzsh_child_handle_t *g_children;
extern int g_children_used;         /* 使用中の要素は全てこの番号より前にある */

/* --- 内部ヘルパー関数群 --- */
void wzsh_shm_lock(void);
void wzsh_shm_unlock(void);
wzsh_proc_slot_t *wzsh_shm_find_proc(DWORD pid);
wzsh_proc_slot_t *wzsh_shm_alloc_proc(DWORD pid, DWORD ppid, DWORD pgid);
void wzsh_shm_disown_children(DWORD ppid);
int wzsh_shm_drop_stale_slot(wzsh_proc_slot_t *slot);
HANDLE wzsh_open_signal_event(DWORD pid, int create);
void wzsh_notify_pid_event(DWORD target_pid);
void wzsh_mark_job_shell(int on);
int wzsh_is_job_shell(DWORD real_pid);
int wzsh_slot_is_alive(const wzsh_proc_slot_t *s);
int wzsh_slot_is_shell(const wzsh_proc_slot_t *s);
void wzsh_forward_console_interrupt(uint64_t pressed_at);
void wzsh_interrupt_note_program_end(HANDLE child, HANDLE job, const wchar_t *path);
int wzsh_exits_by_interrupt(const wzsh_proc_slot_t *slot);
void wzsh_interrupt_note_early_exit(const wzsh_proc_slot_t *slot);
uint64_t wzsh_interrupt_delivery_time(void);
void wzsh_interrupt_before_fork(void);
void wzsh_interrupt_share_with_child(wzsh_proc_slot_t *child);
void wzsh_interrupt_init_forked_child(void);
void wzsh_interrupt_note_action(wzsh_sighandler_t handler);
void wzsh_interrupt_after_join(void);
void wzsh_interrupt_after_foreground(void);
DWORD wzsh_shell_group(void);
int wzsh_foreground_runs_job_shell(void);
int wzsh_interrupt_reports_signal(void);

int wzsh_utf8_to_wide(const char *utf8, wchar_t *wbuf, int wbuf_cap);
wchar_t *wzsh_utf8_dup_wide(const char *utf8);
char *wzsh_wide_dup_utf8(const wchar_t *wide);
int wzsh_wide_to_utf8(const wchar_t *wide, char *ubuf, int ubuf_cap);
const wchar_t *wzsh_parse_one_arg(const wchar_t *p, wchar_t *dst);
void wzsh_time_init(void);
int64_t wzsh_days_from_civil(int64_t y, int month, int day);
const char *wzsh_composite_time_format(char spec);  /* %F や %T を元の指定に展開する。該当しなければ NULL */
void wzsh_env_init(void);
extern wzsh_usage_t g_children_usage;
void wzsh_usage_add(wzsh_usage_t *total, const wzsh_usage_t *part);
void wzsh_usage_of_process(HANDLE process, wzsh_usage_t *out);
void wzsh_usage_of_program(HANDLE process, HANDLE job, wzsh_usage_t *out);
void wzsh_usage_to_rusage(const wzsh_usage_t *usage, struct rusage *out);
/* 長い作業場所から起動するときに、環境変数へ加えるもの (shim_long_cwd.c) */
typedef struct {
    const wchar_t *handoff_cwd;     /* 起動する zsh が自分で移る作業場所 */
    wchar_t path_prefix[WZSH_PATH_CHARS];
    wchar_t msystem[16];
} wzsh_env_extra_t;
wchar_t *wzsh_build_env_block(char *const envp[], const wzsh_env_extra_t *extra, uint32_t *out_wchars);


typedef enum {
    WZSH_PATH_NORMAL = 0,
    WZSH_PATH_DEV_NULL,
    WZSH_PATH_DEV_TTY,
    WZSH_PATH_DEV_FD,
    WZSH_PATH_FIFO
} wzsh_special_path_t;

wzsh_special_path_t wzsh_path_to_win32(const char *posix_path, wchar_t *wout, int wout_cap, int *out_dev_fd);
wzsh_special_path_t wzsh_path_to_win32_as_is(const char *posix_path, wchar_t *wout, int wout_cap, int *out_dev_fd);
int wzsh_unusable_path_errno(const char *path);
void wzsh_cwd_init(void);
void wzsh_win32_to_posix(const wchar_t *wpath, char *out, int out_cap);
void wzsh_win32_to_posix_as_is(const wchar_t *wpath, char *out, int out_cap);
int wzsh_is_drive_letter(wchar_t c);
int wzsh_is_verbatim_path(const wchar_t *path);
void wzsh_store_names(wchar_t *path);
void wzsh_restore_names(wchar_t *path);
void wzsh_win32_err_to_errno(DWORD err);
int wzsh_is_document(const wchar_t *path);
int wzsh_is_being_deleted(DWORD err);
DWORD wzsh_missing_path_error(const wchar_t *wpath, DWORD err);

/* --- 開かずに属性を得る stat の近道 (shim_stat.c) --- */
typedef enum { WZSH_NAME_UNKNOWN = 0, WZSH_NAME_FOUND, WZSH_NAME_MISSING } wzsh_name_result_t;
void wzsh_stat_init(void);
wzsh_name_result_t wzsh_query_by_name(const wchar_t *wpath, BY_HANDLE_FILE_INFORMATION *out, FILETIME *changed);
DWORD wzsh_get_attributes(const wchar_t *wpath);

int wzsh_run_broker_main(const wchar_t *pipe_name, uint64_t sentinel_read_val);
int wzsh_broker_call_job_op(uint32_t op, DWORD job_key, int sig);
int wzsh_is_shell_path(const wchar_t *path);

/* --- ファイルとしての FIFO (shim_mkfifo.c) --- */
int wzsh_may_be_fifo_size(uint64_t size);
int wzsh_is_fifo_file(const wchar_t *path);
int wzsh_create_fifo_file(const char *path);
int wzsh_open_fifo_file(const wchar_t *path, int flags, int cloexec);
void wzsh_fifo_release(int fd);
HANDLE wzsh_fd_write_handle(int fd);
DWORD wzsh_fifo_host_start(const wchar_t *name);
int wzsh_broker_call_fifo_host(const wchar_t *name);
int wzsh_broker_call_fifo_guard(DWORD index);
DWORD wzsh_fifo_guard_start(DWORD index);
void wzsh_fifo_guard_all(void);

/* --- 外部プログラムへの INT・HUP・TERM (shim_notify.c) --- */
int wzsh_signal_is_notifiable(int sig);
DWORD wzsh_notify_process(DWORD pid, int sig);
DWORD wzsh_notify_job(HANDLE job, int sig, int msys_only);
int wzsh_read_remote(HANDLE process, uint64_t address, void *out, SIZE_T size);
int wzsh_is_initializing(HANDLE process, uint64_t peb);
uint64_t wzsh_peb_address(HANDLE process);
uint64_t wzsh_console_flags_address(HANDLE process, uint64_t peb);

#define EXIT_BY_CONSOLE_EVENT 0xC000013AU   /* STATUS_CONTROL_C_EXIT。Ctrl-C と、端末が閉じられたことによる終了 */
void wzsh_console_settle_exit_reason(DWORD exit_code);

/* --- Broker の起動と接続 (shim_broker_start.c) --- */
#define WZSH_BROKER_TRIES 10        /* 途中で Broker が落ちたときに、別の Broker へ依頼し直す回数 */
int wzsh_broker_create(void);
HANDLE wzsh_broker_connect(void);
void wzsh_broker_wait_lost(void);
void wzsh_broker_answer_request(void);
void wzsh_broker_wait_child(HANDLE child);
void wzsh_broker_keep_alive(void);
BOOL wzsh_read_exact(HANDLE hPipe, void *dst, DWORD bytes);
void wzsh_logins_broker_serve(HANDLE hPipe);

/* --- 端末をまたぐシグナル (shim_relay.c) --- */
typedef enum {
    WZSH_PROBE_NOT_ZSH = 0,
    WZSH_PROBE_ZSH,
    WZSH_PROBE_DENIED               /* zsh ではあるが、権限が異なり触れられない */
} wzsh_zsh_probe_t;
#define WZSH_RELAY_NOT_ZSH (-2)
wzsh_zsh_probe_t wzsh_probe_zsh_process(DWORD pid);
int wzsh_relay_start(const wchar_t *shm_name);
int wzsh_relay_kill(DWORD pid, int sig);
int wzsh_relay_killpg(DWORD pgid, int sig);
int wzsh_signal_session_process(DWORD pid, int sig);
void wzsh_relay_interrupt_to_program(DWORD pid);
int wzsh_signal_session_group(DWORD pgid, int sig);
void wzsh_hangup_stopped_children(void);

/* --- 強制終了された exec ラッパの後始末 (shim_follow.c) --- */
void wzsh_follow_wrapper(HANDLE wrapper, HANDLE child, DWORD job_key, int child_is_shell);
void wzsh_follow_drain(void);
void wzsh_notify_drain(void);
void wzsh_fifo_host_drain(void);
void wzsh_fifo_adopt_write_ends(void);
void wzsh_fifo_give_write_ends(wzsh_broker_req_hdr_t *hdr);

/* --- 起動先の種類 (shim_msys.c) --- */
typedef enum {
    WZSH_EXE_NATIVE = 0,
    WZSH_EXE_MSYS,                  /* MSYS / Cygwin 製 */
    WZSH_EXE_MSYS_LAUNCHER          /* 受け取った引数を MSYS 製へそのまま渡すネイティブ製の起動役 (scoop の shim など) */
} wzsh_exe_kind_t;
wzsh_exe_kind_t wzsh_classify_executable(const wchar_t *path);
int wzsh_msys_runtime_of(const wchar_t *path, char *dll, size_t cap);
int wzsh_find_scoop_target(const wchar_t *path, wchar_t *target, int cap);
int wzsh_find_msys_program(const wchar_t *path, wchar_t *real, size_t cap);

/* --- 長い作業場所からの起動 (shim_long_cwd.c) --- */
#define WZSH_CWD_ENV "WINZSH_CWD"
void wzsh_adopt_handoff_cwd(void);
wchar_t *wzsh_choose_spawn_cwd(wchar_t *out, size_t cap);
int wzsh_cwd_is_too_long(void);
int wzsh_refuse_long_cwd(void);
int wzsh_is_own_program(const wchar_t *app);
char **wzsh_wrap_for_long_cwd(const wchar_t *app, char *const argv[], wchar_t *env_exe, size_t cap, wzsh_env_extra_t *extra);
void wzsh_note_refused(const char *path, char *const argv[]);
int wzsh_was_refused(const char *path, char *const argv[]);
void wzsh_remember_own_image(void);
int wzsh_follow_scoop_shim(char *path, size_t cap);

/* --- setsid で始める独立したセッション (shim_session.c) --- */
#define WZSH_SESSION_OPTION "--winzsh-session"
typedef struct {
    uint64_t ignored_sigs;
    uint64_t owner;                 /* 待っている setsid のプロセスのハンドル。無ければ 0 */
    struct rlimit rlimits[RLIM_NLIMITS];
    const char *program;            /* 実行するプログラム。NULL なら、この zsh 自身が残りの引数で動く */
} wzsh_session_start_t;
int wzsh_session_take_option(int *argc, char **argv, wzsh_session_start_t *out);
void wzsh_session_adopt(const wzsh_session_start_t *start);
void wzsh_session_run_program(const wzsh_session_start_t *start, char **argv);
int wzsh_exit_code_to_byte(DWORD exit_code);
HANDLE wzsh_spawn_session(char *const argv[], DWORD *pid);
void wzsh_close_fds_while_waiting(int runs_shell);
#define WZSH_SESSION_TITLE L"winzsh-hidden-session "     /* 見えないコンソールの作成時のタイトルの先頭 */
enum { WZSH_SESSION_TITLE_CHARS = 64 };
int wzsh_session_has_hidden_console(void);
void wzsh_contain_programs(void);
void wzsh_session_broker_init(void);

/* --- 引数の /dev/fd/N (shim_fd_arg.c) --- */
int wzsh_translate_fd_arg(const char *arg, wzsh_exe_kind_t kind, int use_backslash, wchar_t **out);
void wzsh_note_fd_args(const wchar_t *wapp, char *const argv[]);
void wzsh_finish_fd_args(void);
void wzsh_remove_arg_copies(void);

/* --- 引数の /c/... (shim_drive_arg.c) --- */
int wzsh_is_drive_arg(const char *arg);

/* --- 起動時のコンソール (shim_console.c) --- */
int wzsh_console_attach(int headless);
void wzsh_console_init(int *argc, char **argv, int is_program);
void wzsh_console_release_descendants(void);

void wzsh_fd_init_stdio(void);
int wzsh_fd_has_console(void);
void wzsh_fd_release_console(void);
void wzsh_fd_rebind_console_after_fork(void);
void wzsh_close_parent_pending_fifos(DWORD child);
int wzsh_release_pending_fifo_by_path(const char *path);
int wzsh_is_win32_pid_alive(DWORD pid);
LONG64 wzsh_owner_id(void);
int wzsh_is_owner_alive(LONG64 id);
uint64_t wzsh_process_start_time(DWORD pid);
void wzsh_release_created_fifos(void);
void wzsh_release_orphaned_fifos(void);
int wzsh_unlink_fifo(const char *path);
#define WZSH_PROCSUBST_PREFIX "//./pipe/winzsh-proc-"
#define WZSH_FIFO_NOT_MINE (-2)
int wzsh_fifo_open_server(const char *path, int flags, int cloexec);
long wzsh_fifo_wanted_bytes(HANDLE server);
HANDLE wzsh_fd_get_handle(int fd);
void wzsh_fd_register(int fd, wzsh_fd_type_t type, int cloexec, int fl_flags);

BOOL wzsh_query_file_position(HANDLE h, LARGE_INTEGER *pos);

/* 追記の FD (shim_append.c) */
HANDLE wzsh_open_for_append(const wchar_t *path, int readable, DWORD disposition, DWORD attributes, HANDLE *writable);
int wzsh_is_writable_handle(HANDLE h);
void wzsh_append_release(int fd);
HANDLE wzsh_append_adopt(int fd);
void wzsh_append_give_to_msys(wzsh_broker_req_hdr_t *hdr);
void wzsh_append_give_to_shell(wzsh_broker_req_hdr_t *hdr, int is_self);

/* --- 合成デバイス (shim_device.c) --- */
#define WZSH_DEVICE_NOT_MINE (-2)
wzsh_fd_type_t wzsh_device_type(const char *path);
int wzsh_is_device_type(wzsh_fd_type_t type);
int wzsh_device_open(const char *path, int flags, int cloexec);
ssize_t wzsh_device_read(wzsh_fd_type_t type, void *buf, size_t count);
ssize_t wzsh_device_write(wzsh_fd_type_t type, size_t count);
HANDLE wzsh_device_feed_create(HANDLE *out_read);
void wzsh_device_feed_run(wzsh_fd_type_t type, HANDLE hWrite, HANDLE hChild);

/* --- クリップボード (shim_clipboard.c) --- */
int wzsh_is_clipboard_path(const char *path);
int wzsh_clipboard_open(const char *path, int flags, int cloexec);
int wzsh_clipboard_is_writer(int fd);
int wzsh_clipboard_has_writer(void);
HANDLE wzsh_clipboard_before_close(int fd);
void wzsh_clipboard_after_close(HANDLE hHelper);
wchar_t *wzsh_clipboard_make_arg(const char *path);
int wzsh_clipboard_has_args(void);
void wzsh_clipboard_finish_args(void);
HANDLE wzsh_spawn_helper(wchar_t *cmdline, HANDLE hIn, HANDLE hOut);

/* 補助プロセスの Job の識別子に立てるビット。残りの識別子は PID であり、このビットは立たない */
#define WZSH_HELPER_JOB_KEY 0x80000000UL

/* --- ソケット (shim_socket.c、shim_socket_client.c) --- */
int wzsh_socket_adopt(int fd);
short wzsh_socket_probe(HANDLE h, short events);
int wzsh_socket_wait_readable(int fd);
ssize_t wzsh_socket_read(int fd, void *buf, size_t count);
ssize_t wzsh_socket_write(int fd, const void *buf, size_t count);
ssize_t wzsh_socket_report_failure(DWORD err, int writing);
void wzsh_socket_on_close(int fd);
void wzsh_socket_close_all(void);

/* --- パイプの作成と、名前付きパイプの権限 (shim_pipe_open.c) --- */
enum {
    WZSH_PIPE_INHERIT = 1,          /* 両端を継承できるようにする */
    WZSH_PIPE_ASYNC_WRITER = 2      /* 書き込み側を非同期用に開き、読み手が閉じたことを読み取りの失敗で知れるようにする */
};
#define WZSH_PIPE_TOKEN_CHARS 33
int wzsh_create_pipe_pair(int flags, HANDLE *out_read, HANDLE *out_write);
SECURITY_DESCRIPTOR *wzsh_pipe_security(void);
HANDLE wzsh_create_named_pipe(const wchar_t *name, DWORD open_mode, DWORD pipe_mode, DWORD instances, DWORD quota, int inherit);
int wzsh_is_trusted_server(HANDLE pipe);
int wzsh_make_pipe_token(char out[WZSH_PIPE_TOKEN_CHARS]);
void wzsh_wait_poll_tick(unsigned idle);
uint64_t wzsh_monotonic_100ns(void);
void wzsh_wait_poll_tick_or(unsigned idle, HANDLE extra);

/* --- 中断できるパイプ書き込み (shim_pipe.c) --- */
#define WZSH_PIPE_UNIT 65536
ssize_t wzsh_pipe_write_once(int fd, HANDLE h, const void *buf, size_t count);
ssize_t wzsh_pipe_write(int fd, HANDLE h, const void *buf, size_t count);
void wzsh_interrupt_pipe_write(DWORD pid);
int wzsh_pipe_is_closing(HANDLE h);
int wzsh_has_ready_signal(void);
void wzsh_stdio_flush_before_fork(void);
int wzsh_memstream_close(FILE *fp, int *rc);
void wzsh_stdio_init_forked_child(void);
void wzsh_stdio_flush_at_exit(void);
void wzsh_exit_unflushed(int status) __attribute__((noreturn));

int wzsh_fcntl_lock(int fd, int cmd, const struct flock *fl);
void wzsh_lock_on_close(int fd);
void wzsh_lock_keep_for_exec(void);
void wzsh_lock_release_kept(void);

/* --- 擬似端末 (shim_pty.c) --- */
#define WZSH_PTY_NOT_MINE   (-2)
#define WZSH_CTTY_CONSOLE   0       /* 制御端末は Win32 コンソール */
#define WZSH_CTTY_NONE      (-1)    /* setsid() 直後で制御端末なし */
extern int g_ctty;                  /* 上記のいずれか、または擬似端末の id */
wzsh_pty_t *wzsh_pty_from_fd(int fd);
int wzsh_pty_index(const wzsh_pty_t *pty);
int wzsh_pty_open(const char *path, int flags);
HANDLE wzsh_pty_dup_slave_handle(int fd, int for_write);
void wzsh_pty_release_slaves_after_fork(void);
void wzsh_pty_init_forked_child(void);
void wzsh_pty_on_close(int fd);
void wzsh_pty_set_leader(wzsh_pty_t *pty);
void wzsh_pty_hang_up_owned_by(DWORD owner_pid);
int wzsh_pty_take_repeated_hangup(pid_t pid, int sig);
void wzsh_pty_adopt(void);
void wzsh_pty_hand_over(void);
ssize_t wzsh_pty_master_read(int fd, void *buf, size_t count);
ssize_t wzsh_pty_master_write(int fd, const void *buf, size_t count);
ssize_t wzsh_pty_slave_read(int fd, void *buf, size_t count);
ssize_t wzsh_pty_slave_write(int fd, const void *buf, size_t count);
int wzsh_pty_readable(int fd);
int wzsh_pty_is_closing(int fd);
void wzsh_pty_discard_input(int fd);
void wzsh_default_termios(struct termios *tio);

/* --- 主スタック (shim_stack.c) --- */
int wzsh_stack_commit_all(void);
void wzsh_stack_release_unused(void);

/* --- 資源制限と優先度 (shim_limit.c) --- */
#define STATUS_QUOTA_EXCEEDED_CODE 0xC0000044U  /* Job の CPU 時間の上限による終了コード */
int wzsh_job_set_limits(HANDLE job, DWORD keep_flags, uint64_t cpu_ticks, uint64_t memory);
int wzsh_limits_watching_cpu(void);
void wzsh_limits_poll_cpu(void);
void wzsh_limits_on_xcpu_action(void);
void wzsh_limits_init_forked_child(void);
void wzsh_limits_fill_spawn(wzsh_broker_req_hdr_t *hdr, int is_self);
void wzsh_limits_export(wzsh_proc_slot_t *slot);
void wzsh_limits_adopt(const wzsh_proc_slot_t *slot);
int wzsh_limits_are_inescapable(void);
int wzsh_limits_wait_child(HANDLE child, HANDLE job, uint64_t limit);
void wzsh_priority_init(void);
void wzsh_priority_boost(int on);

int wzsh_signal_is_overridden(int sig);
void wzsh_signal_reset_caught(void);
void wzsh_signal_init_process(void);
void wzsh_signal_reset_after_fork(void);
int wzsh_check_signals(void);
uint64_t wzsh_take_handled_signals(void);
void wzsh_post_signal_to_self(int sig);
void wzsh_reap_direct_children_nonblocking(void);
int wzsh_is_reaped_child(DWORD pid);
int wzsh_stop_for_terminal(int sig);
int wzsh_send_terminal_key_signal(void);

ssize_t wzsh_console_read(int fd, void *buf, size_t count);
ssize_t wzsh_console_write(int fd, const void *buf, size_t count);
ssize_t wzsh_conout_write(HANDLE out, const char *data, size_t len);
int wzsh_console_input_ready(HANDLE hConIn);
void wzsh_console_discard_input(void);
void wzsh_console_return_input(void);
void wzsh_console_prepare_for_program(int is_shell);
void wzsh_console_reassert_modes(void);
void wzsh_console_reset_after_child(void);
void wzsh_console_use_utf8_pages(void);
int wzsh_console_is_terminating(void);
LONG wzsh_console_wait_ctrl_handler(void);
int wzsh_console_was_interrupted(LONG since);
void wzsh_console_begin_read(void);
void wzsh_console_watch_modes(void);
void wzsh_console_end_read(void);
int wzsh_console_forget_ctrl_handler(void);
void wzsh_fd_drop_console(void);
BOOL wzsh_read_console_nowait(HANDLE h, INPUT_RECORD *buf, DWORD len, DWORD *got);
int wzsh_is_character_event(const INPUT_RECORD *ir);
int wzsh_is_nul_key(const KEY_EVENT_RECORD *key);
int wzsh_has_foreground_child(void);
int wzsh_is_part_of_foreground_job(void);

/* --- カノニカルモードの行規律 (shim_lineedit.c) --- */
size_t wzsh_encode_utf8(uint32_t cp, char out[4]);
int wzsh_lineedit_ready(void);
void wzsh_lineedit_pump(HANDLE hIn, const struct termios *tio);
void wzsh_lineedit_feed(HANDLE hIn, const struct termios *tio, uint32_t cp, int shown);
ssize_t wzsh_lineedit_take(void *buf, size_t count);
size_t wzsh_lineedit_readable(void);
void wzsh_lineedit_discard(void);
void wzsh_lineedit_release(void (*sink)(unsigned char));
void wzsh_lineedit_return_input(void);
void wzsh_term_init(int starts_session);
void wzsh_term_restore(void);

/* --- 追跡ログ (shim_trace.c)。無効のときの負担は変数 1 個の確認だけである --- */
extern int g_trace_enabled;
#define WZSH_TRACE(...) do { if (__builtin_expect(g_trace_enabled, 0)) wzsh_trace(__VA_ARGS__); } while (0)
void wzsh_trace_init(void);
void wzsh_trace(const char *event, const char *fmt, ...);
void wzsh_trace_open(const char *path, int flags, int fd);
void wzsh_trace_read_head(const wchar_t *wpath);
void wzsh_trace_exec(const char *path, char *const argv[]);
void wzsh_trace_wait(pid_t pid, int status);
const char *wzsh_trace_signal_name(int sig);

#endif /* WINZSH_INTERNAL_H */
