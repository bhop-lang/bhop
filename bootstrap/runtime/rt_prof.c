/* Thread-safe call-stack profiler emitting folded stacks (Speedscope / Inferno /
 * flamegraph.pl) and Chrome Trace / Perfetto JSON. */

#define BHOP_PROF_MAX_THREADS 64
#define BHOP_PROF_MAX_DEPTH 256
#define BHOP_PROF_BUCKETS 16384
#define BHOP_PROF_STACK_ARENA 262144
#define BHOP_PROF_MAX_EVENTS 262144

typedef struct {
    uintptr_t tid;
    size_t depth;
    uint32_t stack_fn[BHOP_PROF_MAX_DEPTH];
    uint64_t stack_start[BHOP_PROF_MAX_DEPTH];
    uint64_t stack_child[BHOP_PROF_MAX_DEPTH];
} BhopProfThread;

typedef struct {
    uint64_t hash;
    uint64_t self_ns;
    uint64_t calls;
    uint32_t stack_off;
    uint32_t stack_len;
} BhopProfBucket;

typedef struct {
    uint64_t ts_ns;
    uint64_t dur_ns;
    uint32_t fn_id;
    uint32_t tid_idx;
} BhopProfTraceEvent;

static int rt_prof_active = 0;
static int rt_prof_flushed = 0;
static pthread_mutex_t rt_prof_lk = PTHREAD_MUTEX_INITIALIZER;
static const char *rt_prof_flame_path = NULL;
static const char *rt_prof_trace_path = NULL;
static const char *rt_prof_strings = NULL;
static const uint64_t *rt_prof_meta = NULL;
static size_t rt_prof_fn_count = 0;
static uint64_t rt_prof_t0_ns = 0;

static BhopProfThread *rt_prof_threads = NULL;
static BhopProfBucket *rt_prof_buckets = NULL;
static uint32_t *rt_prof_arena = NULL;
static size_t rt_prof_arena_len = 0;
static BhopProfTraceEvent *rt_prof_events = NULL;
static size_t rt_prof_events_len = 0;

