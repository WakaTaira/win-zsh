/*
 * shim_console.c - 起動時のコンソール割り当てと --headless
 *
 * zsh.exe はマニフェスト (win32/res/zsh.manifest) で、親にコンソールが無いときの自動割り当てを止めている。
 * main() より前にウィンドウが作られるのを防ぎ、割り当て方を自分で選ぶためである。
 * Windows 11 24H2 より前の OS は宣言を無視し、従来どおり起動時にウィンドウを作る。
 */
#include "winzsh_internal.h"

/* AllocConsoleWithOptions の引数。SDK の版によって宣言が無いため、ここで定義する */
typedef struct {
    int mode;
    BOOL use_show_window;
    WORD show_window;
} alloc_console_options_t;

#define ALLOC_MODE_DEFAULT   0      /* 起動元の指定に従う (通常はウィンドウを作る) */
#define ALLOC_MODE_NO_WINDOW 2

typedef HRESULT (WINAPI *PFN_AllocConsoleWithOptions)(alloc_console_options_t *options, int *result);

static HANDLE s_lifetime_job = NULL;

/*
 * OS が標準ハンドル欄に置いたコンソールハンドルを継承可能にする。
 * OS はこの値を記憶して FreeConsole で閉じる。fork 先に同じハンドルが無いと、
 * 同じ値を再利用した無関係なハンドルが閉じられてしまう。
 */
static void make_std_handles_inheritable(void) {
    static const DWORD ids[] = { STD_INPUT_HANDLE, STD_OUTPUT_HANDLE, STD_ERROR_HANDLE };
    for (size_t i = 0; i < sizeof(ids) / sizeof(ids[0]); i++) {
        HANDLE h = GetStdHandle(ids[i]);
        if (h && h != INVALID_HANDLE_VALUE) SetHandleInformation(h, HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT);
    }
}

/*
 * コンソールが無ければ割り当てる。新しく割り当てた場合だけ 1 を返す。
 * 起動元がコンソール無しを指定すると、割り当てるのは Broker だけになる。その中で動く外部プログラムの出力も UTF-8 と
 * なるよう、コードページは、zsh のセッションを始めるときではなく、ここで決める。
 */
int wzsh_console_attach(int headless) {
    DWORD pid;
    if (GetConsoleProcessList(&pid, 1) != 0) return 0;
    PFN_AllocConsoleWithOptions alloc = (PFN_AllocConsoleWithOptions)(void *)GetProcAddress(
        GetModuleHandleW(L"kernelbase.dll"), "AllocConsoleWithOptions");
    if (!alloc) return 0;
    alloc_console_options_t options = { headless ? ALLOC_MODE_NO_WINDOW : ALLOC_MODE_DEFAULT, FALSE, 0 };
    if (FAILED(alloc(&options, NULL)) || GetConsoleProcessList(&pid, 1) == 0) return 0;
    make_std_handles_inheritable();
    wzsh_console_use_utf8_pages();
    return 1;
}

/* 見えないコンソールからの入力は永久に届かないため、指定の無い標準入力を NUL にして EOF を返させる */
static void use_null_stdin(void) {
    intptr_t osf = _get_osfhandle(0);
    if (osf != -1 && osf != -2 && osf != 0) return;
    int fd = _open("NUL", _O_RDONLY | _O_BINARY);
    if (fd < 0) return;
    if (fd != 0) {
        _dup2(fd, 0);
        _close(fd);
    }
    SetStdHandle(STD_INPUT_HANDLE, (HANDLE)_get_osfhandle(0));
}

static BOOL set_kill_on_close(HANDLE job, BOOL enabled) {
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION info;
    ZeroMemory(&info, sizeof(info));
    info.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_BREAKAWAY_OK;
    if (enabled) info.BasicLimitInformation.LimitFlags |= JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    return SetInformationJobObject(job, JobObjectExtendedLimitInformation, &info, sizeof(info));
}

/*
 * 自身と子孫を 1 つの Job に入れる。ハンドルは自身だけが非継承で持つため、
 * 自身が強制終了されると Job が閉じ、子孫も終了する。
 */
static void tie_descendants_to_self(void) {
    HANDLE job = CreateJobObjectW(NULL, NULL);
    if (!job) return;
    if (set_kill_on_close(job, TRUE) && AssignProcessToJobObject(job, GetCurrentProcess())) {
        s_lifetime_job = job;
    } else {
        CloseHandle(job);
    }
}

/* 通常の終了では、バックグラウンドに残したジョブを道連れにしない。fork した子では何もしない */
void wzsh_console_release_descendants(void) {
    if (s_lifetime_job && !g_is_forked_child) set_kill_on_close(s_lifetime_job, FALSE);
}

/* 先頭の引数が --headless であれば取り除き、1 を返す */
static int take_headless_option(int *argc, char **argv) {
    if (*argc < 2 || strcmp(argv[1], "--headless") != 0) return 0;
    for (int i = 1; i < *argc; i++) argv[i] = argv[i + 1];
    (*argc)--;
    return 1;
}

/*
 * 端末に打鍵できる人がいないか。CREATE_NO_WINDOW で起動されたプロセスには、画面の無いコンソールが付く。
 * 起動元は標準入力からコマンドを送るため、対話モードの zsh が端末から読もうとすると、いつまでも進まない。
 * ConPTY の端末ではウィンドウが NULL にならないが、古い Windows では異なりうるため、入出力の行き先も確かめる。
 */
int wzsh_console_is_unattended(void) {
    return g_fd_meta[0].type != WZSH_FD_CONSOLE_IN && g_fd_meta[1].type != WZSH_FD_CONSOLE_OUT && !GetConsoleWindow();
}

/*
 * 起動時のコンソールを用意する。標準入出力の登録と Broker の起動より前に呼ぶこと。
 * is_program が真なら、argv は setsid で実行する別のプログラムのものであり、--headless を読み取らない。
 */
void wzsh_console_init(int *argc, char **argv, int is_program) {
    int headless = !is_program && take_headless_option(argc, argv);
    int allocated = wzsh_console_attach(headless);
    if (!headless) return;
    if (allocated) use_null_stdin();
    tie_descendants_to_self();
}
