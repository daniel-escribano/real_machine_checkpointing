/* hilos.c - prueba de una aplicacion multihilo (pthreads) que comprueba su propio resultado.
 *
 * Uso: hilos <sync|join|mp|exit> <hilos> <vueltas>
 *   sync  contador atomico, mutex, barrera y variable de condicion. Los hilos NO terminan: main acaba con exit_group
 *         mientras duermen en un futex, asi el fallo conocido del halt en SMT no se mezcla con la sincronizacion.
 *   join  crea y une hilos en rondas: fin de hilos y reutilizacion de sus contextos.
 *   exit  el principal acaba con exit_group mientras los demas giran escribiendo en memoria; un proceso hijo sigue y hace "join",
 *         reutilizando los contextos que quedan libres. Necesita un contexto mas que hilos.
 *   mp    orden de memoria (message passing) por parejas de hilos (0->1, 2->3...). El escritor hace X=i; Y=i y el lector
 *         lee Y y luego X: en x86 (TSO) nunca puede ver X < Y. En gem5 los hilos 2k y 2k+1 caen en el mismo nucleo con SMT2.
 * El hilo principal cuenta como uno. Cada fase escribe "<fase> OK" o "<fase> FALLO ..."; al final "FIN fallos=<n>".
 * Compilar: gcc -O2 -static -pthread hilos.c -o hilos
 */
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define MAXH 64
static int nh, fallos;
static long vueltas;

static void di(const char *fase, int ok, const char *det, long a, long b)
{
    if (ok) printf("%s OK (%s %ld)\n", fase, det, a);
    else { printf("%s FALLO (%s %ld, esperado %ld)\n", fase, det, a, b); fallos++; }
    fflush(stdout);
}

/* pthread_create; si no hay contexto libre todavia (EAGAIN) reintenta y lo cuenta */
static long crea(pthread_t *t, void *(*f)(void *), long i)
{
    long reint = 0; int e;
    while ((e = pthread_create(t, NULL, f, (void *)i)) == EAGAIN && reint < 100000) reint++;
    if (e) { printf("pthread_create FALLO (hilo %ld: %s)\n", i, strerror(e)); fflush(stdout); exit(1); }
    return reint;
}

/* ---- sync ---- */
static long c_atom, c_mutex, c_turno, malas_barrera;
static long ronda[MAXH][8];                       /* una linea de cache por hilo */
static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t cv = PTHREAD_COND_INITIALIZER;
static pthread_barrier_t bar;

static void fases(long yo)
{
    for (long i = 0; i < vueltas; i++) __atomic_add_fetch(&c_atom, 1, __ATOMIC_SEQ_CST);
    pthread_barrier_wait(&bar);
    if (yo == 0) di("atomico", c_atom == nh * vueltas, "cuenta", c_atom, nh * vueltas);
    pthread_barrier_wait(&bar);

    for (long i = 0; i < vueltas; i++) { pthread_mutex_lock(&mu); c_mutex++; pthread_mutex_unlock(&mu); }
    pthread_barrier_wait(&bar);
    if (yo == 0) di("mutex", c_mutex == nh * vueltas, "cuenta", c_mutex, nh * vueltas);

    for (long i = 1; i <= vueltas / 10; i++) {
        __atomic_store_n(&ronda[yo][0], i, __ATOMIC_RELEASE);
        pthread_barrier_wait(&bar);
        for (int h = 0; h < nh; h++)
            if (__atomic_load_n(&ronda[h][0], __ATOMIC_ACQUIRE) < i) __atomic_add_fetch(&malas_barrera, 1, __ATOMIC_SEQ_CST);
        pthread_barrier_wait(&bar);
    }
    if (yo == 0) di("barrera", malas_barrera == 0, "hilos adelantados", malas_barrera, 0);
    pthread_barrier_wait(&bar);

    for (long i = 0; i < vueltas / 10; i++) {     /* testigo que pasa de hilo en hilo */
        pthread_mutex_lock(&mu);
        while (c_turno % nh != yo) pthread_cond_wait(&cv, &mu);
        c_turno++;
        pthread_cond_broadcast(&cv);
        pthread_mutex_unlock(&mu);
    }
    pthread_barrier_wait(&bar);
    if (yo == 0) di("cond", c_turno == nh * (vueltas / 10), "pasos", c_turno, nh * (vueltas / 10));
}

static void *h_sync(void *a)
{
    fases((long)a);
    pthread_mutex_lock(&mu);
    for (;;) pthread_cond_wait(&cv, &mu);         /* dormido hasta el exit_group de main */
    return NULL;
}

