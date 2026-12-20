#!/usr/bin/env python3
# racefuzz.py seed dir: random loads and stores of words that another thread changes at the same time.
# Finds accesses that were dropped, forwarded or reordered by a translator; correct on every memory model:
# 1. A stores X to a word to which B keeps adding 1. Whatever A then loads from it, by any pointer or size, is never less than
#    X nor than an earlier load.
# 2. C writes i to m[0], m[1].. with release stores. Of two acquire loads, the later one of m[k] gives at least the value v of
#    the earlier one of m[j] if k <= j, and at least v-1 if k > j.
import random,sys
R=random.Random('race%s'%sys.argv[1]); N=16; NM=4
o=['''#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <pthread.h>
typedef union { uint64_t d; uint32_t w[2]; uint16_t h[4]; uint8_t b[8]; } U;
static _Alignas(64) struct { U u[4]; } s; static _Alignas(64) uint32_t m[%d]; static _Alignas(64) uint64_t o[64]; static volatile int stop; static int bad;
#ifdef MUT
#define VT
#else
#define VT volatile
#endif
#define P(t,x) ({ t VT *p_ = (void *)(x); asm("" : "+r"(p_)); p_; })
#define CK(i,a,b,f) do { if ((uint32_t)(b) < (uint32_t)(a)) { if (!__atomic_fetch_add(&bad, 1, __ATOMIC_RELAXED)) printf("f%%d %%s: access %%d: %%u then %%u\\n", f, what, i, (uint32_t)(a), (uint32_t)(b)); } } while (0)
static void *B(void *x) { int i = (intptr_t)x; while (!stop) for (int k = 0; k < 64; k++) __atomic_fetch_add(&s.u[i].w[0], 1, __ATOMIC_RELAXED); return 0; }
static void *C(void *x) { for (uint32_t i = 1; !stop; i++) for (int k = 0; k < %d; k++) __atomic_store_n(&m[k], i, __ATOMIC_RELEASE); return 0; }'''%(NM,NM)]
for f in range(N):
    b=['static void __attribute__((noinline)) f%d(uint32_t r) { uint32_t y = r, z = r * 7;'%f]; chk=[]
    if R.random()<.65:
        what='coherence'; n=R.randrange(1,4); us=R.sample(range(2),R.choice([1,1,2]))
        for u in us:
            for j in range(R.choice([1,1,2,3])): b.append(' uint32_t VT *p%d%d = P(uint32_t, &s.u[%d].w[0]);'%(u,j,u))
            b.append(' uint64_t VT *q%d = P(uint64_t, &s.u[%d].d); uint16_t VT *h%d = P(uint16_t, &s.u[%d].h[0]); uint8_t VT *c%d = P(uint8_t, &s.u[%d].b[0]);'%((u,)*6))
        np={u:sum('*p%d'%u in l for l in b) for u in us}
        b.append(' uint64_t VT *t = P(uint64_t, &o[8]);'); last={u:None for u in us}; i=0
        L=R.choice([4,8,16,30])
        for _ in range(L):
            u=R.choice(us); w=R.random(); p='p%d%d'%(u,R.randrange(np[u])); i+=1
            if w<.18 or last[u] is None and w<.5:
                b.append(' uint32_t v%d = (r * %du + %d) >> 2; *%s = v%d;'%(i,R.randrange(1,1<<31,2),i,p,i)); last[u]=i
            elif w<.62:
                b.append(' uint32_t v%d = *%s;'%(i,p)); last[u] is not None and chk.append((i,last[u])); last[u]=i
            elif w<.74:
                b.append(' uint32_t v%d = *q%d;'%(i,u)); last[u] is not None and chk.append((i,last[u])); last[u]=i
            elif w<.82: b.append(' y += *%s%d;'%(R.choice('hc'),u))
            elif w<.90: b.append(R.choice([' t[%d] = y;',' y ^= t[%d];'])%R.randrange(4))
            else: b.append(R.choice([' y = y * 3 + z;',' z ^= y >> 3;',' if (y & 64) z += 5;',' __atomic_thread_fence(__ATOMIC_SEQ_CST);']))
        for i,j in chk: b.append(' CK(%d, v%d, v%d, %d);'%(i,j,i,f))
    else:
        what='order'; seq=[]
        for i in range(R.choice([3,5,9,16])):
            k=R.randrange(NM); b.append(' uint32_t v%d = __atomic_load_n(P(uint32_t, &m[%d]), __ATOMIC_ACQUIRE);'%(i,k))
            if R.random()<.4: b.append(R.choice([' y = y * 3 + v%d;'%i,' *P(uint64_t, &o[9]) = y;',' z += *P(uint32_t, &o[10]);']))
            for j,kj in seq: chk.append((i,'v%d'%j if k<=kj else 'v%d - !!v%d'%(j,j)))
            seq.append((i,k))
        for i,j in chk: b.append(' CK(%d, %s, v%d, %d);'%(i,j,i,f))
    b.insert(1,' static const char what[] = "%s";'%what); b.append(' o[40] += y + z; }'); o+=b
o.append('static void (*const fs[])(uint32_t) = {'+','.join('f%d'%i for i in range(N))+'};')
o.append('''int main(void) { pthread_t t[3]; pthread_create(&t[0], 0, B, (void *)0); pthread_create(&t[1], 0, B, (void *)1); pthread_create(&t[2], 0, C, 0);
 for (int r = 1; r < 20000; r++) for (int i = 0; i < %d; i++) fs[i](r * 2654435761u);
 stop = 1; for (int i = 0; i < 3; i++) pthread_join(t[i], 0); printf("bad %%d\\n", bad); return bad != 0; }'''%N)
open(sys.argv[2]+'/r.c','w').write('\n'.join(o)+'\n')
