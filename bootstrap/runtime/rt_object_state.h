#ifndef BHOP_RT_OBJECT_STATE_H
#define BHOP_RT_OBJECT_STATE_H

/* The objects being destroyed, with the step of each to resume at: the
 * recursion of 7.4 kept on the heap. A frame of state BHOP_STEP_START has
 * not run its `drop` yet. */
typedef struct {
    void *obj;
    uint32_t state;
} bhop_drop_frame;

typedef struct {
    uint32_t depth;
    void **items;
    size_t len, cap;
} RtDeferredDrops;
typedef struct {
    bhop_drop_frame *items;
    size_t len, cap;
} RtDropFrames;


struct box_frame {
    void *box;
    bhop_bstep step;
    uint32_t s;
};

#endif
