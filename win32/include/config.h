/*
 * config.h - Windows ネイティブ版 zsh (x86_64-pc-winnt) 構成定義
 */
#ifndef WINZSH_CONFIG_H
#define WINZSH_CONFIG_H

#define OSTYPE "winnt"
#define MACHTYPE "x86_64"
#define VENDOR "pc"

/* 64-bit LLP64 型定義 (Windows x64 では long=32bit, long long=64bit) */
#define ZSH_64_BIT_TYPE long long
#define ZSH_64_BIT_UTYPE unsigned long long
#define ZLONG_IS_LONG_LONG 1
#define PRINTF_HAS_LLD 1
#define OFF_T_IS_64_BIT 1
#define INO_T_IS_64_BIT 1

/* シェル基本パス・既定値設定 (wzsh_path_to_win32 により実行ファイル基準へ仮想解決) */
#define DEFAULT_PATH wzsh_default_path()
#define DEFAULT_READNULLCMD "more"
#define DEFAULT_HISTSIZE 1000
#define DEFAULT_FCEDIT "vi"
#define DEFAULT_TMPPREFIX "/tmp/zsh"
#define GLOBAL_ZSHENV "/etc/zshenv"
#define GLOBAL_ZSHRC "/etc/zshrc"
#define GLOBAL_ZPROFILE "/etc/zprofile"
#define GLOBAL_ZLOGIN "/etc/zlogin"
#define GLOBAL_ZLOGOUT "/etc/zlogout"

/* 言語・マルチバイト・Unicode 設定 */
#define MULTIBYTE_SUPPORT 1
#define CONFIG_LOCALE 1
#define HAVE_SETLOCALE 1
#define HAVE_NL_LANGINFO 1
#define HAVE_LANGINFO_H 1
#define HAVE_WCHAR_H 1
#define HAVE_WCTOMB 1
#define HAVE_MBRTOWC 1
#define HAVE_WCRTOMB 1
#define HAVE_ISWBLANK 1
#define HAVE_ISBLANK 1
#define ZSH_NO_XOPEN 1

/* コンパイラ・メモリ特性 */
#define PROTOTYPES 1
#define HAVE_STDARG_H 1
#define HAVE_STDDEF_H 1
#define HAVE_STDINT_H 1
#define HAVE_STDLIB_H 1
#define HAVE_LIMITS_H 1
#define HAVE_ERRNO_H 1
#define HAVE_LOCALE_H 1
#define HAVE_DIRENT_H 1
#define HAVE_UNISTD_H 1
#define HAVE_FCNTL_H 1
#define HAVE_ALLOCA 1
#define HAVE_VARIABLE_LENGTH_ARRAYS 1
#define USE_STACK_ALLOCATION 1
#define HAVE_UNION_INIT 1
#define MAX_FUNCTION_DEPTH 1000
/* rzsh のように r で始まる名前で起動したら、制限付きモードにする (configure の既定) */
#define RESTRICTED_R 1

/* struct rusage の項目。値を求められないものは、使っていない Linux と同じく 0 になる */
#define HAVE_STRUCT_RUSAGE_RU_MAXRSS 1
#define HAVE_STRUCT_RUSAGE_RU_IXRSS 1
#define HAVE_STRUCT_RUSAGE_RU_IDRSS 1
#define HAVE_STRUCT_RUSAGE_RU_ISRSS 1
#define HAVE_STRUCT_RUSAGE_RU_MINFLT 1
#define HAVE_STRUCT_RUSAGE_RU_MAJFLT 1
#define HAVE_STRUCT_RUSAGE_RU_NSWAP 1
#define HAVE_STRUCT_RUSAGE_RU_INBLOCK 1
#define HAVE_STRUCT_RUSAGE_RU_OUBLOCK 1
#define HAVE_STRUCT_RUSAGE_RU_MSGSND 1
#define HAVE_STRUCT_RUSAGE_RU_MSGRCV 1
#define HAVE_STRUCT_RUSAGE_RU_NSIGNALS 1
#define HAVE_STRUCT_RUSAGE_RU_NVCSW 1
#define HAVE_STRUCT_RUSAGE_RU_NIVCSW 1