static uint64_t rt_prof_now_ns(void)
{
    struct timespec ts;
#if defined(__APPLE__)
    clock_gettime(CLOCK_UPTIME_RAW, &ts);
#else
    clock_gettime(CLOCK_MONOTONIC, &ts);
#endif
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static size_t rt_prof_thread_slot(uintptr_t tid)
{
    for (size_t i = 0; i < BHOP_PROF_MAX_THREADS; i++) {
        if (rt_prof_threads[i].tid == tid) return i;
    }
    pthread_mutex_lock(&rt_prof_lk);
    for (size_t i = 0; i < BHOP_PROF_MAX_THREADS; i++) {
        if (rt_prof_threads[i].tid == tid) {
            pthread_mutex_unlock(&rt_prof_lk);
            return i;
        }
        if (rt_prof_threads[i].tid == 0) {
            rt_prof_threads[i].tid = tid;
            rt_prof_threads[i].depth = 0;
            pthread_mutex_unlock(&rt_prof_lk);
            return i;
        }
    }
    pthread_mutex_unlock(&rt_prof_lk);
    return BHOP_PROF_MAX_THREADS;
}

BHOP_RT_WEAK void bhop_prof_init(const uint8_t *flame_path, const uint8_t *trace_path,
                                 const uint8_t *strings, const uint64_t *meta, size_t fn_count)
{
    if (rt_prof_active || fn_count == 0) return;
    rt_prof_flame_path = (const char *)flame_path;
    rt_prof_trace_path = (const char *)trace_path;
    rt_prof_strings = (const char *)strings;
    rt_prof_meta = meta;
    rt_prof_fn_count = fn_count;
    rt_prof_t0_ns = rt_prof_now_ns();

    rt_prof_threads = (BhopProfThread *)calloc(BHOP_PROF_MAX_THREADS, sizeof(BhopProfThread));
    if (!rt_prof_threads) return;

    if (rt_prof_flame_path && rt_prof_flame_path[0] != '\0') {
        rt_prof_buckets = (BhopProfBucket *)calloc(BHOP_PROF_BUCKETS, sizeof(BhopProfBucket));
        rt_prof_arena = (uint32_t *)calloc(BHOP_PROF_STACK_ARENA, sizeof(uint32_t));
    }
    if (rt_prof_trace_path && rt_prof_trace_path[0] != '\0') {
        rt_prof_events = (BhopProfTraceEvent *)calloc(BHOP_PROF_MAX_EVENTS, sizeof(BhopProfTraceEvent));
    }
    rt_prof_active = 1;
}

BHOP_RT_WEAK void bhop_prof_enter(uint32_t fn_id)
{
    if (!rt_prof_active) return;
    size_t slot = rt_prof_thread_slot((uintptr_t)pthread_self());
    if (slot >= BHOP_PROF_MAX_THREADS) return;
    BhopProfThread *th = &rt_prof_threads[slot];
    size_t d = th->depth;
    if (d < BHOP_PROF_MAX_DEPTH) {
        th->stack_fn[d] = fn_id;
        th->stack_start[d] = rt_prof_now_ns();
        th->stack_child[d] = 0;
    }
    th->depth = d + 1;
}

static void rt_prof_record_folded(const BhopProfThread *th, size_t depth_len, uint64_t self_ns)
{
    if (!rt_prof_buckets || !rt_prof_arena || depth_len == 0) return;
    uint64_t h = 0xcbf29ce484222325ULL;
    for (size_t i = 0; i < depth_len; i++) {
        h ^= (uint64_t)th->stack_fn[i];
        h *= 0x100000001b3ULL;
    }
    if (h == 0) h = 1;

    pthread_mutex_lock(&rt_prof_lk);
    size_t mask = BHOP_PROF_BUCKETS - 1;
    size_t idx = (size_t)h & mask;
    for (size_t probes = 0; probes < BHOP_PROF_BUCKETS; probes++) {
        BhopProfBucket *b = &rt_prof_buckets[idx];
        if (b->hash == 0) {
            if (rt_prof_arena_len + depth_len <= BHOP_PROF_STACK_ARENA) {
                size_t off = rt_prof_arena_len;
                for (size_t k = 0; k < depth_len; k++) rt_prof_arena[off + k] = th->stack_fn[k];
                rt_prof_arena_len = off + depth_len;
                b->hash = h;
                b->self_ns = self_ns;
                b->calls = 1;
                b->stack_off = (uint32_t)off;
                b->stack_len = (uint32_t)depth_len;
            }
            break;
        }
        if (b->hash == h && b->stack_len == depth_len) {
            int same = 1;
            for (size_t k = 0; k < depth_len; k++) {
                if (rt_prof_arena[b->stack_off + k] != th->stack_fn[k]) { same = 0; break; }
            }
            if (same) {
                b->self_ns += self_ns;
                b->calls += 1;
                break;
            }
        }
        idx = (idx + 1) & mask;
    }
    pthread_mutex_unlock(&rt_prof_lk);
}

BHOP_RT_WEAK void bhop_prof_exit(uint32_t fn_id)
{
    if (!rt_prof_active) return;
    uint64_t now = rt_prof_now_ns();
    size_t slot = rt_prof_thread_slot((uintptr_t)pthread_self());
    if (slot >= BHOP_PROF_MAX_THREADS) return;
    BhopProfThread *th = &rt_prof_threads[slot];
    if (th->depth == 0) return;
    size_t d = --th->depth;
    if (d >= BHOP_PROF_MAX_DEPTH) return;
    uint64_t start = th->stack_start[d];
    uint64_t child = th->stack_child[d];
    uint64_t dur = (now > start) ? (now - start) : 0;
    if (d > 0) th->stack_child[d - 1] += dur;
    uint64_t self_ns = (dur > child) ? (dur - child) : 0;
    if (rt_prof_buckets) rt_prof_record_folded(th, d + 1, self_ns);
    if (rt_prof_events) {
        pthread_mutex_lock(&rt_prof_lk);
        if (rt_prof_events_len < BHOP_PROF_MAX_EVENTS) {
            BhopProfTraceEvent *ev = &rt_prof_events[rt_prof_events_len++];
            ev->ts_ns = (start > rt_prof_t0_ns) ? (start - rt_prof_t0_ns) : 0;
            ev->dur_ns = dur;
            ev->fn_id = fn_id;
            ev->tid_idx = (uint32_t)(slot + 1);
        }
        pthread_mutex_unlock(&rt_prof_lk);
    }
}

static void rt_prof_write_fn_name(FILE *fp, uint32_t fn_id)
{
    if (fn_id >= rt_prof_fn_count) {
        fputs("<unknown>", fp);
        return;
    }
    uint64_t off = rt_prof_meta[(size_t)fn_id * 2];
    uint64_t len = rt_prof_meta[(size_t)fn_id * 2 + 1];
    fwrite(rt_prof_strings + off, 1, (size_t)len, fp);
}

static void rt_prof_write_us(FILE *fp, uint64_t ns)
{
    uint64_t us = ns / 1000ULL;
    uint64_t frac = ns % 1000ULL;
    if (frac != 0) fprintf(fp, "%llu.%03llu", (unsigned long long)us, (unsigned long long)frac);
    else fprintf(fp, "%llu", (unsigned long long)us);
}

static void rt_prof_flush(void)
{
    if (!rt_prof_active || rt_prof_flushed) return;
    rt_prof_flushed = 1;
    rt_prof_active = 0;

    if (rt_prof_buckets && rt_prof_arena && rt_prof_flame_path && rt_prof_flame_path[0] != '\0') {
        FILE *fp = fopen(rt_prof_flame_path, "wb");
        if (fp) {
            for (size_t i = 0; i < BHOP_PROF_BUCKETS; i++) {
                const BhopProfBucket *b = &rt_prof_buckets[i];
                if (b->hash != 0 && b->self_ns > 0) {
                    for (size_t k = 0; k < b->stack_len; k++) {
                        if (k > 0) fputc(';', fp);
                        rt_prof_write_fn_name(fp, rt_prof_arena[b->stack_off + k]);
                    }
                    fprintf(fp, " %llu\n", (unsigned long long)b->self_ns);
                }
            }
            fclose(fp);
        }
    }

    if (rt_prof_events && rt_prof_trace_path && rt_prof_trace_path[0] != '\0') {
        FILE *fp = fopen(rt_prof_trace_path, "wb");
        if (fp) {
            fputs("{\"displayTimeUnit\":\"ns\",\"traceEvents\":[\n", fp);
            for (size_t i = 0; i < rt_prof_events_len; i++) {
                const BhopProfTraceEvent *ev = &rt_prof_events[i];
                if (i > 0) fputs(",\n", fp);
                fputs("{\"name\":\"", fp);
                rt_prof_write_fn_name(fp, ev->fn_id);
                fputs("\",\"ph\":\"X\",\"ts\":", fp);
                rt_prof_write_us(fp, ev->ts_ns);
                fputs(",\"dur\":", fp);
                rt_prof_write_us(fp, ev->dur_ns);
                fprintf(fp, ",\"pid\":1,\"tid\":%u}", ev->tid_idx);
            }
            fputs("\n]}\n", fp);
            fclose(fp);
        }
    }
}