/* ---- join ---- */
static long parcial[MAXH][8];
static void *h_join(void *a)
{
    long yo = (long)a, s = 0;
    for (long i = 0; i < vueltas; i++) { s += i; __asm__ volatile("" : "+r"(s)); }
    parcial[yo][0] += s;
    return NULL;
}

/* ---- mp ---- */
static struct { volatile long x; char p[120]; volatile long y; char q[120]; } v[MAXH / 2] __attribute__((aligned(128)));
static long listos, violaciones, cambios;
static void *h_mp(void *a)
{
    long yo = (long)a, k = yo / 2;
    __atomic_add_fetch(&listos, 1, __ATOMIC_SEQ_CST);
    while (__atomic_load_n(&listos, __ATOMIC_ACQUIRE) < nh) ;
    if (yo % 2 == 0) {
        if (yo + 1 < nh) for (long i = 1; i <= vueltas; i++) { v[k].x = i; v[k].y = i; }
    } else {
        long malas = 0, cam = 0, ant = 0, y, x;
        do {
            unsigned long d = 0;                  /* retrasa la direccion de Y: anima a que la carga de X se adelante */
            __asm__ volatile("imul $3,%0,%0\n\timul $3,%0,%0\n\timul $3,%0,%0\n\timul $3,%0,%0" : "+r"(d) : : "cc");
            y = *(volatile long *)((char *)&v[k].y + d);
            x = v[k].x;
            malas += x < y; cam += y != ant; ant = y;
        } while (y < vueltas);
        __atomic_add_fetch(&violaciones, malas, __ATOMIC_SEQ_CST);
        __atomic_add_fetch(&cambios, cam, __ATOMIC_SEQ_CST);
    }
    __atomic_add_fetch(&listos, 1, __ATOMIC_SEQ_CST);
    if (yo) { pthread_mutex_lock(&mu); for (;;) pthread_cond_wait(&cv, &mu); }   /* dormido hasta el exit_group */
    return NULL;
}

/* ---- exit ---- */
static void *h_gira(void *a)
{
    volatile long *m = ronda[(long)a];
    __atomic_add_fetch(&listos, 1, __ATOMIC_SEQ_CST);
    for (long i = 0;; i++) m[i & 7] = m[(i + 3) & 7] + i;
    return NULL;
}

int main(int argc, char **argv)
{
    pthread_t t[MAXH];
    if (argc != 4 || (nh = atoi(argv[2])) < 1 || nh > MAXH || (vueltas = atol(argv[3])) < 10) {
        fprintf(stderr, "uso: hilos <sync|join|mp|exit> <hilos 1-%d> <vueltas >= 10>\n", MAXH);
        return 2;
    }
    if (!strcmp(argv[1], "sync")) {
        pthread_barrier_init(&bar, NULL, nh);
        for (long i = 1; i < nh; i++) crea(&t[i], h_sync, i);
        fases(0);
    } else if (!strcmp(argv[1], "join") || !strcmp(argv[1], "exit")) {
        if (argv[1][0] == 'e') {
            for (long i = 1; i < nh; i++) crea(&t[i], h_gira, i);
            while (__atomic_load_n(&listos, __ATOMIC_ACQUIRE) < nh - 1) ;
            pid_t hijo = fork();
            if (hijo < 0) { perror("fork"); return 2; }
            if (hijo > 0) _exit(0);                 /* exit_group con los demas girando */
        }
        long reint = 0, s = 0, rondas = 5;
        for (int r = 0; r < rondas; r++) {
            for (long i = 1; i < nh; i++) reint += crea(&t[i], h_join, i);
            h_join((void *)0);
            for (int i = 1; i < nh; i++) pthread_join(t[i], NULL);
            printf("ronda %d unida\n", r); fflush(stdout);
        }
        for (int i = 0; i < nh; i++) s += parcial[i][0];
        di("join", s == nh * rondas * (vueltas * (vueltas - 1) / 2), "suma", s, nh * rondas * (vueltas * (vueltas - 1) / 2));
        printf("reintentos de pthread_create: %ld\n", reint);
    } else if (!strcmp(argv[1], "mp")) {
        if (nh % 2) { fprintf(stderr, "mp necesita un numero par de hilos\n"); return 2; }
        for (long i = 1; i < nh; i++) crea(&t[i], h_mp, i);
        h_mp((void *)0);
        while (__atomic_load_n(&listos, __ATOMIC_ACQUIRE) < 2 * nh) ;
        di("mp", violaciones == 0, "violaciones de TSO", violaciones, 0);
        printf("valores distintos de Y vistos por los lectores: %ld de %ld\n", cambios, vueltas * (nh / 2));
    } else { fprintf(stderr, "modo desconocido: %s\n", argv[1]); return 2; }
    printf("FIN fallos=%d\n", fallos);
    fflush(stdout);
    exit(fallos != 0);
}