/* POSIX シャドウヘッダ有効化 */
#define HAVE_SYS_TYPES_H 1
#define HAVE_SYS_WAIT_H 1
#define HAVE_SYS_SELECT_H 1
#define HAVE_SYS_RESOURCE_H 1
#define HAVE_SYS_TIMES_H 1
#define HAVE_SYS_UTSNAME_H 1
#define HAVE_SYS_PARAM_H 1
#define HAVE_SYS_MMAN_H 1
#define HAVE_TERMIOS_H 1
#define HAVE_PWD_H 1
#define HAVE_GRP_H 1
#define HAVE_POLL_H 1
#define HAVE_DLFCN_H 1
#define HAVE_TERMCAP_H 1
#define GWINSZ_IN_SYS_IOCTL 1
#define IOCTL_IN_SYS_IOCTL 1

/* プロセス・ジョブ制御・シグナル機能 */
#define POSIX_SIGNALS 1
#define JOB_CONTROL 1
#define USE_SUSPENDED 1
#define GETPGRP_VOID 1
#define HAVE_SETPGID 1
#define HAVE_SETPGRP 1
#define HAVE_SETSID 1
#define HAVE_KILLPG 1
#define HAVE_WAITPID 1
#define HAVE_WAIT3 1
#define HAVE_TCSETPGRP 1
#define HAVE_TCGETATTR 1
#define HAVE_GETRLIMIT 1
#define HAVE_NICE 1
#define USE_DEV_PTMX 1
#define HAVE_POSIX_OPENPT 1
#define HAVE_RLIMIT_RSS 1
#define HAVE_RLIMIT_NPROC 1
#define HAVE_RLIMIT_NOFILE 1
#define HAVE_RLIMIT_MEMLOCK 1
#define HAVE_RLIMIT_AS 1
#define HAVE_GETRUSAGE 1
#define RLIM_T_IS_UNSIGNED 1
#define RLIM_T_IS_LONG_LONG 1

/* プロセス置換 <(...) / >(...) を Windows Named Pipe FIFO で実現 */
#define HAVE_FIFOS 1
#define HAVE_MKFIFO 1

/* ファイルシステム・環境変数・時刻・文字列関数 */
#define HAVE_LSTAT 1
#define HAVE_FSTAT 1
#define HAVE_READLINK 1
/*
 * HAVE_SYMLINK と HAVE_LINK は定義しない。どちらも、履歴ファイルのロックの作り方だけを決める。
 * シンボリックリンクを作るには開発者モードか管理者権限が要り、無ければ履歴が保存されない。
 * ハードリンクは、FAT や一部のネットワーク上のフォルダで作れない。無ければ O_EXCL でファイルを作る方法になる。
 */
#define HAVE_FTRUNCATE 1
#define HAVE_FCHMOD 1
#define HAVE_FCHOWN 1
#define HAVE_LCHOWN 1
#define HAVE_FCHDIR 1
#define HAVE_GETCWD 1
#define USE_GETCWD 1
#define GETCWD_CALLS_MALLOC 1
#define HAVE_REALPATH 1
#define REALPATH_ACCEPTS_NULL 1
#define HAVE_MKSTEMP 1
#define HAVE_OPEN_MEMSTREAM 1
/* HAVE__MKTEMP は無効化し、仮想パス対応の wzsh_mktemp (mktemp) を使用する */
#define HAVE_PATHCONF 1
#define HAVE_SYSCONF 1
#define USE_LSEEK 1

#define HAVE_STRUCT_STAT_ST_ATIM_TV_NSEC 1
#define HAVE_STRUCT_STAT_ST_MTIM_TV_NSEC 1
#define HAVE_STRUCT_STAT_ST_CTIM_TV_NSEC 1
#define HAVE_STRUCT_DIRENT_D_INO 1
#define HAVE_STRUCT_TIMESPEC 1
#define HAVE_STRUCT_TIMEZONE 1

