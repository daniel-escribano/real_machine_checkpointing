#include <omp.h>
#include <stdio.h>
#include <stdlib.h>
/* suma con reduccion, reparto dinamico, seccion critica y barrera implicita; resultado conocido */
int main(int c,char**v){ int vueltas=atoi(v[1]); long n=2000000,t=0,crit=0; int *a=malloc(n*sizeof*a);
 for(int k=0;k<vueltas;k++){
  #pragma omp parallel for schedule(static)
  for(long i=0;i<n;i++) a[i]=(int)((i+k)&1023);
  #pragma omp parallel for schedule(dynamic,1000) reduction(+:t)
  for(long i=0;i<n;i++) t+=a[i];
  #pragma omp parallel
  {
   #pragma omp critical
   crit++;
  }
 }
 printf("OMP %d %ld %ld\n",omp_get_max_threads(),t,crit); return 0; }
