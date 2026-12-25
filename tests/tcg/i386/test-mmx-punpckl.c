/*
 * The MMX forms of PUNPCKLBW, PUNPCKLWD and PUNPCKLDQ read 32 bits from
 * memory, all other packs and unpacks read 64: the former must work on the
 * last four bytes before an unmapped page, the latter must fault there.
 */
#include <setjmp.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

static sigjmp_buf jmp_env;

static void segv_handler(int sig)
{
    siglongjmp(jmp_env, 1);
}

#define TEST(insn, faults, expected)                                    \
    do {                                                                \
        uint64_t dst = 0x8877665544332211ULL;                           \
        int fault = sigsetjmp(jmp_env, 1);                              \
                                                                        \
        if (!fault) {                                                   \
            asm volatile("movq %0, %%mm0\n"                             \
                         insn " %1, %%mm0\n"                            \
                         "movq %%mm0, %0\n"                             \
                         : "+m" (dst)                                   \
                         : "m" (*(const uint32_t *)src)                 \
                         : "mm0");                                      \
        }                                                               \
        asm volatile("emms");                                           \
        if (fault != (faults) || (!fault && dst != (expected))) {       \
            printf(insn ": fault %d, result %016llx\n", fault,          \
                   (unsigned long long)dst);                            \
            ret = 1;                                                    \
        }                                                               \
    } while (0)

int main(void)
{
    struct sigaction act = { .sa_handler = segv_handler };
    size_t page = getpagesize();
    uint8_t *p = mmap(NULL, 2 * page, PROT_READ | PROT_WRITE,
                      MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    uint8_t *src = p + page - 4;
    int ret = 0;

    if (p == MAP_FAILED || mprotect(p + page, page, PROT_NONE)) {
        perror("mmap");
        return 1;
    }
    sigaction(SIGSEGV, &act, NULL);
    memcpy(src, "\xa1\xb2\xc3\xd4", 4);

    TEST("punpcklbw", 0, 0xd444c333b222a111ULL);
    TEST("punpcklwd", 0, 0xd4c34433b2a12211ULL);
    TEST("punpckldq", 0, 0xd4c3b2a144332211ULL);
    TEST("punpckhbw", 1, 0ULL);
    TEST("packuswb", 1, 0ULL);
    return ret;
}
