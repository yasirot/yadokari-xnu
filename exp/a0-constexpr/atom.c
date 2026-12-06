struct s { void *_Atomic p; };
void *ld(struct s *x) { return __c11_atomic_load(&x->p, __ATOMIC_ACQUIRE); }
void st(struct s *x, void *v) { __c11_atomic_store(&x->p, v, __ATOMIC_RELEASE); }
int cas(struct s *x, void *o, void *n) { return __c11_atomic_compare_exchange_strong(&x->p, &o, n, __ATOMIC_SEQ_CST, __ATOMIC_RELAXED); }
void *xchg(struct s *x, void *n) { return __c11_atomic_exchange(&x->p, n, __ATOMIC_SEQ_CST); }
void *ld2(void **pp) { return __atomic_load_n(pp, __ATOMIC_RELAXED); }
int cas2(void **pp, void *o, void *n) { return __atomic_compare_exchange_n(pp, &o, n, 0, __ATOMIC_SEQ_CST, __ATOMIC_RELAXED); }
