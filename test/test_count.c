#include <stdio.h>
/* 3 instrucciones por vuelta interna, 200000 vueltas por llamada: cuenta conocida */
static volatile long hechas;
__attribute__((noinline)) static long tramo(long n){ long a=0; __asm__ volatile("1: add $1,%0\n sub $1,%1\n jnz 1b":"+r"(a),"+r"(n)::"cc"); return a; }
int main(void){ long s=0; for(int i=0;i<4000;i++){ s+=tramo(200000); hechas=i+1; } printf("FINAL %ld\n",s); return 0; }
