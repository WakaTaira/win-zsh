/*
 * shim_stack.c - 主スタックのコミット量の管理
 *
 * リンカ指定で 8MB 全域をコミットさせると、OS が DLL の並列読み込みに使う作業スレッドにも
 * 同じ指定が及び、使われない 8MB が 2 本分、fork した子にまで複製される。
 * そのため実行ファイルの指定は予約だけにとどめ、zsh 本体が動く主スタックだけを起動時に自分でコミットする。
 */
#include "winzsh_internal.h"

/* x64 の TEB のうち、公開ヘッダに無い DeallocationStack (スタック予約域の下端) の位置 */
#define TEB_DEALLOCATION_STACK 0x1478
/* exec ラッパが終了処理までに使う分として残す量 */
#define WRAPPER_STACK_KEEP (512 * 1024)

/* ヘッダの NtCurrentTeb() は最適化時に誤った範囲外警告を出すため、同じ命令を直接書く */
static char *current_teb(void) {
    char *teb;
    __asm__("movq %%gs:0x30, %0" : "=r"(teb));
    return teb;
}

static char *stack_bottom(void) {
    return *(char **)(void *)(current_teb() + TEB_DEALLOCATION_STACK);
}

/*
 * 主スタックの予約域を全てコミットし、ガードページを外す。
 * fork した子でも深い再帰が自動伸長に頼らず動くようにするためである。
 */
int wzsh_stack_commit_all(void) {
    NT_TIB *tib = (NT_TIB *)(void *)current_teb();
    char *bottom = stack_bottom();
    char *limit = (char *)tib->StackLimit;
    if (limit <= bottom) return 0;
    if (!VirtualAlloc(bottom, (SIZE_T)(limit - bottom), MEM_COMMIT, PAGE_READWRITE)) return -1;
    DWORD old;
    if (!VirtualProtect(bottom, (SIZE_T)(limit - bottom), PAGE_READWRITE, &old)) return -1;
    tib->StackLimit = bottom;
    return 0;
}

/* 外部プログラムの終了を待つだけになったプロセスの、もう使わないスタックを返却する */
void wzsh_stack_release_unused(void) {
    char *bottom = stack_bottom();
    uintptr_t keep = ((uintptr_t)__builtin_frame_address(0) - WRAPPER_STACK_KEEP) & ~(uintptr_t)0xFFFF;
    if (keep > (uintptr_t)bottom) VirtualFree(bottom, (SIZE_T)(keep - (uintptr_t)bottom), MEM_DECOMMIT);
}
