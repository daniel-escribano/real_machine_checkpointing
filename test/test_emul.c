/* test_emul.c - every instruction that libckpt emulates under its INT3, run by
 * 4 threads. Each label is a hook point executed 4 * N times; the result only
 * comes out right if the emulation is exact. Prints "EMUL OK <sum>". */
#include <pthread.h>
#include <stdio.h>
#define N 20000L
static long total;
__attribute__((noinline)) static long work(long n)
{
    long acc = 0;
    __asm__ volatile(
        "   mov %1, %%rcx\n"
        "1: .globl e_nop\n   e_nop: nop\n"
        "   lea 7(%%rcx), %%r12\n"
        "   lea -128(%%rsp), %%rsp\n"
        "   .globl e_push\n   e_push: push %%rcx\n"
        "   .globl e_push12\n   e_push12: push %%r12\n"
        "   pop %%rdx\n   pop %%rax\n   add %%rdx, %0\n   sub %%rax, %0\n"
        "   .globl e_call\n   e_call: call 5f\n"
        "   lea 128(%%rsp), %%rsp\n"
        "   test $1, %%cl\n"
        "   .globl e_jz\n   e_jz: jz 2f\n"
        "   add $100, %0\n"
        "2: cmp $5000, %%rcx\n"
        "   .globl e_jg32\n   e_jg32: .byte 0x0f, 0x8f\n   .long 3f - . - 4\n"
        "   add $3, %0\n"
        "3: .globl e_jmp\n   e_jmp: jmp 4f\n"
        "   ud2\n"
        "5: add $1, %0\n"
        "   .globl e_ret\n   e_ret: ret\n"
        "4: dec %%rcx\n"
        "   .globl e_jnz\n   e_jnz: jnz 1b\n"
        : "+r"(acc) : "r"(n) : "rax", "rcx", "rdx", "r12", "cc", "memory");
    return acc;
}
static void *th(void *a) { (void)a; __atomic_add_fetch(&total, work(N), __ATOMIC_SEQ_CST); return NULL; }
int main(void)
{
    pthread_t t[3];
    for (int i = 0; i < 3; i++) if (pthread_create(&t[i], NULL, th, NULL)) return 1;
    th(NULL);
    for (int i = 0; i < 3; i++) pthread_join(t[i], NULL);
    long ok = 4 * (N * 8 + N / 2 * 100 + 5000 * 3);
    printf("EMUL %s %ld\n", total == ok ? "OK" : "WRONG", total);
    return total != ok;
}
