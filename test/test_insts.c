/* test_insts.c - ~6e9 user instructions in a loop of known length (3 per iteration),
 * for the CKPT_AFTER_INSTS trigger. Prints "INSTS OK" if the loop ends intact. */
#include <stdio.h>
int main(void)
{
    unsigned long n = 2000000000UL, acc = 0;
    __asm__ volatile("1: add $1, %0\n\t sub $1, %1\n\t jnz 1b"
                     : "+r"(acc), "+r"(n) : : "cc");
    puts(acc == 2000000000UL && n == 0 ? "INSTS OK" : "INSTS CORRUPT");
    return 0;
}