#define HAVE_GETTIMEOFDAY 1
#define HAVE_CLOCK_GETTIME 1
#define HAVE_NANOSLEEP 1
#define HAVE_DIFFTIME 1
#define HAVE_STRFTIME 1
#define HAVE_STRPTIME 1
#define HAVE_MKTIME 1
#define HAVE_TIMELOCAL 1

#define HAVE_PUTENV 1
#define HAVE_SETENV 1
#define HAVE_UNSETENV 1
#define HAVE_GETENV 1

#define HAVE_MEMCPY 1
#define HAVE_MEMMOVE 1
#define HAVE_STRERROR 1
#define HAVE_STRSTR 1
#define HAVE_STRTOUL 1
#define HAVE_ISINF 1
#define HAVE_ISNAN 1
#define HAVE_LOG2 1
#define HAVE_SCALBN 1
#define HAVE_TGAMMA 1
#define HAVE_ERAND48 1
#define HAVE_GETRANDOM 1

/* ユーザー・グループ・ホスト情報 */
#define HAVE_GETLOGIN 1
#define HAVE_GETPWUID 1
#define HAVE_GETPWNAM 1
#define HAVE_GETPWENT 1
#define HAVE_GETGRGID 1
#define HAVE_GETGRNAM 1
#define HAVE_SETUID 1
#define HAVE_SETEUID 1
#define HAVE_SETREUID 1
#define HAVE_SETRESUID 1
#define HAVE_SETGID 1
#define HAVE_SETEGID 1
#define HAVE_SETREGID 1
#define HAVE_SETRESGID 1
#define HAVE_GETHOSTNAME 1
#define HAVE_UTMPX_H 1
#define HAVE_STRUCT_UTMPX 1
#define HAVE_STRUCT_UTMPX_UT_XTIME 1
#define HAVE_STRUCT_UTMPX_UT_HOST 1
#define HAVE_SETUTXENT 1
#define HAVE_GETUTXENT 1
#define HAVE_ENDUTXENT 1
#define HAVE_UNAME 1

/* I/O 多重化・メモリマップ・動的ロード */
#define HAVE_SELECT 1
#define HAVE_POLL 1
#define HAVE_MMAP 1
#define HAVE_MUNMAP 1
#define HAVE_MSYNC 1
#define HAVE_DLOPEN 1
#define HAVE_DLSYM 1
#define HAVE_DLCLOSE 1
#define HAVE_DLERROR 1
#define DL_EXT "dll"

/* 内蔵 xterm-256color Terminfo / Termcap */
#define HAVE_TGETENT 1
#define TGETENT_ACCEPTS_NULL 1
#define TGETENT_SUCCESS 1
#define ZSH_HAVE_CURSES_H 1
#define ZSH_HAVE_TERM_H 1
#define HAVE_TIGETFLAG 1
#define HAVE_TIGETNUM 1
#define HAVE_TIGETSTR 1
#define HAVE_SETUPTERM 1
#define HAVE_BOOLCODES 1
#define HAVE_NUMCODES 1
#define HAVE_STRCODES 1
#define HAVE_BOOLNAMES 1
#define HAVE_NUMNAMES 1
#define HAVE_STRNAMES 1

/* POSIX 正規表現 (内蔵エンジン) */
#define HAVE_REGCOMP 1
#define HAVE_REGEXEC 1
#define HAVE_REGERROR 1
#define HAVE_REGFREE 1

/* ネットワーク (Winsock2 ブリッジ) */
#define HAVE_HTONS 1
#define HAVE_NTOHS 1
#define HAVE_INET_NTOP 1
#define HAVE_INET_PTON 1
#define HAVE_INET_ATON 1
#define HAVE_GETHOSTBYNAME2 1
#define HAVE_STRUCT_SOCKADDR_IN6_SIN6_SCOPE_ID 1
#define ZSOCKLEN_T int

#endif /* WINZSH_CONFIG_H */
