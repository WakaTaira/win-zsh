/*
 * shim_clone.c - 写し取ったプロセスに残る ntdll のロックの後始末
 *
 * Windows Server 2022 (Build 20348) などの RtlCloneUserProcess は、子の中で RtlpProtectedPoliciesSRWLock を
 * 「確保済み」にしたまま戻る。放置すると、その子がもう一度 fork したときに同じロックを待ち続ける。
 * ロックは公開されていないため、これを使う公開関数の命令から位置を求める。
 * 新しい Windows では子の中で解放済みになっており、何もしない。
 */
#include "winzsh_internal.h"
#include <string.h>

#define SRWLOCK_HELD_WITHOUT_WAITERS ((PVOID)1)
#define SEARCH_BYTES 128
#define LEA_BYTES 7
#define CALL_BYTES 5

static SRWLOCK *g_policies_lock;

/* RIP 相対の 32 ビット変位が指すアドレスを返す。next は次の命令の先頭 */
static const BYTE *relative_target(const BYTE *displacement, const BYTE *next) {
    INT32 offset;
    memcpy(&offset, displacement, sizeof(offset));
    return next + offset;
}

/* function の先頭付近から「lea rcx, ロック; call acquire」を探し、ロックのアドレスを返す */
static SRWLOCK *find_lock_argument(const BYTE *function, const BYTE *acquire) {
    static const BYTE lea_rcx[] = {0x48, 0x8D, 0x0D};
    if (!function || !acquire) return NULL;
    for (const BYTE *p = function; p < function + SEARCH_BYTES; p++) {
        const BYTE *call = p + LEA_BYTES;
        if (memcmp(p, lea_rcx, sizeof(lea_rcx)) != 0 || call[0] != 0xE8) continue;
        if (relative_target(call + 1, call + CALL_BYTES) != acquire) continue;
        return (SRWLOCK *)relative_target(p + sizeof(lea_rcx), call);
    }
    return NULL;
}

static const BYTE *ntdll_function(HMODULE ntdll, const char *name) {
    return (const BYTE *)(void *)GetProcAddress(ntdll, name);
}

/* 参照用と設定用の 2 つの関数が同じロックを指すときだけ採用する */
void wzsh_clone_find_stale_lock(HMODULE ntdll) {
    SRWLOCK *reader = find_lock_argument(ntdll_function(ntdll, "RtlQueryProtectedPolicy"),
                                         ntdll_function(ntdll, "RtlAcquireSRWLockShared"));
    SRWLOCK *writer = find_lock_argument(ntdll_function(ntdll, "RtlSetProtectedPolicy"),
                                         ntdll_function(ntdll, "RtlAcquireSRWLockExclusive"));
    g_policies_lock = reader == writer ? reader : NULL;
}

/* 写し取られた直後の子で呼ぶ。この時点で子のスレッドは 1 つだけで、残っている確保の持ち主はいない */
void wzsh_clone_release_stale_lock(void) {
    if (g_policies_lock && g_policies_lock->Ptr == SRWLOCK_HELD_WITHOUT_WAITERS) {
        ReleaseSRWLockExclusive(g_policies_lock);
    }
}
