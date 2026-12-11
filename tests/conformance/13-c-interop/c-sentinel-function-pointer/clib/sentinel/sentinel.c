typedef void (*destructor_type)(void *);

#define BHOP_STATIC ((destructor_type)0)
#define BHOP_TRANSIENT ((destructor_type)-1)
#define BHOP_MARK ((destructor_type)8)
#define BHOP_SLOT ((int *)16)

int classify(destructor_type d) {
    if (d == BHOP_STATIC) return 0;
    if (d == BHOP_TRANSIENT) return 1;
    if (d == BHOP_MARK) return 2;
    return 3;
}

int is_slot(int *p) { return p == BHOP_SLOT; }
