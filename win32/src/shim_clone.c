/*
 * shim_clone.c - 写し取ったプロセスに残る ntdll のロックの後始末
 *
 * Windows Server 2022 (Build 20348) などの RtlCloneUserProcess は、次の 2 つのロックを「確保済み」にしたまま
 * 子を始める。放置すると、その子がもう一度 fork したときに同じロックを待ち続ける。
 *
 *   RtlpProtectedPoliciesSRWLock   RtlQueryProtectedPolicy などが使うロック
 *   LdrpMrdataLock                 DLL の読み込みなどが使うロック。RtlCloneUserProcess の下請けの関数が扱う
 *
 * どちらも公開されていないため、これらを使う関数の命令から位置を求める。見つからなければ何もしない。
 * 新しい Windows では子の中で解放済みになっており、やはり何もしない。
 */
#include "winzsh_internal.h"
#include <string.h>

#define SRWLOCK_HELD_WITHOUT_WAITERS ((PVOID)1)

#define OP_CALL 0xE8
#define OP_JMP  0xE9
#define BRANCH_BYTES 5          /* call / jmp と 32 ビット変位 */
#define LEA_BYTES 7             /* lea rcx, [rip + 変位] */
#define STORE_BYTES 11          /* mov qword ptr [rip + 変位], 即値 */

#define EXPORT_SEARCH_BYTES 128 /* 公開関数の先頭から、ロックを取る命令を探す範囲 */
#define CLONE_SEARCH_BYTES 640  /* RtlCloneUserProcess の大きさ */
#define HELPER_BYTES 64         /* 下請けの関数の大きさ */

static SRWLOCK *g_policies_lock;
static SRWLOCK *g_mrdata_lock;

/* RIP 相対の 32 ビット変位が指すアドレスを返す。next は次の命令の先頭 */
static const BYTE *relative_target(const BYTE *displacement, const BYTE *next) {
    INT32 offset;
    memcpy(&offset, displacement, sizeof(offset));
    return next + offset;
}

/* code から size バイトの範囲で「lea rcx, ロック」と「callee への call か jmp」の並びを探し、ロックのアドレスを返す */
static SRWLOCK *find_lock_argument(const BYTE *code, size_t size, BYTE branch, const BYTE *callee) {
    static const BYTE lea_rcx[] = {0x48, 0x8D, 0x0D};
    if (!code || !callee) return NULL;
    for (const BYTE *p = code; p + LEA_BYTES + BRANCH_BYTES <= code + size; p++) {
        const BYTE *next = p + LEA_BYTES;
        if (memcmp(p, lea_rcx, sizeof(lea_rcx)) != 0 || next[0] != branch) continue;
        if (relative_target(next + 1, next + BRANCH_BYTES) != callee) continue;
        return (SRWLOCK *)relative_target(p + sizeof(lea_rcx), next);
    }
    return NULL;
}

/* code から size バイトの範囲で、lock を「確保済み」に書き換える命令があるか調べる */
static int marks_as_held(const BYTE *code, size_t size, const SRWLOCK *lock) {
    static const BYTE store[] = {0x48, 0xC7, 0x05};
    static const BYTE one[] = {1, 0, 0, 0};
    for (const BYTE *p = code; p + STORE_BYTES <= code + size; p++) {
        if (memcmp(p, store, sizeof(store)) != 0 || memcmp(p + STORE_BYTES - sizeof(one), one, sizeof(one)) != 0) continue;
        if (relative_target(p + sizeof(store), p + STORE_BYTES) == (const BYTE *)lock) return 1;
    }
    return 0;
}

static const BYTE *ntdll_function(HMODULE ntdll, const char *name) {
    return (const BYTE *)(void *)GetProcAddress(ntdll, name);
}

/* 参照用と設定用の 2 つの公開関数が同じロックを指すときだけ採用する */
static SRWLOCK *find_policies_lock(HMODULE ntdll) {
    SRWLOCK *reader = find_lock_argument(ntdll_function(ntdll, "RtlQueryProtectedPolicy"), EXPORT_SEARCH_BYTES, OP_CALL,
                                         ntdll_function(ntdll, "RtlAcquireSRWLockShared"));
    SRWLOCK *writer = find_lock_argument(ntdll_function(ntdll, "RtlSetProtectedPolicy"), EXPORT_SEARCH_BYTES, OP_CALL,
                                         ntdll_function(ntdll, "RtlAcquireSRWLockExclusive"));
    return reader == writer ? reader : NULL;
}

/* helper が、1 つのロックの確保・解放・「確保済み」の書き込みだけを受け持つ関数であれば、そのロックを返す */
static SRWLOCK *lock_of_helper(HMODULE ntdll, const BYTE *helper) {
    SRWLOCK *acquired = find_lock_argument(helper, HELPER_BYTES, OP_JMP, ntdll_function(ntdll, "RtlAcquireSRWLockExclusive"));
    SRWLOCK *released = find_lock_argument(helper, HELPER_BYTES, OP_JMP, ntdll_function(ntdll, "RtlReleaseSRWLockExclusive"));
    return acquired && acquired == released && marks_as_held(helper, HELPER_BYTES, acquired) ? acquired : NULL;
}

/* address から HELPER_BYTES が、ntdll の実行できる領域に収まっているか調べる */
static int is_code(HMODULE ntdll, const BYTE *address) {
    MEMORY_BASIC_INFORMATION info;
    if (!VirtualQuery(address, &info, sizeof(info)) || info.AllocationBase != (PVOID)ntdll) return 0;
    if (info.State != MEM_COMMIT || !(info.Protect & (PAGE_EXECUTE_READ | PAGE_EXECUTE_WRITECOPY))) return 0;
    return address + HELPER_BYTES <= (const BYTE *)info.BaseAddress + info.RegionSize;
}

/* RtlCloneUserProcess が呼ぶ関数を順に調べる。命令の途中を call と読み違えることもあるため、行き先を確かめてから読む */
static SRWLOCK *find_mrdata_lock(HMODULE ntdll) {
    const BYTE *clone = ntdll_function(ntdll, "RtlCloneUserProcess");
    if (!clone) return NULL;
    for (const BYTE *p = clone; p < clone + CLONE_SEARCH_BYTES; p++) {
        if (*p != OP_CALL) continue;
        const BYTE *helper = relative_target(p + 1, p + BRANCH_BYTES);
        SRWLOCK *lock = is_code(ntdll, helper) ? lock_of_helper(ntdll, helper) : NULL;
        if (lock) return lock;
    }
    return NULL;
}

void wzsh_clone_find_stale_locks(HMODULE ntdll) {
    g_policies_lock = find_policies_lock(ntdll);
    g_mrdata_lock = find_mrdata_lock(ntdll);
}

static void release_if_held(SRWLOCK *lock) {
    if (lock && lock->Ptr == SRWLOCK_HELD_WITHOUT_WAITERS) ReleaseSRWLockExclusive(lock);
}

/* 写し取られた直後の子で呼ぶ。この時点で子のスレッドは 1 つだけで、残っている確保の持ち主はいない */
void wzsh_clone_release_stale_locks(void) {
    release_if_held(g_mrdata_lock);
    release_if_held(g_policies_lock);
}
