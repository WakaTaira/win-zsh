/*
 * test_cleanup_on_interrupt.c - Ctrl-C を受けてから後始末をする、小さなネイティブプログラム
 *
 * 使う CPU が少なく、起動の途中のプログラムと見分けにくい。後始末の前に終わらされないことを確かめるために使う。
 */
#include <windows.h>

/* 起動を軽くするため、標準入出力のライブラリは使わない */
static void say(const char *text) {
    DWORD written;
    WriteFile(GetStdHandle(STD_OUTPUT_HANDLE), text, (DWORD)lstrlenA(text), &written, NULL);
}

static BOOL WINAPI clean_up(DWORD ctrl_type) {
    (void)ctrl_type;
    Sleep(300);
    say("CLEANED\n");
    ExitProcess(7);
}

int main(void) {
    SetConsoleCtrlHandler(clean_up, TRUE);
    say("READY\n");
    Sleep(20000);
    return 0;
}
