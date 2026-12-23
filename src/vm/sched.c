/* sched.c - the process scheduler.
 *
 * N worker threads (vm->threads; default one per core) each own a run queue of
 * ready pids and run one process at a time for a time slice of
 * vm->slice_insns instructions. A worker that runs out of work steals half of
 * another worker's queue, and sleeps when there is nothing to steal.
 *
 * Processes share nothing, so a running process's own state needs no locking.
 * What other threads do touch - the inbox of delivered messages, links,
 * monitors and the scheduling fields - is guarded by the process's lock (the
 * fields marked [L] in vm.h). A message is copied by the sender into a detached
 * list of objects; the receiver links that list into its own heap on its own
 * thread (sched_take_inbox), so no heap is ever touched by two threads.
 *
 * Processes are found by pid in a table of fixed-size chunks (never moved, so
 * lookups need no global lock). A lookup "pins" the process by taking its lock
 * while holding the table stripe lock; a process is only freed after it has
 * been removed from the table and its lock has been taken once more, so a
 * pinned process cannot disappear.
 *
 * Lock order (never take an earlier lock while holding a later one):
 *   table stripe -> one process -> run queue | sched lock | vm->lock | vm->out_lock
 *
 * With one worker thread, scheduling is deterministic round robin. See
 * docs/ABI.md ("Scheduling"). */
#include "../heap/heap.h"
#include "../platform/platform.h"
#include "proc_internal.h"

#define PT_CHUNK 4096u       /* table slots per chunk */
#define PT_CHUNKS (1u << 18) /* chunks: up to 2^30 pids per VM */
#define PT_STRIPES 64u       /* table locks, by pid */
#define MAX_THREADS 256
#define STEAL_MAX 32

typedef struct {
    uint64_t at, pid; /* wake process `pid` at `at` (ns), or see then when it is to wake */
    Process *p;       /* the same (valid while the entry is there) */
} Timer;

typedef struct {
    uint64_t at;  /* a process's wall-clock deadline (quota 6), in ns */
    Process *p;   /* which: its entry goes when it ends (dl_slot says where) */
} Deadline;

struct Sched;
static void deadline_arm(struct Sched *s, Process *p);

typedef struct Worker {
    VM *vm;
    int id;
    PlatLock *qlock;
    uint64_t *q; /* ring buffer of ready pids */
    size_t qcap, qhead, qlen;
    _Atomic size_t qlen_hint; /* relaxed mirror of qlen, for fast same-process continuation */
    _Atomic uint64_t slices;  /* per-worker slice counter (avoids contending on VM.slices) */
    _Atomic uint64_t straight; /* those that went straight on into the next (sched_fast_continue) */
    uint32_t run_streak;      /* consecutive fast-continued slices on current */
    Process *frag;    /* allocation target for outgoing messages (never runs) */
    Process *current; /* the process this worker is running, or NULL */
    PlatThread *thread;
    uint64_t last_poll;
    uint64_t last_io; /* when it last looked in the poller between slices (io_look) */
} Worker;

typedef struct Sched {
    _Atomic(Process **) chunks[PT_CHUNKS];
    PlatLock *stripes[PT_STRIPES];
    PlatMutex *lock; /* the fields below, timers, idle and stop-the-world state */
    PlatCond *work_cv;   /* idle workers wait here */
    PlatCond *stw_cv;    /* a stop-the-world requester waits here */
    PlatCond *resume_cv; /* workers paused by stop-the-world wait here */
    Worker **workers;
    int nworkers; /* allocated */
    int nrun;     /* taking part in the current sched_run */
    bool running;
    VEC(Timer) timers; /* min-heap by time, each process's own entry (Process.timer_slot) */
    uint64_t timers_most; /* the most there have been at once */
    _Atomic uint64_t next_timer; /* earliest timer, 0 = none (a hint read without the lock) */
    PlatMutex *dl_lock;             /* the deadlines (taken alone, or after a process's lock) */
    VEC(Deadline) deadlines;        /* min-heap by time, each process's own entry (Process.dl_slot) */
    _Atomic uint64_t next_deadline; /* the earliest, 0 = none (a hint: sched_fast_continue ignores it) */
    _Atomic int nidle;           /* workers that found no work */
    _Atomic bool waking;         /* an idle worker has been signalled and is not yet back */
    int nwaiting;                /* workers waiting on work_cv (under lock) */
    int nparked, nexited;
    _Atomic bool done; /* main has finished */
    _Atomic bool stw;  /* stop the world requested */
    Worker *stw_owner;
    /* the I/O thread pool for blocking native calls (io_lock guards these) */
    PlatMutex *io_lock;
    PlatCond *io_cv;      /* idle I/O threads wait here */
    PlatCond *io_done_cv; /* shutdown waits here for calls in progress */
    VEC(Process *) io_queue;
    size_t io_head;
    VEC(PlatThread *) io_threads;
    int io_idle, io_busy;
    bool io_stop, io_abandoned;
    _Atomic int io_inflight; /* queued or running: other work that can still wake processes */
    _Atomic int npaused;     /* processes paused by a debugger: someone will let them go on */
    /* the poller: processes waiting for descriptors (PROC_IOWAIT); see "the poller" below */
    PlatPoller *_Atomic poller; /* made on first use */
    _Atomic bool in_poller;     /* a thread waits in it or looks in it: one at a time */
    bool wpolling;              /* [lock] an idle worker waits in it */
    _Atomic bool look_missed;   /* an idle worker found it taken by a look (io_look), and waits on work_cv */
    _Atomic int io_waiting;
    /* messages sent from outside the VM (sched_post): its own scratch heap */
    PlatLock *host_lock;
    Process *host_frag;
    VM *vm;
} Sched;

#define IO_MAX_THREADS 64
#define IO_SHUTDOWN_WAIT_NS 1000000000ull /* how long the end of a program waits for blocking calls */

static MLWS_THREAD_LOCAL Worker *tls_worker;
/* An I/O thread's own message scratch heap: a callback from a blocking native
 * runs the process's code there, and may send while worker 0 sends too. */
static MLWS_THREAD_LOCAL Process *tls_io_frag;

static bool is_live(const Process *p) { return p->state != PROC_DONE && p->state != PROC_FAILED; }

/* ---- setup ---------------------------------------------------------------- */

/* A heap to build outgoing messages in (a Process that never runs). */
static Process *frag_new(VM *vm) {
    Process *f = xcalloc(1, sizeof *f);
    f->vm = vm;
    f->state = PROC_DONE; /* never running, so allocation never traps */
    f->is_frag = true;
    for (int i = 0; i < QUOTA__COUNT; i++) f->quota[i] = UINT64_MAX;
    return f;
}

static Worker *worker_new(VM *vm, int id) {
    Worker *w = xalloc_line(sizeof *w); /* (other threads read its queue; its neighbours are other workers) */
    w->vm = vm;
    w->id = id;
    w->qlock = plat_lock_new();
    w->frag = frag_new(vm);
    return w;
}

static Sched *sched_of(VM *vm) {
    if (vm->sched) return vm->sched;
    Sched *s = xcalloc(1, sizeof *s);
    for (unsigned i = 0; i < PT_STRIPES; i++) s->stripes[i] = plat_lock_new();
    s->lock = plat_mutex_new();
    s->dl_lock = plat_mutex_new();
    s->work_cv = plat_cond_new();
    s->stw_cv = plat_cond_new();
    s->resume_cv = plat_cond_new();
    s->io_lock = plat_mutex_new();
    s->io_cv = plat_cond_new();
    s->io_done_cv = plat_cond_new();
    s->host_lock = plat_lock_new();
    s->host_frag = frag_new(vm);
    int n = vm->threads > 0 ? vm->threads : plat_cpu_count();
    if (n < 1) n = 1;
    if (n > MAX_THREADS) n = MAX_THREADS;
    s->nworkers = n;
    s->workers = xcalloc((size_t)n, sizeof *s->workers);
    for (int i = 0; i < n; i++) s->workers[i] = worker_new(vm, i);
    s->vm = vm;
    vm->sched = s;
    return s;
}

/* The worker of the calling thread; a thread that is not a worker (the main
 * thread before or between runs) uses worker 0's queue and scratch. */
static Worker *my_worker(Sched *s) {
    Worker *w = tls_worker;
    return w && w->vm->sched == s ? w : s->workers[0];
}

/* The scratch heap for a message sent from the calling thread: its worker's,
 * or its own on an I/O thread. */
static Process *my_frag(Sched *s) {
    if (tls_io_frag && tls_io_frag->vm->sched == s) return tls_io_frag;
    return my_worker(s)->frag;
}

/* ---- the process table ------------------------------------------------------ */

static Process **slot(Sched *s, uint64_t pid, bool create) {
    if (!pid) return NULL;
    uint64_t i = pid - 1;
    if (i / PT_CHUNK >= PT_CHUNKS) return NULL;
    Process **c = atomic_load_explicit(&s->chunks[i / PT_CHUNK], memory_order_acquire);
    if (!c && create) {
        Process **fresh = xcalloc(PT_CHUNK, sizeof *fresh);
        Process **expect = NULL;
        if (atomic_compare_exchange_strong(&s->chunks[i / PT_CHUNK], &expect, fresh)) c = fresh;
        else free(fresh), c = expect;
    }
    return c ? &c[i % PT_CHUNK] : NULL;
}

/* The process with this pid, locked; NULL if it is not in the table. It may
 * have finished (main stays in the table until its runner frees it). */
/* A process of this VM, locked, or NULL: a pid with this node's own number
 * in it (node.global) is the same process as the plain one. */
static Process *pin(Sched *s, uint64_t pid) {
    if (pid >> NODE_SHIFT && pid >> NODE_SHIFT == __atomic_load_n(&s->vm->node_self, __ATOMIC_ACQUIRE)) pid &= PID_LOCAL;
    Process **sl = slot(s, pid, false);
    if (!sl) return NULL;
    PlatLock *st = s->stripes[pid % PT_STRIPES];
    plat_lock(st);
    Process *p = *sl;
    if (p) plat_lock(p->lock);
    plat_unlock(st);
    return p;
}

void sched_unpublish(Process *p) {
    Sched *s = p->vm->sched;
    PlatLock *st = s->stripes[p->pid % PT_STRIPES];
    plat_lock(st);
    Process **sl = slot(s, p->pid, false);
    if (sl && *sl == p) *sl = NULL;
    plat_unlock(st);
    plat_lock(p->lock); /* wait until nobody has it pinned */
    p->published = false;
    plat_unlock(p->lock);
}

Process *vm_proc_at(VM *vm, uint64_t pid) {
    if (!vm->sched) return NULL;
    Process **sl = slot(vm->sched, pid, false);
    return sl ? *sl : NULL;
}

uint64_t vm_pid_end(VM *vm) {
    plat_lock(vm->lock);
    uint64_t n = vm->next_pid;
    plat_unlock(vm->lock);
    return n;
}

Process *vm_process(VM *vm, uint64_t pid) {
    Process *p = vm_proc_at(vm, pid);
    return p && is_live(p) ? p : NULL;
}

/* ---- run queues ------------------------------------------------------------- */

static size_t q_push(Worker *w, uint64_t pid) {
    plat_lock(w->qlock);
    if (w->qlen == w->qcap) { /* grow, unwrapping the ring */
        size_t nc = w->qcap ? w->qcap * 2 : 64;
        uint64_t *v = xmalloc(nc * sizeof *v);
        for (size_t i = 0; i < w->qlen; i++) v[i] = w->q[(w->qhead + i) % w->qcap];
        free(w->q);
        w->q = v;
        w->qcap = nc;
        w->qhead = 0;
    }
    w->q[(w->qhead + w->qlen) % w->qcap] = pid;
    size_t n = ++w->qlen;
    atomic_store_explicit(&w->qlen_hint, n, memory_order_relaxed);
    plat_unlock(w->qlock);
    return n;
}

/* Take up to `max` pids from the head of w's queue. */
static size_t q_take(Worker *w, uint64_t *out, size_t max) {
    plat_lock(w->qlock);
    size_t k = w->qlen < max ? w->qlen : max;
    for (size_t i = 0; i < k; i++) {
        out[i] = w->q[w->qhead];
        w->qhead = (w->qhead + 1) % w->qcap;
    }
    w->qlen -= k;
    atomic_store_explicit(&w->qlen_hint, w->qlen, memory_order_relaxed);
    plat_unlock(w->qlock);
    return k;
}

static size_t q_len(Worker *w) {
    plat_lock(w->qlock);
    size_t n = w->qlen;
    plat_unlock(w->qlock);
    return n;
}

static void wake_one(Sched *s);

/* Wake an idle worker, unless one is already on its way (Sched.waking). */
static void wake_next(Sched *s) {
    bool no = false;
    if (atomic_load(&s->nidle) > 0 && atomic_compare_exchange_strong(&s->waking, &no, true)) wake_one(s);
}

/* Steal half of the first non-empty queue after w's; returns one pid to run
 * (the rest go on w's queue) or 0. */
static uint64_t steal(Worker *w) {
    Sched *s = w->vm->sched;
    for (int k = 1; k < s->nworkers; k++) {
        Worker *v = s->workers[(w->id + k) % s->nworkers];
        size_t n = q_len(v);
        if (!n) continue;
        uint64_t got[STEAL_MAX];
        size_t want = (n + 1) / 2;
        size_t m = q_take(v, got, want < STEAL_MAX ? want : STEAL_MAX);
        if (!m) continue;
        for (size_t i = 1; i < m; i++) q_push(w, got[i]);
        if (m > 1 || n > m) wake_next(s); /* more than this worker can run now: pass it on */
        return got[0];
    }
    return 0;
}

static void wake_one(Sched *s) {
    plat_mutex_lock(s->lock);
    if (s->nwaiting) plat_cond_signal(s->work_cv);
    else if (s->wpolling) plat_poller_wake(atomic_load(&s->poller)); /* the idle worker waits in the poller */
    else atomic_store(&s->waking, false); /* nobody to wake (an idle worker polling): no one is on the way */
    plat_mutex_unlock(s->lock);
}

/* Every idle worker: to stop the world, or at the end. s->lock is held. */
static void wake_idle_locked(Sched *s) {
    plat_cond_broadcast(s->work_cv);
    if (s->wpolling) plat_poller_wake(atomic_load(&s->poller));
}

/* Make a locked process ready, on the calling worker's queue. Another worker
 * is woken only when this queue has a backlog: a process woken by a message is
 * usually best run right here, after the sender blocks. */
static void ready_locked(Sched *s, Process *p) {
    p->state = PROC_READY;
    p->busy_sleep = false;
    if (p->in_runq) return;
    p->in_runq = true;
    Worker *w = my_worker(s);
    size_t n = q_push(w, p->pid);
    /* At most one worker is woken at a time: while it is on its way, more
     * ready processes wake no one else; it takes them, and wakes the next
     * worker itself if it finds more than it can run (steal). Signalling one
     * per process made a million spawns 8 times slower on 18 threads than on
     * one. */
    if (n >= 2 || w != tls_worker) wake_next(s);
}

void sched_start(VM *vm, Process *p) {
    Sched *s = sched_of(vm);
    Process **sl = slot(s, p->pid, true);
    if (!sl) {
        fprintf(stderr, "mlwsvm: too many processes (the process table is full)\n");
        abort();
    }
    plat_lock(s->stripes[p->pid % PT_STRIPES]);
    *sl = p;
    p->published = true;
    plat_unlock(s->stripes[p->pid % PT_STRIPES]);
    if (p->quota[QUOTA_WALL] != UINT64_MAX) deadline_arm(s, p);
    plat_lock(p->lock);
    ready_locked(s, p);
    plat_unlock(p->lock);
}

/* ---- timers -------------------------------------------------------------------------
 *
 * A min-heap, by time, of the processes that wait with a timeout or sleep: one
 * entry for each at most (Process.timer_slot says where). An entry may be
 * early, never late: most waits end before their timeout does, and the next
 * one's is later, so a process that waits again leaves its entry where it is,
 * without taking a lock, and the entry is moved to the time meant (wake_at) if
 * it is ever reached. It goes when it is reached and the process does not
 * wait, or when the process ends. */

static void timers_changed(Sched *s) { atomic_store(&s->next_timer, s->timers.n ? s->timers.v[0].at : 0); }

static void timer_set(Sched *s, size_t i, Timer t) {
    s->timers.v[i] = t;
    t.p->timer_slot = (uint32_t)i;
}

static void timer_up(Sched *s, size_t i) {
    Timer t = s->timers.v[i];
    while (i > 0) {
        size_t parent = (i - 1) / 2;
        if (s->timers.v[parent].at <= t.at) break;
        timer_set(s, i, s->timers.v[parent]);
        i = parent;
    }
    timer_set(s, i, t);
}

static void timer_down(Sched *s, size_t i) {
    Timer t = s->timers.v[i];
    for (;;) {
        size_t l = 2 * i + 1, r = l + 1, m = l;
        if (l >= s->timers.n) break;
        if (r < s->timers.n && s->timers.v[r].at < s->timers.v[l].at) m = r;
        if (t.at <= s->timers.v[m].at) break;
        timer_set(s, i, s->timers.v[m]);
        i = m;
    }
    timer_set(s, i, t);
}

/* p, which is locked, is to wake at p->wake_at. */
static void timer_add(Sched *s, Process *p) {
    if (p->timer_at && p->timer_at <= p->wake_at) return;
    plat_mutex_lock(s->lock);
    Timer t = {p->wake_at, p->pid, p};
    if (p->timer_at) {
        s->timers.v[p->timer_slot] = t;
        timer_up(s, p->timer_slot);
    } else {
        VEC_PUSH(s->timers, t);
        timer_up(s, s->timers.n - 1);
        if (s->timers.n > s->timers_most) s->timers_most = s->timers.n;
    }
    p->timer_at = t.at;
    timers_changed(s);
    if (p->timer_slot == 0 && s->nidle > 0) plat_cond_signal(s->work_cv); /* a new earliest: an idle worker re-arms */
    if (p->timer_slot == 0 && s->wpolling) plat_poller_wake(atomic_load(&s->poller));
    plat_mutex_unlock(s->lock);
}

/* The entry of p, which is locked, goes; or moves to a later time, at. */
static void timer_move(Sched *s, Process *p, uint64_t at) {
    if (!p->timer_at) return;
    plat_mutex_lock(s->lock);
    size_t i = p->timer_slot;
    if (at) {
        s->timers.v[i].at = at;
        timer_down(s, i);
    } else {
        Timer last = s->timers.v[--s->timers.n];
        if (i < s->timers.n) {
            timer_set(s, i, last);
            timer_down(s, i);
            timer_up(s, last.p->timer_slot);
        }
    }
    p->timer_at = at;
    timers_changed(s);
    plat_mutex_unlock(s->lock);
}

/* Wake every process whose time has come, and tidy the top of the heap, until
 * what is there is still to come: the entry of a process that waits until
 * then, or of one that runs, and is likely to wait again. (That of one that
 * waits without a timeout goes: idle() must see that nothing will wake it.) */
static void timers_service(Sched *s, uint64_t now) {
    for (;;) {
        plat_mutex_lock(s->lock);
        if (!s->timers.n) {
            plat_mutex_unlock(s->lock);
            return;
        }
        Timer t = s->timers.v[0];
        plat_mutex_unlock(s->lock);
        Process *p = pin(s, t.pid);
        if (!p) continue; /* it has just ended: its entry went first */
        if (p->timer_at != t.at) { /* it has just moved */
            plat_unlock(p->lock);
            continue;
        }
        /* wake_at and deadline_set are only read once the process is not running */
        bool waits = p->state == PROC_SLEEPING || (p->state == PROC_WAITING && p->deadline_set) ||
                     (p->state == PROC_IOWAIT && p->fdwait.deadline);
        bool runs = p->state == PROC_RUNNING || p->state == PROC_READY;
        if (t.at > now && (runs || (waits && p->wake_at == t.at))) {
            plat_unlock(p->lock);
            return;
        }
        bool wake = waits && p->wake_at <= now, io = wake && p->state == PROC_IOWAIT;
        timer_move(s, p, waits && !wake ? p->wake_at : 0);
        if (io) p->fdwait.timed_out = true; /* an I/O timeout: the native runs again and reports it */
        if (wake) ready_locked(s, p);       /* recvt re-executes and sees that its deadline passed */
        if (io) s->io_waiting--;            /* only once it is queued: see idle() */
        plat_unlock(p->lock);
    }
}

uint64_t sched_timers_most(const VM *vm) { return vm->sched ? vm->sched->timers_most : 0; }

/* ---- wall-clock deadlines (quota 6) -------------------------------------------------
 *
 * A process with a deadline has an entry in a min-heap of its own, which it
 * leaves when it ends, so a deadline costs one entry for each live process
 * that has one. When it passes, the process is killed with E_QUOTA, as
 * `kill` kills: at once if it waits, at the end of its time slice if it runs
 * (a slice that goes straight on into the next, sched_fast_continue, does so
 * at most 64 times), when its call returns if it is in one on the I/O pool. */

static void deadlines_changed(Sched *s) {
    atomic_store(&s->next_deadline, s->deadlines.n ? s->deadlines.v[0].at : 0);
}

static void dl_set(Sched *s, size_t i, Deadline d) {
    s->deadlines.v[i] = d;
    d.p->dl_slot = (uint32_t)i + 1;
}

static void dl_up(Sched *s, size_t i) {
    Deadline d = s->deadlines.v[i];
    while (i > 0) {
        size_t parent = (i - 1) / 2;
        if (s->deadlines.v[parent].at <= d.at) break;
        dl_set(s, i, s->deadlines.v[parent]);
        i = parent;
    }
    dl_set(s, i, d);
}

static void dl_down(Sched *s, size_t i) {
    Deadline d = s->deadlines.v[i];
    for (;;) {
        size_t l = 2 * i + 1, r = l + 1, m = l;
        if (l >= s->deadlines.n) break;
        if (r < s->deadlines.n && s->deadlines.v[r].at < s->deadlines.v[l].at) m = r;
        if (d.at <= s->deadlines.v[m].at) break;
        dl_set(s, i, s->deadlines.v[m]);
        i = m;
    }
    dl_set(s, i, d);
}

/* Takes entry i out (under dl_lock). */
static void dl_remove(Sched *s, size_t i) {
    s->deadlines.v[i].p->dl_slot = 0;
    Deadline last = s->deadlines.v[--s->deadlines.n];
    if (i == s->deadlines.n) return;
    dl_set(s, i, last);
    dl_down(s, i);
    dl_up(s, last.p->dl_slot - 1);
}

/* Enters p's deadline, quota[QUOTA_WALL], or moves its entry earlier. */
static void deadline_arm(Sched *s, Process *p) {
    plat_mutex_lock(s->dl_lock);
    uint64_t at = p->quota[QUOTA_WALL];
    if (p->dl_slot) {
        s->deadlines.v[p->dl_slot - 1].at = at;
        dl_up(s, p->dl_slot - 1);
    } else {
        Deadline d = {at, p};
        VEC_PUSH(s->deadlines, d);
        dl_up(s, s->deadlines.n - 1);
    }
    bool first = p->dl_slot == 1;
    deadlines_changed(s);
    plat_mutex_unlock(s->dl_lock);
    if (!first) return;
    plat_mutex_lock(s->lock); /* a new earliest: an idle worker re-arms (idle reads next_deadline under this lock) */
    if (s->nidle > 0) plat_cond_signal(s->work_cv);
    if (s->wpolling) plat_poller_wake(atomic_load(&s->poller));
    plat_mutex_unlock(s->lock);
}

/* An ending process leaves the heap. */
static void deadline_drop(Sched *s, Process *p) {
    plat_mutex_lock(s->dl_lock);
    if (p->dl_slot) {
        dl_remove(s, p->dl_slot - 1);
        deadlines_changed(s);
    }
    plat_mutex_unlock(s->dl_lock);
}

static bool kill_locked(Process *t, const char *code, const char *msg);
static void finish(Sched *s, Process *p, bool failed);

static void deadline_kill_msg(const Process *t, char *msg, size_t n) {
    snprintf(msg, n, "its wall-clock deadline (quota 6) passed");
    (void)t;
}

/* Kills each process whose deadline has passed. */
static void deadlines_service(Sched *s, uint64_t now) {
    for (;;) {
        plat_mutex_lock(s->dl_lock);
        if (!s->deadlines.n || s->deadlines.v[0].at > now) {
            plat_mutex_unlock(s->dl_lock);
            return;
        }
        uint64_t pid = s->deadlines.v[0].p->pid; /* (valid while it is in the heap) */
        dl_remove(s, 0);
        deadlines_changed(s);
        plat_mutex_unlock(s->dl_lock);
        Process *t = pin(s, pid);
        if (!t) continue;
        char msg[96];
        deadline_kill_msg(t, msg, sizeof msg);
        bool live = is_live(t) && !t->kill_req;
        if (live) t->wall_stopped = true;
        bool claimed = live && kill_locked(t, "E_QUOTA", msg);
        plat_unlock(t->lock);
        if (claimed) finish(s, t, true);
    }
}

/* What a process killed because one linked to it failed ends with: E_LINKED,
 * or E_QUOTA if its own deadline has passed too (processes that share a
 * deadline end at once, in any order, and each should say why). */
static const char *linked_code(Process *t, char *msg, size_t n) {
    if (t->quota[QUOTA_WALL] != UINT64_MAX && plat_now_ns() >= t->quota[QUOTA_WALL]) {
        deadline_kill_msg(t, msg, n);
        t->wall_stopped = true;
        return "E_QUOTA";
    }
    return "E_LINKED";
}

/* ---- messages ---------------------------------------------------------------- */

static void frag_reset(Process *f) { /* drop what a trapped copy left behind */
    gc_free_list(f->heap);
    f->heap = NULL;
    f->heap_bytes = f->objects_allocated = 0;
}

static InMsg frag_take(Process *f, Word v, uint8_t tag) {
    InMsg m = {v, tag, f->heap, f->heap_bytes, f->objects_allocated};
    f->heap = NULL;
    f->heap_bytes = f->objects_allocated = 0;
    return m;
}

static bool accepts(const Process *to) { return is_live(to) && !to->kill_req; }

static void push_locked(Sched *s, Process *to, const InMsg *m) {
    VEC_PUSH(to->inbox, *m);
    to->mcount++;
    if (to->state == PROC_WAITING) ready_locked(s, to);
}

/* Put a message in a process's inbox, or free it if the process is gone. */
static void deliver(Sched *s, uint64_t pid, InMsg *m) {
    Process *to = pin(s, pid);
    if (to && accepts(to)) push_locked(s, to, m);
    else gc_free_list(m->objs);
    if (to) plat_unlock(to->lock);
}

/* Back-pressure: a connection's carrier with more than NODE_BUSY bytes of
 * frames to write makes a process sending to it wait after its send (as
 * Erlang's busy_dist_port), until it has written all but NODE_FREE: then
 * sched_node_written wakes the senders. BUSY_WAIT_NS bounds a wait no one
 * ends (a carrier stuck on a slow network wakes them as it writes). */
#define NODE_BUSY ((uint64_t)1 << 20)
#define NODE_FREE (NODE_BUSY / 2)
#define BUSY_WAIT_NS (100 * (uint64_t)1000000)

static bool has_pid(const PidVec *v, uint64_t pid); /* (below) */

/* Tell senders waiting for carrier that it has room. */
static void busy_wake(Sched *s, PidVec *v, uint64_t carrier) {
    for (size_t i = 0; i < v->n; i++) {
        Process *t = pin(s, v->v[i]);
        if (!t) continue;
        uint64_t want = carrier;
        if (atomic_compare_exchange_strong(&t->busy_on, &want, 0)) {
            if (t->busy_sleep) ready_locked(s, t);
            else t->busy_woken = true; /* (it has not slept yet: SLICE_BUSY goes on) */
        }
        plat_unlock(t->lock);
    }
    VEC_FREE(*v);
}

void sched_set_carries(VM *vm, uint64_t carrier, uint32_t node) {
    Process *t = pin(vm->sched, carrier);
    if (!t) return;
    t->carries = node;
    plat_unlock(t->lock);
}

void sched_node_written(Process *p, uint64_t n) {
    plat_lock(p->lock);
    NodeStats *st = node_stats_of(p->vm, p->carries);
    if (st) atomic_fetch_add(&st->bytes_out, n);
    p->qbytes = p->qbytes > n ? p->qbytes - n : 0;
    PidVec v = {0};
    if (p->qbytes <= NODE_FREE && p->busy_senders.n) {
        v = p->busy_senders;
        memset(&p->busy_senders, 0, sizeof v);
    }
    plat_unlock(p->lock);
    busy_wake(p->vm->sched, &v, p->pid);
}

/* ---- connecting when a message needs it ----
 * A send or proc.call to a node that is not connected, but has been (its
 * address or name is known), waits while std.node's dialer connects to it, and
 * then runs again, as a send waits for an Erlang auto-connect: so it keeps its
 * order with the sender's other messages. The sender waits as for a busy
 * connection (SLICE_BUSY), its busy_on a DIAL_TOKEN, and goes on when the
 * connection comes or the try fails (sched_dial_done), or after BUSY_WAIT_NS,
 * when it simply looks again. A try that failed is not made again for
 * DIAL_AGAIN_NS: a send meanwhile is dropped, as to a node not connected.
 * A try is over when the connection comes, and the dialer's word on it may be
 * later than that: the connection may have gone again, with the dialer's
 * process killed before it could say that it went well, and the next try begun.
 * So each try has a number, and what is said of one that is over is ignored. */
#define DIAL_TOKEN(n) ((uint64_t)1 << 63 | (n))
#define DIAL_AGAIN_NS 1000000000ull

static uint32_t self_node(VM *vm); /* (below) */
static uint64_t carrier_of(VM *vm, uint32_t node);

static bool dialable_locked(VM *vm, uint32_t n) {
    return (vm->node_addrs && vm->node_addrs[n].host) || (vm->node_names && vm->node_names[n]);
}

/* Whether p, sending to node n, which was not connected, is to send again: once
 * it is connected (and the dialer is asked to, if nobody has). */
static bool dial_wait(Process *p, uint32_t n) {
    VM *vm = p->vm;
    uint64_t dialer = atomic_load(&vm->node_dialer);
    if (p->cb_base || !dialer || !atomic_load(&vm->node_autoconnect) || !n || n > 65535 || n == self_node(vm)) return false;
    bool start = false, wait = false;
    plat_lock(vm->lock);
    if (carrier_of(vm, n)) { /* it came meanwhile: send again at once */
        plat_unlock(vm->lock);
        atomic_store(&p->busy_on, 0);
        return true;
    }
    if (!vm->node_dial) vm->node_dial = xcalloc(65536, sizeof *vm->node_dial);
    if (!vm->node_try) vm->node_try = xcalloc(65536, sizeof *vm->node_try);
    uint64_t try_no = 0;
    if (dialable_locked(vm, n)) {
        uint64_t st = vm->node_dial[n];
        if (st == NODE_DIALING) wait = true;
        else if (!st || plat_now_ns() - st >= DIAL_AGAIN_NS) {
            vm->node_dial[n] = NODE_DIALING;
            vm->node_try[n] = try_no = ++vm->node_tries;
            start = wait = true;
        }
    }
    if (wait) {
        atomic_store(&p->busy_on, DIAL_TOKEN(n));
        struct DialWait w = {n, p->pid};
        VEC_PUSH(vm->dial_waiters, w);
    }
    plat_unlock(vm->lock);
    if (start) { /* [n, try] to the dialer */
        Process *f = my_frag(vm->sched);
        frag_reset(f);
        ObjList *l = list_new(f, 2);
        list_push(f, l, (Word){.i = n}, T_I64);
        list_push(f, l, (Word){.u = try_no}, T_I64);
        InMsg m = frag_take(f, (Word){.r = &l->h}, T_R);
        deliver(vm->sched, dialer, &m);
    }
    return wait;
}

static void busy_wake(Sched *s, PidVec *v, uint64_t carrier);

void sched_dial_done(VM *vm, uint32_t n, uint64_t try_no, bool ok) {
    if (!n || n > 65535) return;
    PidVec v = {0};
    plat_lock(vm->lock);
    if (try_no && (!vm->node_dial || vm->node_dial[n] != NODE_DIALING || vm->node_try[n] != try_no)) { /* over already */
        plat_unlock(vm->lock);
        return;
    }
    if (vm->node_dial) vm->node_dial[n] = ok ? 0 : (plat_now_ns() | 2);
    for (size_t i = 0; i < vm->dial_waiters.n; i++)
        if (vm->dial_waiters.v[i].node == n) {
            VEC_PUSH(v, vm->dial_waiters.v[i].pid);
            vm->dial_waiters.v[i--] = vm->dial_waiters.v[--vm->dial_waiters.n];
        }
    plat_unlock(vm->lock);
    if (vm->sched) busy_wake(vm->sched, &v, DIAL_TOKEN(n));
    else VEC_FREE(v);
}

/* A frame for a node's carrier, counted in what it has to write. */
static void deliver_frame(Sched *s, uint64_t carrier, InMsg *m) {
    uint64_t len = ((const ObjBytes *)m->v.r)->len;
    Process *to = pin(s, carrier);
    if (to && accepts(to)) {
        push_locked(s, to, m);
        to->qbytes += len;
    } else {
        gc_free_list(m->objs);
    }
    if (to) plat_unlock(to->lock);
}

/* The name a PID_NAMED pid stands for, into buf; false if it is no such pid. */
static bool pid_name(VM *vm, uint64_t pid, char *buf) {
    uint64_t id = pid & (PID_NAMED - 1);
    plat_lock(vm->lock);
    bool ok = id && id <= vm->pid_names.n;
    if (ok) snprintf(buf, PID_NAME_MAX + 1, "%s", vm->pid_names.v[id - 1]);
    plat_unlock(vm->lock);
    return ok;
}

/* The process here that has the name a PID_NAMED pid of this VM stands for, or 0. */
static uint64_t named_here(VM *vm, uint64_t pid) {
    char name[PID_NAME_MAX + 1];
    return pid_name(vm, pid, name) ? sched_whereis(vm, name) : 0;
}

/* A message for another node goes to its carrier as the frame for the wire,
 * made here: so it is copied once, as bytes, and what cannot be sent is the
 * sender's error. The carrier's mailbox limit holds as for any send. */
static void send_far(Process *p, uint64_t carrier, uint64_t pid, Word v, uint8_t tag) {
    Sched *s = p->vm->sched;
    Process *f = my_frag(s);
    frag_reset(f);
    ObjBytes *fr;
    if (pid & PID_NAMED) { /* (to a name there: resolved where it arrives) */
        char name[PID_NAME_MAX + 1];
        if (!pid_name(p->vm, pid, name)) return;
        fr = node_named_frame(p, f, name, v, tag);
    } else {
        fr = node_message_frame(p, f, pid, v, tag);
    }
    uint64_t len = fr->len;
    InMsg m = frag_take(f, (Word){.r = &fr->h}, T_R);
    Process *to = pin(s, carrier);
    if (!to || !accepts(to)) {
        if (to) plat_unlock(to->lock);
        gc_free_list(m.objs);
        return;
    }
    if (to->mcount >= to->quota[QUOTA_MAILBOX]) {
        plat_unlock(to->lock);
        gc_free_list(m.objs);
        vm_trap(p, "E_QUOTA", "mailbox of process %llu (node %u's connection) is full", (unsigned long long)carrier,
                (unsigned)(pid >> NODE_SHIFT));
    }
    push_locked(s, to, &m);
    to->qbytes += len;
    NodeStats *st = node_stats_of(p->vm, (uint32_t)(pid >> NODE_SHIFT));
    if (st) atomic_fetch_add(&st->sent, 1);
    if (to->qbytes > NODE_BUSY && !p->cb_base) { /* (the store is seen by whoever takes the list, under the lock) */
        atomic_store(&p->busy_on, carrier);
        if (!has_pid(&to->busy_senders, p->pid)) VEC_PUSH(to->busy_senders, p->pid);
        if (st) atomic_fetch_add(&st->waits, 1);
    }
    plat_unlock(to->lock);
}

bool sched_send(Process *p, uint64_t pid, Word v, uint8_t tag) {
    proc_reach(p, "send");
    Sched *s = p->vm->sched;
    uint64_t node = pid >> NODE_SHIFT;
    if (node) { /* a pid that names a node */
        VM *vm = p->vm;
        if (node == __atomic_load_n(&vm->node_self, __ATOMIC_ACQUIRE)) {
            pid &= ((uint64_t)1 << NODE_SHIFT) - 1;
        } else {
            uint64_t carrier = carrier_of(vm, (uint32_t)node); /* (a pid's node is 16 bits) */
            if (!carrier) { /* not connected: dropped, as to no such process; or sent once it is */
                return dial_wait(p, (uint32_t)node);
            }
            send_far(p, carrier, pid, v, tag);
            return false;
        }
    }
    if (pid & PID_NAMED && !(pid = named_here(p->vm, pid))) return false; /* a name nobody has here: dropped */
    InMsg m = {v, tag, NULL, 0, 0};
    Process *to = pin(s, pid);
    if (to && accepts(to) && to->mcount < to->quota[QUOTA_MAILBOX] && type_is_ref(tag) && v.r) {
        /* Copy outside the lock (copying can trap), then look again: the
         * receiver may have finished, or filled up, meanwhile. */
        plat_unlock(to->lock);
        Process *f = my_frag(s);
        frag_reset(f);
        m = frag_take(f, msg_copy(p, f, v, tag), tag);
        to = pin(s, pid);
    }
    if (!to || !accepts(to)) { /* finished or unknown: dropped */
        if (to) plat_unlock(to->lock);
        gc_free_list(m.objs);
        return false;
    }
    if (to->mcount >= to->quota[QUOTA_MAILBOX]) {
        plat_unlock(to->lock);
        gc_free_list(m.objs);
        vm_trap(p, "E_QUOTA", "mailbox of process %llu is full", (unsigned long long)pid);
    }
    push_locked(s, to, &m);
    plat_unlock(to->lock);
    return false;
}

static void take_inbox_locked(Process *p) {
    if (!p->inbox.n) return;
    for (size_t i = 0; i < p->inbox.n; i++) {
        InMsg *in = &p->inbox.v[i];
        if (in->objs || in->bytes || in->nobjs) gc_adopt(p, in->objs, in->bytes, in->nobjs);
        Message m = {in->v, in->tag};
        VEC_PUSH(p->mbox, m);
    }
    p->inbox.n = 0;
}

void sched_take_inbox(Process *p) {
    plat_lock(p->lock);
    take_inbox_locked(p);
    plat_unlock(p->lock);
}

/* ---- exits, links, monitors, kill ------------------------------------------- */

static void report_unobserved(VM *vm, Process *p) {
    StrBuf b = {0};
    sb_printf(&b, "process %llu (%s) failed: [%s] %s\n%s", (unsigned long long)p->pid,
              p->entry ? p->entry->name : "?", p->err.code, p->err.msg, p->backtrace.s ? p->backtrace.s : "");
    plat_lock(vm->out_lock);
    if (vm->err_out) vm->err_out(vm->err_ctx, b.s, b.n);
    else fputs(b.s, stderr);
    plat_unlock(vm->out_lock);
    sb_free(&b);
}

static void send_down(Sched *s, uint64_t watcher, Process *dead, bool failed) {
    Process *f = my_frag(s);
    frag_reset(f);
    ObjStruct *d = struct_new(f, &VM_DOWN_DEF);
    d->fields[DOWNF_PID].i = (int64_t)dead->pid;
    d->fields[DOWNF_EXIT].i = dead->exit_code;
    if (failed) {
        d->fields[DOWNF_CODE].r = str_new(f, dead->err.code, strlen(dead->err.code));
        d->fields[DOWNF_MESSAGE].r = str_new(f, dead->err.msg, strlen(dead->err.msg));
    }
    InMsg m = frag_take(f, (Word){.r = d}, T_R);
    deliver(s, watcher, &m);
}

static void unlink_pid(PidVec *v, uint64_t pid) {
    for (size_t i = 0; i < v->n; i++)
        if (v->v[i] == pid) v->v[i--] = v->v[--v->n];
}

/* Kill a locked, live process. A process running on this thread stops at its
 * next instruction, one running on another thread at the end of its time
 * slice; any other is claimed (marked failed) and the caller must finish it:
 * returns true then. */
static bool kill_locked(Process *t, const char *code, const char *msg) {
    if (!strcmp(code, "E_KILLED")) t->killed = true;
    if (t->state == PROC_RUNNING || t->state == PROC_NATIVE) { /* in a blocking call: stops when it returns */
        if (tls_worker && tls_worker->current == t) {
            snprintf(t->err.code, sizeof t->err.code, "%s", code);
            snprintf(t->err.msg, sizeof t->err.msg, "%s", msg);
            t->kill_pending = true;
        } else if (!t->kill_req) {
            t->kill_req = true;
            snprintf(t->kill_code, sizeof t->kill_code, "%s", code);
            snprintf(t->kill_msg, sizeof t->kill_msg, "%s", msg);
        }
        return false;
    }
    snprintf(t->err.code, sizeof t->err.code, "%s", code);
    snprintf(t->err.msg, sizeof t->err.msg, "%s", msg);
    t->backtrace.n = 0; /* no backtrace: it was stopped from outside */
    if (t->backtrace.s) t->backtrace.s[0] = 0;
    if (t->state == PROC_IOWAIT) t->vm->sched->io_waiting--;
    if (t->state == PROC_PAUSED) t->vm->sched->npaused--;
    t->state = PROC_FAILED;
    return true;
}

static void record_exit(VM *vm, Process *p, bool failed) {
    ExitRecord r;
    memset(&r, 0, sizeof r);
    r.pid = p->pid;
    r.entry = p->entry ? p->entry->name : "?";
    r.failed = failed;
    if (failed) snprintf(r.code, sizeof r.code, "%s", p->err.code);
    r.exit_code = p->exit_code;
    r.insns = p->insns;
    r.cpu_ns = p->cpu_ns;
    r.ended_ns = plat_now_ns();
    r.prog = p->prog ? (int32_t)p->prog->id : -1;
    r.main = p->prog && p->prog->main == p;
    if (vm->exits.n < 64) {
        VEC_PUSH(vm->exits, r);
    } else {
        vm->exits.v[vm->exits_next] = r;
        vm->exits_next = (vm->exits_next + 1) % vm->exits.n;
    }
}

static bool has_pid(const PidVec *v, uint64_t pid) {
    for (size_t i = 0; i < v->n; i++)
        if (v->v[i] == pid) return true;
    return false;
}

/* ---- across nodes ------------------------------------------------------------------ *
 * link, monitor and proc.call take a pid of another node (std.node) as one of
 * this VM. Each side keeps the other's pids as they are named on the wire, with
 * their node's number: Process.rlinks, rmonitors and rwatch. What one side must
 * tell the other goes as a control frame, [null, kind, ...], to the process
 * that carries that node's connection (VM.node_route), which writes it; at the
 * far end the reader gives it to sched_node_control. When a connection goes,
 * sched_node_down treats every process over there as failed with E_NODE_DOWN. */

enum { NC_LINK = 3, NC_UNLINK, NC_EXIT, NC_MONITOR, NC_DOWN, NC_REPLY, NC_NOPROC, NC_KILL, NC_ALIVE };

static uint32_t self_node(VM *vm) { return __atomic_load_n(&vm->node_self, __ATOMIC_ACQUIRE); }

/* The node a pid names, if not this VM: 0 for this one (whose number, if the
 * pid has it, is taken off). */
static uint32_t far_node(VM *vm, uint64_t *pid) {
    uint32_t n = (uint32_t)(*pid >> NODE_SHIFT);
    if (n && n == self_node(vm)) *pid &= PID_LOCAL, n = 0;
    return n;
}

static uint64_t carrier_of(VM *vm, uint32_t node) {
    const uint64_t *route = vm_node_routes(vm);
    return route && node <= 65535 ? __atomic_load_n(&route[node], __ATOMIC_ACQUIRE) : 0;
}

/* A pid of this VM as other nodes name it. */
static uint64_t global_pid(VM *vm, uint64_t pid) { return pid | (uint64_t)self_node(vm) << NODE_SHIFT; }

/* Send the frame [kind, w...] to a node's carrier, made in f (this thread's
 * scratch process; w may be anyone's, and what cannot be sent is who's
 * error). Dropped if the node is not connected, as a message to it is. */
static void ctl_send_by(VM *vm, Process *who, Process *f, uint32_t node, int kind, int n, const Word *w, const uint8_t *t) {
    uint64_t carrier = carrier_of(vm, node);
    if (!carrier) return; /* (f is reset by its next user) */
    ObjBytes *fr = node_control_frame(who, f, kind, n, w, t);
    InMsg m = frag_take(f, (Word){.r = &fr->h}, T_R);
    deliver_frame(vm->sched, carrier, &m);
}

/* The VM's own, which are always sendable. */
static void ctl_send(VM *vm, Process *f, uint32_t node, int kind, int n, const Word *w, const uint8_t *t) {
    ctl_send_by(vm, f, f, node, kind, n, w, t);
}

/* [kind, to, a]: link, unlink, monitor and kill (a: the asker), noproc (a: the call's id) */
static void ctl_pair(VM *vm, int kind, uint64_t to, uint64_t a) {
    Process *f = my_frag(vm->sched);
    frag_reset(f);
    Word w[2] = {{.u = to}, {.u = a}};
    uint8_t t[2] = {T_I64, T_I64};
    ctl_send(vm, f, (uint32_t)(to >> NODE_SHIFT), kind, 2, w, t);
}

/* [kind, to, from, exit, code, message]: exit (from failed) and down (from
 * ended; code and message null for a normal end). */
static void ctl_end(VM *vm, int kind, uint64_t to, uint64_t from, int64_t exit, const char *code, const char *msg) {
    Process *f = my_frag(vm->sched);
    frag_reset(f);
    Word w[5] = {{.u = to}, {.u = from}, {.i = exit},
                 {.r = code ? str_new(f, code, strlen(code)) : NULL}, {.r = msg ? str_new(f, msg, strlen(msg)) : NULL}};
    uint8_t t[5] = {T_I64, T_I64, T_I64, T_R, T_R};
    ctl_send(vm, f, (uint32_t)(to >> NODE_SHIFT), kind, 5, w, t);
}

/* A Down for a process here, about a pid it watches on another node. */
static void down_far(Sched *s, uint64_t watcher, uint64_t pid, int64_t exit, const char *code, size_t cn,
                     const char *msg, size_t mn) {
    Process *f = my_frag(s);
    frag_reset(f);
    ObjStruct *d = struct_new(f, &VM_DOWN_DEF);
    d->fields[DOWNF_PID].u = pid;
    d->fields[DOWNF_EXIT].i = exit;
    if (code) d->fields[DOWNF_CODE].r = str_new(f, code, cn);
    if (msg) d->fields[DOWNF_MESSAGE].r = str_new(f, msg, mn);
    InMsg m = frag_take(f, (Word){.r = d}, T_R);
    deliver(s, watcher, &m);
}

static void unregister_all(VM *vm, Process *p); /* std.proc, below */

static void finish(Sched *s, Process *p, bool failed);

/* Stop every process of a program whose main has ended (as a run stops its
 * processes when it ends): their monitors in other programs see E_KILLED. */
static void end_program(Sched *s, const Program *prog) {
    uint64_t end = vm_pid_end(s->vm);
    for (uint64_t pid = 1; pid < end; pid++) {
        Process *t = pin(s, pid);
        if (!t) continue;
        bool claimed = t->prog == prog && t != prog->main && is_live(t) &&
                       kill_locked(t, "E_KILLED", "its program's main process ended");
        plat_unlock(t->lock);
        if (claimed) finish(s, t, true);
    }
}

/* A process has ended (on this thread, or claimed by kill_locked): notify its
 * monitors, take linked processes down with a failing one, and free it unless
 * it is main (freed by its runner, after collecting statistics; or here, for
 * mlwsvm serve's programs, with how it ended kept in its Program). */
static void finish(Sched *s, Process *p, bool failed) {
    VM *vm = p->vm;
    if (p->quota[QUOTA_WALL] != UINT64_MAX) deadline_drop(s, p); /* (dl_slot is read under dl_lock: others move it) */
    if (atomic_load_explicit(&vm->sig_traps, memory_order_relaxed)) natives_signals_ended(vm, p->pid); /* its traps go */
    proc_write_line_out(p); /* (it is not running: this thread may) */
    plat_lock(p->lock);
    p->state = failed ? PROC_FAILED : PROC_DONE;
    timer_move(s, p, 0); /* (before it is freed: the timers hold it) */
    PidVec links = p->links, mons = p->monitors, rlinks = p->rlinks, rmons = p->rmonitors, busy = p->busy_senders;
    memset(&p->busy_senders, 0, sizeof p->busy_senders);
    memset(&p->links, 0, sizeof p->links);
    memset(&p->monitors, 0, sizeof p->monitors);
    memset(&p->rlinks, 0, sizeof p->rlinks);
    memset(&p->rmonitors, 0, sizeof p->rmonitors);
    plat_unlock(p->lock);
    plat_lock(vm->lock);
    vm->live--;
    record_exit(vm, p, failed);
    plat_unlock(vm->lock);
    /* Before the Downs: whoever restarts a service can open its port and files
     * again at once, so close the dead process's now, not when it is freed. */
    heap_release_foreign(p);
    busy_wake(s, &busy, p->pid); /* a connection's carrier that ends: its senders go on */
    if (p->names.n) unregister_all(vm, p); /* before the Downs: a restarted service can take its name again */
    for (size_t i = 0; i < mons.n; i++) send_down(s, mons.v[i], p, failed);
    /* On other nodes: a Down for each watcher; linked processes are told to
     * fail with this one, or that the link is gone. */
    uint64_t me = rlinks.n || rmons.n ? global_pid(vm, p->pid) : 0;
    for (size_t i = 0; i < rmons.n; i++)
        ctl_end(vm, NC_DOWN, rmons.v[i], me, p->exit_code, failed ? p->err.code : NULL, failed ? p->err.msg : NULL);
    for (size_t i = 0; i < rlinks.n; i++) {
        if (failed) ctl_end(vm, NC_EXIT, rlinks.v[i], me, p->exit_code, p->err.code, p->err.msg);
        else ctl_pair(vm, NC_UNLINK, rlinks.v[i], me);
    }
    bool observed = mons.n > 0 || links.n > 0 || rmons.n > 0 || rlinks.n > 0;
    /* Linked processes die with a failing one; a normal exit just unlinks. */
    for (size_t i = 0; i < links.n; i++) {
        Process *l = pin(s, links.v[i]);
        if (!l) continue;
        unlink_pid(&l->links, p->pid);
        bool claimed = false;
        if (failed && is_live(l)) {
            char msg[256];
            snprintf(msg, sizeof msg, "linked process %llu failed: %s", (unsigned long long)p->pid, p->err.code);
            claimed = kill_locked(l, linked_code(l, msg, sizeof msg), msg);
        }
        plat_unlock(l->lock);
        if (claimed) finish(s, l, true);
    }
    VEC_FREE(links);
    VEC_FREE(mons);
    VEC_FREE(rlinks);
    VEC_FREE(rmons);
    bool is_main = p->prog && p->prog->main == p;
    /* Killed (E_KILLED), or stopped by its deadline: stopped on purpose, not
     * a failure of its own to bring to anyone's notice. A link's E_LINKED is still told: it
     * carries the failure that began it. */
    bool killed = (p->killed && !strcmp(p->err.code, "E_KILLED")) || (p->wall_stopped && !strcmp(p->err.code, "E_QUOTA"));
    if (failed && !observed && !is_main && !killed) report_unobserved(vm, p);
    if (!is_main) {
        proc_free(p);
    } else if (atomic_fetch_sub(&vm->progs_live, 1) == 1) { /* the last program has ended: so does the run */
        plat_mutex_lock(s->lock);
        s->done = true;
        wake_idle_locked(s);
        plat_cond_broadcast(s->resume_cv);
        plat_cond_broadcast(s->stw_cv);
        plat_mutex_unlock(s->lock);
    } else {
        end_program(s, p->prog); /* a program ends with its main; the others run on */
    }
    if (is_main && p->prog->free_main) {
        Program *pr = p->prog;
        plat_lock(vm->lock); /* (the monitor reads it) */
        pr->ended = failed ? PROC_FAILED : PROC_DONE;
        pr->exit_code = p->exit_code;
        if (failed) {
            memcpy(pr->err_code, p->err.code, sizeof pr->err_code);
            memcpy(pr->err_msg, p->err.msg, sizeof pr->err_msg);
        }
        pr->main = NULL;
        plat_unlock(vm->lock);
        proc_free(p);
    }
}

void sched_kill(Process *p, uint64_t pid, const char *code, const char *msg) {
    Sched *s = p->vm->sched;
    if (far_node(p->vm, &pid)) { /* its node kills it (as E_KILLED); dropped if that node is not connected */
        ctl_pair(p->vm, NC_KILL, pid, global_pid(p->vm, p->pid));
        return;
    }
    Process *t = pin(s, pid);
    if (!t) return;
    bool claimed = is_live(t) && kill_locked(t, code, msg);
    plat_unlock(t->lock);
    if (claimed) finish(s, t, true);
}

bool sched_alive(VM *vm, uint64_t pid) {
    Process *t = pin(vm->sched, pid);
    if (!t) return false;
    bool r = is_live(t) && !t->kill_req; /* a pending kill counts as dead already */
    plat_unlock(t->lock);
    return r;
}

/* link to a process on another node: both sides keep the other's pid, and a
 * failure on either side is sent across (NC_EXIT). */
static void link_far(Process *p, uint32_t node, uint64_t pid) {
    VM *vm = p->vm;
    if (!self_node(vm) || !carrier_of(vm, node))
        vm_trap(p, "E_NODE_DOWN", "link to process %llu on node %u, which is not connected",
                (unsigned long long)(pid & PID_LOCAL), node);
    plat_lock(p->lock);
    bool had = has_pid(&p->rlinks, pid);
    if (!had) VEC_PUSH(p->rlinks, pid);
    plat_unlock(p->lock);
    if (had) return;
    /* Look again: a connection that went before the link was kept was not
     * there to see it (sched_node_down clears the route, then looks). */
    if (!carrier_of(vm, node)) {
        plat_lock(p->lock);
        unlink_pid(&p->rlinks, pid);
        plat_unlock(p->lock);
        vm_trap(p, "E_NODE_DOWN", "link to process %llu on node %u, which is not connected",
                (unsigned long long)(pid & PID_LOCAL), node);
    }
    ctl_pair(vm, NC_LINK, pid, global_pid(vm, p->pid));
}

void sched_link(Process *p, uint64_t pid) {
    Sched *s = p->vm->sched;
    uint32_t node = far_node(p->vm, &pid);
    if (node) {
        link_far(p, node, pid);
        return;
    }
    Process *t = pin(s, pid);
    if (!t || !is_live(t) || t->kill_req) {
        if (t) plat_unlock(t->lock);
        vm_trap(p, "E_NOPROC", "link to process %llu, which does not exist or has finished", (unsigned long long)pid);
    }
    if (t == p) {
        plat_unlock(t->lock);
        return;
    }
    /* The target's side first: if it dies before our side is added, it still
     * finds us (and our stale link to it is harmless). */
    if (!has_pid(&t->links, p->pid)) VEC_PUSH(t->links, p->pid);
    plat_unlock(t->lock);
    sched_add_link(p, pid);
}

void sched_add_link(Process *p, uint64_t pid) {
    plat_lock(p->lock);
    if (!has_pid(&p->links, pid)) VEC_PUSH(p->links, pid);
    plat_unlock(p->lock);
}

/* Take the pids of one node out of v: how many went. */
static size_t drop_node(PidVec *v, uint32_t node) {
    size_t k = 0;
    for (size_t i = 0; i < v->n; i++)
        if ((uint32_t)(v->v[i] >> NODE_SHIFT) == node) v->v[i--] = v->v[--v->n], k++;
    return k;
}

static bool drop_one(PidVec *v, uint64_t pid) {
    for (size_t i = 0; i < v->n; i++)
        if (v->v[i] == pid) {
            v->v[i] = v->v[--v->n];
            return true;
        }
    return false;
}

/* A Down at once, for a process that cannot be watched. */
static void down_now(Process *p, uint64_t pid, const char *code, const char *msg) {
    sched_take_inbox(p); /* the Down goes after messages already delivered */
    ObjStruct *d = struct_new(p, &VM_DOWN_DEF);
    d->fields[DOWNF_PID].u = pid;
    d->fields[DOWNF_CODE].r = str_new(p, code, strlen(code));
    d->fields[DOWNF_MESSAGE].r = str_new(p, msg, strlen(msg));
    Message m = {{.r = d}, T_R};
    VEC_PUSH(p->mbox, m);
    p->mcount++;
}

void sched_monitor(Process *p, uint64_t pid) {
    Sched *s = p->vm->sched;
    VM *vm = p->vm;
    uint32_t node = far_node(vm, &pid);
    if (node) { /* the far side keeps the watcher (NC_MONITOR), and this one what it watches */
        if (!self_node(vm) || !carrier_of(vm, node)) {
            char msg[64];
            snprintf(msg, sizeof msg, "node %u is not connected", node);
            down_now(p, pid, "E_NODE_DOWN", msg);
            return;
        }
        plat_lock(p->lock);
        VEC_PUSH(p->rwatch, pid);
        plat_unlock(p->lock);
        if (!carrier_of(vm, node)) { /* it went meanwhile (as for link_far) */
            plat_lock(p->lock);
            bool mine = drop_one(&p->rwatch, pid);
            plat_unlock(p->lock);
            if (mine) { /* (else sched_node_down took it, and sends the Down) */
                char msg[64];
                snprintf(msg, sizeof msg, "node %u is not connected", node);
                down_now(p, pid, "E_NODE_DOWN", msg);
            }
            return;
        }
        ctl_pair(vm, NC_MONITOR, pid, global_pid(vm, p->pid));
        return;
    }
    Process *t = pin(s, pid);
    if (t && is_live(t) && !t->kill_req) {
        VEC_PUSH(t->monitors, p->pid);
        plat_unlock(t->lock);
        return;
    }
    if (t) plat_unlock(t->lock);
    down_now(p, pid, "E_NOPROC", "no such process");
}

void sched_node_down(VM *vm, uint32_t node) {
    Sched *s = vm->sched;
    uint64_t end = vm_pid_end(vm);
    char why[96];
    snprintf(why, sizeof why, "node %u went down", node);
    for (uint64_t pid = 1; pid < end; pid++) {
        Process *t = pin(s, pid);
        if (!t) continue;
        if (!is_live(t)) {
            plat_unlock(t->lock);
            continue;
        }
        drop_node(&t->rmonitors, node);
        bool linked = drop_node(&t->rlinks, node) > 0;
        PidVec gone = {0}; /* what it watched there */
        for (size_t i = 0; i < t->rwatch.n; i++)
            if ((uint32_t)(t->rwatch.v[i] >> NODE_SHIFT) == node) VEC_PUSH(gone, t->rwatch.v[i]);
        drop_node(&t->rwatch, node);
        if (t->call_id && t->call_node == node && !t->reply_ready) { /* its proc.call there */
            t->reply = (InMsg){0};
            t->reply_err = "E_NODE_DOWN";
            t->reply_ready = true;
            if (t->state == PROC_WAITING) ready_locked(s, t);
        }
        bool claimed = false;
        if (linked && !t->kill_req) {
            char msg[160];
            snprintf(msg, sizeof msg, "a linked process was on node %u, which went down", node);
            claimed = kill_locked(t, linked_code(t, msg, sizeof msg), msg);
        }
        plat_unlock(t->lock);
        for (size_t i = 0; i < gone.n; i++) down_far(s, pid, gone.v[i], 0, "E_NODE_DOWN", 11, why, strlen(why));
        VEC_FREE(gone);
        if (claimed) finish(s, t, true);
    }
}

/* A connection to node came or went: a NodeEvent {node, name, up} to each
 * process watching (node.watch), after what the connection's going does to
 * the processes tied to it (sched_node_down). Watchers that have ended are
 * dropped from the list. */
void sched_node_event(VM *vm, uint32_t node, bool up) {
    Sched *s = vm->sched;
    PidVec to = {0};
    char name[256] = "";
    plat_lock(vm->lock);
    for (size_t i = 0; i < vm->node_watchers.n; i++) VEC_PUSH(to, vm->node_watchers.v[i]);
    if (vm->node_names && vm->node_names[node]) snprintf(name, sizeof name, "%s", vm->node_names[node]);
    plat_unlock(vm->lock);
    for (size_t i = 0; i < to.n; i++) {
        Process *t = pin(s, to.v[i]);
        bool live = t && accepts(t);
        if (t) plat_unlock(t->lock);
        if (!live) {
            plat_lock(vm->lock);
            for (size_t k = 0; k < vm->node_watchers.n; k++)
                if (vm->node_watchers.v[k] == to.v[i]) vm->node_watchers.v[k--] = vm->node_watchers.v[--vm->node_watchers.n];
            plat_unlock(vm->lock);
            continue;
        }
        Process *f = my_frag(s);
        frag_reset(f);
        ObjStruct *e = struct_new(f, &VM_BUILTIN_DEFS[BUILTIN_NODEEVENT]);
        e->fields[NEF_NODE].i = node;
        e->fields[NEF_NAME].r = str_new(f, name, strlen(name));
        e->fields[NEF_UP].i = up;
        InMsg m = frag_take(f, (Word){.r = e}, T_R);
        deliver(s, to.v[i], &m);
    }
    VEC_FREE(to);
}

/* A new version of module `name` came (vm_reload, with the world stopped, so
 * that it comes before any message the new code sends): a Reloaded {module}
 * to each process watching it (module.watch). Watchers that have ended are
 * dropped from the list. */
void sched_module_event(VM *vm, const char *name) {
    Sched *s = vm->sched;
    if (!s) return;
    PidVec to = {0};
    plat_lock(vm->lock);
    for (size_t i = 0; i < vm->mod_watchers.n; i++)
        if (!strcmp(vm->mod_watchers.v[i].name, name)) VEC_PUSH(to, vm->mod_watchers.v[i].pid);
    plat_unlock(vm->lock);
    for (size_t i = 0; i < to.n; i++) {
        Process *t = pin(s, to.v[i]);
        bool live = t && accepts(t);
        if (t) plat_unlock(t->lock);
        if (!live) {
            plat_lock(vm->lock);
            for (size_t k = 0; k < vm->mod_watchers.n; k++)
                if (vm->mod_watchers.v[k].pid == to.v[i]) {
                    free(vm->mod_watchers.v[k].name);
                    vm->mod_watchers.v[k--] = vm->mod_watchers.v[--vm->mod_watchers.n];
                }
            plat_unlock(vm->lock);
            continue;
        }
        Process *f = my_frag(s);
        frag_reset(f);
        ObjStruct *e = struct_new(f, &VM_BUILTIN_DEFS[BUILTIN_RELOADED]);
        e->fields[RLF_MODULE].r = str_new(f, name, strlen(name));
        InMsg m = frag_take(f, (Word){.r = e}, T_R);
        deliver(s, to.v[i], &m);
    }
    VEC_FREE(to);
}

/* A string field of a control frame, or NULL. */
static const ObjString *frame_str(const ObjList *l, uint32_t i) {
    const Obj *o = l->items[i].r;
    return l->tags[i] == T_R && o && o->kind == OBJ_STRING ? (const ObjString *)o : NULL;
}

void sched_node_control(Process *p, const ObjList *l) {
    VM *vm = p->vm;
    Sched *s = vm->sched;
    static const uint32_t LEN[] = {[NC_LINK] = 3, [NC_UNLINK] = 3, [NC_EXIT] = 6, [NC_MONITOR] = 3,
                                   [NC_DOWN] = 6, [NC_REPLY] = 4, [NC_NOPROC] = 3, [NC_KILL] = 3, [NC_ALIVE] = 4};
    if (!l || l->h.kind != OBJ_LIST || l->len < 3 || !type_is_int((MlwsType)l->tags[0]) ||
        !type_is_int((MlwsType)l->tags[1]) || !type_is_int((MlwsType)l->tags[2]))
        vm_trap(p, "E_PARSE", "node.control: expected [kind, pid, pid or id, ...]");
    int64_t kind = l->items[0].i;
    if (kind < NC_LINK || kind > NC_ALIVE || l->len != LEN[kind] ||
        (kind == NC_ALIVE && !type_is_int((MlwsType)l->tags[3])) ||
        ((kind == NC_EXIT || kind == NC_DOWN) && !type_is_int((MlwsType)l->tags[3])))
        vm_trap(p, "E_PARSE", "node.control: a frame of kind %lld that is not one", (long long)kind);
    uint64_t to = l->items[1].u, a = l->items[2].u;
    if (far_node(vm, &to)) return; /* not for this node */
    to &= PID_LOCAL;
    Process *t = pin(s, to);
    switch (kind) {
    case NC_LINK: { /* a, on another node, links to `to` */
        bool ok = t && accepts(t);
        if (ok && !has_pid(&t->rlinks, a)) VEC_PUSH(t->rlinks, a);
        if (t) plat_unlock(t->lock);
        if (!ok) ctl_end(vm, NC_EXIT, a, global_pid(vm, to), 0, "E_NOPROC", "no such process");
        return;
    }
    case NC_UNLINK:
        if (t) unlink_pid(&t->rlinks, a), plat_unlock(t->lock);
        return;
    case NC_EXIT: { /* a, linked with `to`, failed */
        bool claimed = false;
        if (t && drop_one(&t->rlinks, a) && is_live(t) && !t->kill_req) {
            const ObjString *code = frame_str(l, 4);
            char msg[256];
            snprintf(msg, sizeof msg, "linked process %llu on node %u failed: %.*s", (unsigned long long)(a & PID_LOCAL),
                     (unsigned)(a >> NODE_SHIFT), code ? (int)code->len : 1, code ? code->data : "?");
            claimed = kill_locked(t, linked_code(t, msg, sizeof msg), msg);
        }
        if (t) plat_unlock(t->lock);
        if (claimed) finish(s, t, true);
        return;
    }
    case NC_MONITOR: { /* a, on another node, watches `to` */
        bool ok = t && accepts(t);
        if (ok) VEC_PUSH(t->rmonitors, a);
        if (t) plat_unlock(t->lock);
        if (!ok) ctl_end(vm, NC_DOWN, a, global_pid(vm, to), 0, "E_NOPROC", "no such process");
        return;
    }
    case NC_DOWN: { /* a, which `to` watches, ended */
        bool told = t && drop_one(&t->rwatch, a) && accepts(t);
        if (t) plat_unlock(t->lock);
        const ObjString *code = frame_str(l, 4), *msg = frame_str(l, 5);
        if (told)
            down_far(s, to, a, l->items[3].i, code ? code->data : NULL, code ? code->len : 0, msg ? msg->data : NULL,
                     msg ? msg->len : 0);
        return;
    }
    case NC_REPLY: { /* the answer to call a of `to` */
        if (t) plat_unlock(t->lock); /* (copy outside the lock: it can trap) */
        Process *f = my_frag(s);
        frag_reset(f);
        Word v = type_is_ref(l->tags[3]) && l->items[3].r ? msg_copy(p, f, l->items[3], l->tags[3]) : l->items[3];
        InMsg m = frag_take(f, v, l->tags[3]);
        t = pin(s, to);
        if (t && accepts(t) && t->call_id == a && t->call_node && !t->reply_ready) {
            t->reply = m;
            t->reply_err = NULL;
            t->reply_ready = true;
            if (t->state == PROC_WAITING) ready_locked(s, t);
            plat_unlock(t->lock);
            return;
        }
        if (t) plat_unlock(t->lock);
        gc_free_list(m.objs);
        return;
    }
    case NC_KILL: { /* a, on another node, kills `to` */
        bool claimed = false;
        if (t && is_live(t) && !t->kill_req) {
            char msg[96];
            snprintf(msg, sizeof msg, "killed by process %llu on node %u", (unsigned long long)(a & PID_LOCAL),
                     (unsigned)(a >> NODE_SHIFT));
            claimed = kill_locked(t, "E_KILLED", msg);
        }
        if (t) plat_unlock(t->lock);
        if (claimed) finish(s, t, true);
        return;
    }
    case NC_ALIVE: { /* a, on another node, asks (call l[3]) whether `to` runs: as `alive` here */
        bool alive = t && is_live(t) && !t->kill_req;
        if (t) plat_unlock(t->lock);
        Process *f = my_frag(s);
        frag_reset(f);
        Word w[3] = {{.u = a}, l->items[3], {.u = alive}};
        uint8_t ty[3] = {T_I64, T_I64, T_B};
        ctl_send(vm, f, (uint32_t)(a >> NODE_SHIFT), NC_REPLY, 3, w, ty);
        return;
    }
    case NC_NOPROC: /* call a of `to` went to a process that is not there */
        if (t && accepts(t) && t->call_id == a && t->call_node && !t->reply_ready) {
            t->reply = (InMsg){0};
            t->reply_err = "E_NOPROC";
            t->reply_ready = true;
            if (t->state == PROC_WAITING) ready_locked(s, t);
        }
        if (t) plat_unlock(t->lock);
        return;
    }
    if (t) plat_unlock(t->lock);
}

/* This thread's scratch heap, emptied, for a message from another node to be
 * made in (node.take), to give to sched_node_deliver. */
Process *sched_frag(VM *vm) {
    Process *f = my_frag(vm->sched);
    frag_reset(f);
    return f;
}

/* A message from another node for a process here, made in sched_frag's heap
 * by p, the connection's reader: it is the message, without another copy. A
 * Call for a process that is not here is answered at once (NC_NOPROC), so
 * that its caller need not wait out its timeout. One for a process whose
 * mailbox is full is dropped, with a warning in the monitor's log, as the
 * sender, on another node, cannot be told. */
void sched_node_deliver(Process *p, uint64_t pid, Word v, uint8_t tag) {
    VM *vm = p->vm;
    Sched *s = vm->sched;
    pid &= PID_LOCAL;
    InMsg m = frag_take(my_frag(s), v, tag);
    Process *t = pin(s, pid);
    bool here = t && accepts(t);
    if (here && t->mcount < t->quota[QUOTA_MAILBOX]) {
        push_locked(s, t, &m);
        plat_unlock(t->lock);
        return;
    }
    if (t) plat_unlock(t->lock);
    const ObjStruct *c = v.r;
    if (!here && type_is_ref(tag) && c && c->h.kind == OBJ_STRUCT && c->def == &VM_BUILTIN_DEFS[BUILTIN_CALL]) {
        uint64_t from = c->fields[CALLF_FROM].u, id = c->fields[CALLF_ID].u;
        if (far_node(vm, &from)) ctl_pair(vm, NC_NOPROC, from, id);
    }
    if (here && atomic_load_explicit(&vm->mlog_on, memory_order_relaxed)) {
        char msg[128];
        int n = snprintf(msg, sizeof msg, "std.node: a message to process %llu was dropped: its mailbox is full",
                         (unsigned long long)pid);
        vm_mlog_put(vm, p, 2, NULL, msg, (size_t)n);
    }
    gc_free_list(m.objs);
}

void sched_set_quota(Process *p, int kind, uint64_t limit) {
    plat_lock(p->lock);
    bool lower = limit < p->quota[kind];
    if (lower) p->quota[kind] = limit;
    plat_unlock(p->lock);
    if (lower && kind == QUOTA_WALL) deadline_arm(sched_of(p->vm), p);
}

/* ---- std.proc: the registry and request/reply calls ------------------------------- */

static void reg_name_arg(Process *p, Word v, const char **name) {
    Obj *o = v.r;
    if (!o || o->kind != OBJ_STRING || !((ObjString *)o)->len)
        vm_trap(p, "E_TYPE", "%s: the name must be a non-empty string", "proc.register");
    *name = ((ObjString *)o)->data;
}

/* proc.register(name, pid): fails if the name belongs to a live process. */
static void n_register(Process *p, Word *a, Word *r) {
    (void)r;
    VM *vm = p->vm;
    const char *name;
    reg_name_arg(p, a[0], &name);
    uint64_t pid = a[1].u;
    Process *t = pin(vm->sched, pid); /* held while its name list changes (lock order: process, then vm) */
    if (!t || !accepts(t)) {
        if (t) plat_unlock(t->lock);
        vm_trap(p, "E_NOPROC", "proc.register: process %llu does not exist or has finished", (unsigned long long)pid);
    }
    pid = t->pid; /* (as this VM names it: the pid may have this node's number in it) */
    plat_lock(vm->lock);
    void *old = NULL;
    /* A holder's names are released as it finishes, so any holder here is live. */
    uint64_t holder = smap_get(&vm->registry, name, &old) ? (uint64_t)(uintptr_t)old : 0;
    bool taken = holder && holder != pid;
    if (!taken && holder != pid) {
        smap_put(&vm->registry, name, (void *)(uintptr_t)pid);
        VEC_PUSH(t->names, xstrdup(name)); /* so the name goes when it ends */
    }
    plat_unlock(vm->lock);
    plat_unlock(t->lock);
    if (taken) vm_trap(p, "E_EXISTS", "proc.register: \"%s\" is already registered to process %llu", name, (unsigned long long)holder);
}

static void n_unregister(Process *p, Word *a, Word *r) {
    (void)r;
    const char *name;
    reg_name_arg(p, a[0], &name);
    plat_lock(p->vm->lock);
    if (smap_has(&p->vm->registry, name)) smap_put(&p->vm->registry, name, NULL);
    plat_unlock(p->vm->lock);
}

/* proc.whereis(name) -> pid, or 0 */
uint64_t sched_whereis(VM *vm, const char *name) {
    void *v = NULL;
    plat_lock(vm->lock);
    smap_get(&vm->registry, name, &v);
    plat_unlock(vm->lock);
    return (uint64_t)(uintptr_t)v;
}

static void n_whereis(Process *p, Word *a, Word *r) {
    const char *name;
    reg_name_arg(p, a[0], &name);
    void *v = NULL;
    plat_lock(p->vm->lock);
    smap_get(&p->vm->registry, name, &v);
    plat_unlock(p->vm->lock);
    r[0].u = (uint64_t)(uintptr_t)v;
}

/* Drop a finishing process's names (with the process lock not held). */
static void unregister_all(VM *vm, Process *p) {
    plat_lock(vm->lock);
    for (size_t i = 0; i < p->names.n; i++) {
        void *v = NULL;
        if (smap_get(&vm->registry, p->names.v[i], &v) && (uint64_t)(uintptr_t)v == p->pid)
            smap_put(&vm->registry, p->names.v[i], NULL);
        free(p->names.v[i]);
    }
    p->names.n = 0;
    plat_unlock(vm->lock);
}

/* The wait for the answer to this process's call (p->call_id: proc.call's or
 * proc.alive's), from where it is asked until it comes, run again each time it
 * wakes. NULL with the answer in r[0], or asked to wait on (native_req); else
 * why none will come: "E_NOPROC", "E_NODE_DOWN" (both from another node),
 * "E_DEADLOCK" or "E_TIMEOUT". */
static const char *reply_wait(Process *p, Word *r) {
    plat_lock(p->lock);
    if (p->reply_ready && p->reply_err) { /* (another node's) no answer will come */
        const char *why = p->reply_err;
        p->reply_ready = false;
        p->reply_err = NULL;
        p->call_id = 0;
        p->call_node = 0;
        plat_unlock(p->lock);
        p->deadline_set = false;
        return why;
    }
    if (p->reply_ready) { /* the answer */
        gc_adopt(p, p->reply.objs, p->reply.bytes, p->reply.nobjs);
        r[0] = p->reply.v;
        p->reply_ready = false;
        p->call_id = 0;
        p->call_node = 0;
        plat_unlock(p->lock);
        p->deadline_set = false;
        return NULL;
    }
    bool deadlock = p->deadlock;
    p->deadlock = false;
    bool late = p->call_deadline && plat_now_ns() >= p->call_deadline;
    if (deadlock || late) p->call_id = 0, p->call_node = 0; /* a reply from now on is dropped */
    plat_unlock(p->lock);
    if (deadlock || late) {
        p->deadline_set = false;
        return deadlock ? "E_DEADLOCK" : "E_TIMEOUT";
    }
    p->native_req = NREQ_WAIT_REPLY; /* wait (as in recv), woken by the reply or the deadline */
    p->deadline_set = p->call_deadline != 0;
    p->wake_at = p->call_deadline;
    return NULL;
}

/* proc.call(pid, request, timeout_ms) -> reply: send Call{from, id, body} and
 * wait for proc.reply's answer, which goes to a reply slot, never the mailbox
 * (so the caller needs no selective receive, and a late reply to a call that
 * timed out is dropped). A checked native: it asks to wait and runs again. */
static void n_call(Process *p, Word *a, Word *r) {
    Sched *s = p->vm->sched;
    if (!p->resumed) {
        VM *vm = p->vm;
        uint64_t pid = a[0].u;
        uint32_t node = far_node(vm, &pid); /* another node's: the Call goes to its carrier as [pid, Call] */
        if (!node && pid & PID_NAMED) pid = named_here(vm, pid); /* (0: nobody has the name, E_NOPROC below) */
        if (pid == p->pid && !node) {
            native_fail(p, "E_DEADLOCK", "proc.call: a process cannot call itself");
            return;
        }
        uint64_t carrier = node ? carrier_of(vm, node) : 0;
        if (node && self_node(vm) && !carrier && dial_wait(p, node)) { /* connected first; then the call runs again */
            p->native_req = NREQ_DIAL;
            return;
        }
        if (node && (!self_node(vm) || !carrier)) {
            native_fail(p, "E_NODE_DOWN", "proc.call: node %u is not connected", node);
            return;
        }
        Process *f = my_frag(s);
        frag_reset(f);
        /* Copied to f, or for another node made here (as the Call it encodes,
         * left to this heap's collector) and encoded into f: either traps for
         * values that cannot be sent (E_TYPE). */
        Word body = a[1].r && !node ? msg_copy(p, f, a[1], T_R) : a[1];
        ObjStruct *c = struct_new(node ? p : f, &VM_BUILTIN_DEFS[BUILTIN_CALL]);
        c->fields[CALLF_FROM].u = node ? global_pid(vm, p->pid) : p->pid;
        c->fields[CALLF_ID].u = ++p->call_seq;
        c->fields[CALLF_BODY] = body;
        Word root = {.r = c};
        if (node) {
            char name[PID_NAME_MAX + 1];
            if (!(pid & PID_NAMED)) root.r = node_message_frame(p, f, pid, root, T_R);
            else if (pid_name(vm, pid, name)) root.r = node_named_frame(p, f, name, root, T_R);
            else vm_trap(p, "E_TYPE", "proc.call: no such pid (%llu)", (unsigned long long)a[0].u);
        }
        InMsg m = frag_take(f, root, T_R);
        plat_lock(p->lock);
        p->call_id = p->call_seq;
        p->call_node = node;
        p->reply_err = NULL;
        p->reply_ready = false;
        plat_unlock(p->lock);
        if (node) {
            p->call_deadline = a[2].i >= 0 ? plat_now_ns() + (uint64_t)a[2].i * 1000000u : 0;
            if (!carrier_of(vm, node)) { /* it went meanwhile (as for link_far) */
                gc_free_list(m.objs);
                plat_lock(p->lock);
                if (!p->reply_ready) { /* (else sched_node_down has ended the call) */
                    p->reply_err = "E_NODE_DOWN";
                    p->reply_ready = true;
                }
                plat_unlock(p->lock);
            } else {
                deliver_frame(s, carrier, &m);
            }
            goto wait;
        }
        Process *to = pin(s, pid);
        if (!to || !accepts(to)) {
            if (to) plat_unlock(to->lock);
            gc_free_list(m.objs);
            plat_lock(p->lock);
            p->call_id = 0;
            plat_unlock(p->lock);
            native_fail(p, "E_NOPROC", "proc.call: process %llu does not exist or has finished", (unsigned long long)pid);
            return;
        }
        push_locked(s, to, &m);
        plat_unlock(to->lock);
        p->call_deadline = a[2].i >= 0 ? plat_now_ns() + (uint64_t)a[2].i * 1000000u : 0;
    }
wait:;
    const char *why = reply_wait(p, r);
    if (!why) return;
    if (!strcmp(why, "E_NOPROC"))
        native_fail(p, "E_NOPROC", "proc.call: process %llu on node %u does not exist or has finished",
                    (unsigned long long)(a[0].u & PID_LOCAL), (unsigned)(a[0].u >> NODE_SHIFT));
    else if (!strcmp(why, "E_NODE_DOWN")) native_fail(p, "E_NODE_DOWN", "proc.call: node %u went down", (unsigned)(a[0].u >> NODE_SHIFT));
    else if (!strcmp(why, "E_DEADLOCK")) native_fail(p, "E_DEADLOCK", "proc.call: every process is waiting: no reply can ever arrive");
    else native_fail(p, "E_TIMEOUT", "proc.call: no reply within %lld ms", (long long)a[2].i);
}

/* proc.alive(pid, timeout_ms) -> b: whether a process runs, as `alive` says,
 * of this VM's or another node's, which is asked (NC_ALIVE) and answers into
 * the reply slot as for proc.call. A node that is not connected, or goes while
 * asked, has none running: its processes count as failed (sched_node_down). */
static void n_alive(Process *p, Word *a, Word *r) {
    VM *vm = p->vm;
    if (!p->resumed) {
        uint64_t pid = a[0].u;
        uint32_t node = far_node(vm, &pid);
        if (!node) {
            r[0].u = sched_alive(vm, pid);
            return;
        }
        if (!self_node(vm) || !carrier_of(vm, node)) {
            r[0].u = 0;
            return;
        }
        plat_lock(p->lock);
        p->call_id = ++p->call_seq;
        p->call_node = node;
        p->reply_err = NULL;
        p->reply_ready = false;
        plat_unlock(p->lock);
        p->call_deadline = a[1].i >= 0 ? plat_now_ns() + (uint64_t)a[1].i * 1000000u : 0;
        Process *f = my_frag(vm->sched);
        frag_reset(f);
        Word w[3] = {{.u = a[0].u}, {.u = global_pid(vm, p->pid)}, {.u = p->call_id}};
        uint8_t t[3] = {T_I64, T_I64, T_I64};
        ctl_send(vm, f, node, NC_ALIVE, 3, w, t);
        if (!carrier_of(vm, node)) { /* it went meanwhile, perhaps before the asking (as for proc.call) */
            plat_lock(p->lock);
            if (!p->reply_ready) p->reply_err = "E_NODE_DOWN", p->reply_ready = true;
            plat_unlock(p->lock);
        }
    }
    const char *why = reply_wait(p, r);
    if (!why) return;
    if (!strcmp(why, "E_NODE_DOWN")) r[0].u = 0;
    else if (!strcmp(why, "E_DEADLOCK")) native_fail(p, "E_DEADLOCK", "proc.alive: every process is waiting: no answer can ever arrive");
    else native_fail(p, "E_TIMEOUT", "proc.alive: no answer from node %u within %lld ms", (unsigned)(a[0].u >> NODE_SHIFT), (long long)a[1].i);
}

/* proc.reply(call, value): answer a Call received from proc.call. */
static void n_reply(Process *p, Word *a, Word *r) {
    (void)r;
    ObjStruct *c = a[0].r;
    if (!c || c->h.kind != OBJ_STRUCT || c->def != &VM_BUILTIN_DEFS[BUILTIN_CALL])
        vm_trap(p, "E_TYPE", "proc.reply: expected a Call (a message from proc.call)");
    Sched *s = p->vm->sched;
    Process *f = my_frag(s);
    frag_reset(f);
    uint64_t from = c->fields[CALLF_FROM].u;
    uint32_t node = far_node(p->vm, &from);
    if (node) { /* to its node's carrier: [reply, caller, id, value], encoded from here */
        Word w[3] = {{.u = from}, c->fields[CALLF_ID], a[1]};
        uint8_t t[3] = {T_I64, T_I64, T_R};
        ctl_send_by(p->vm, p, f, node, NC_REPLY, 3, w, t);
        return;
    }
    Word v = a[1].r ? msg_copy(p, f, a[1], T_R) : a[1];
    InMsg m = frag_take(f, v, T_R);
    Process *to = pin(s, from);
    if (to && accepts(to) && to->call_id == c->fields[CALLF_ID].u && !to->reply_ready) {
        to->reply = m;
        to->reply_ready = true;
        if (to->state == PROC_WAITING) ready_locked(s, to);
        plat_unlock(to->lock);
        return;
    }
    if (to) plat_unlock(to->lock);
    gc_free_list(m.objs); /* the caller gave up, or has gone */
}

/* proc.deadline_ms() -> the milliseconds left before this process's
 * wall-clock deadline (quota 6), 0 if it has passed, or -1 if it has none */
static void n_deadline_ms(Process *p, Word *a, Word *r) {
    (void)a;
    uint64_t at = p->quota[QUOTA_WALL], now = plat_now_ns();
    r[0].i = at == UINT64_MAX ? -1 : at <= now ? 0 : (int64_t)((at - now) / 1000000);
}

#define PN(name, np, pt, nr, rt, fn, flags, doc) {name, np, pt, nr, rt, fn, doc, flags, NULL, NULL, NULL}
#define PT(...) {__VA_ARGS__}
static const NativeDef PROC_NATIVES[] = {
    PN("proc.register", 2, PT(T_R, T_I64), 0, PT(0), n_register, 0,
       "Give a process a name (E_EXISTS if a live process has it); the name goes when the process ends."),
    PN("proc.unregister", 1, PT(T_R), 0, PT(0), n_unregister, 0, "Remove a name."),
    PN("proc.whereis", 1, PT(T_R), 1, PT(T_I64), n_whereis, 0, "The pid with a name, or 0."),
    PN("proc.call", 3, PT(T_I64, T_R, T_I64), 1, PT(T_R), n_call, NF_CHECKED,
       "Send Call{from, id, body} and wait for proc.reply's answer, up to a timeout in ms (negative: none; "
       "E_TIMEOUT). The answer does not go through the mailbox."),
    PN("proc.reply", 2, PT(T_R, T_R), 0, PT(0), n_reply, 0, "Answer a Call."),
    PN("proc.deadline_ms", 0, PT(0), 1, PT(T_I64), n_deadline_ms, 0,
       "The milliseconds left before this process's wall-clock deadline (quota 6): 0 if it has passed, -1 if it has "
       "none. For the timeouts of what it waits for."),
    PN("proc.alive", 2, PT(T_I64, T_I64), 1, PT(T_B), n_alive, NF_CHECKED,
       "Whether a process runs, as alive says, on this VM or another node, which is asked, up to a timeout in ms "
       "(negative: none; E_TIMEOUT). False for a node that is not connected."),
};
#undef PN
#undef PT

void natives_register_proc(VM *vm) {
    for (size_t i = 0; i < sizeof PROC_NATIVES / sizeof PROC_NATIVES[0]; i++) vm_register_native(vm, &PROC_NATIVES[i]);
}

const NativeDef *natives_proc_table(size_t *n) {
    *n = sizeof PROC_NATIVES / sizeof PROC_NATIVES[0];
    return PROC_NATIVES;
}

/* ---- stop the world ------------------------------------------------------------ */

static void park_locked(Sched *s, PlatCond *cv, uint64_t timeout_ns) {
    s->nparked++;
    if (s->stw) plat_cond_signal(s->stw_cv);
    plat_cond_wait(cv, s->lock, timeout_ns);
    s->nparked--;
}

/* A process as it is now: for the thread whose it is to read. */
static void seen_now(Process *p, ProcSeen *s) {
    const Frame *fr = p->nframes ? &p->frames[p->nframes - 1] : NULL;
    s->fn = fr ? fr->fn : NULL;
    s->pc = fr ? fr->pc : 0;
    s->depth = p->nframes;
    s->stack_bytes = PTR_SEG(p->sp) == SEG_STACK && PTR_OFF(p->sp) <= p->stack.size ? p->stack.size - PTR_OFF(p->sp) : 0;
    s->insns = p->insns;
    s->cpu_ns = p->cpu_ns;
    s->heap_bytes = p->heap_bytes;
    s->heap_peak = gc_heap_peak(p);
    s->raw_bytes = p->raw_bytes;
    s->objects = p->objects_allocated - p->gc_freed_objects;
    s->gc_count = p->gc_count;
    s->gc_ns = p->gc_ns;
    s->thrown = p->exceptions_thrown;
    s->msgs_sent = p->msgs_sent;
}

void sched_seen(Process *p, ProcSeen *s) {
    bool away = p->state == PROC_NATIVE && p->bcall.state == BCALL_PENDING; /* (DONE is set with this lock held) */
    if (away) *s = *p->bcall.seen;
    else seen_now(p, s);
    s->away = away;
    s->state = p->state;
    s->mailbox = (size_t)atomic_load(&p->mcount);
    s->msgs_received = p->msgs_received;
}

bool sched_resume(VM *vm, uint64_t pid) {
    Sched *s = sched_of(vm);
    Process *p = pin(s, pid);
    if (!p) return false;
    bool paused = p->state == PROC_PAUSED;
    if (paused) {
        s->npaused--;
        ready_locked(s, p);
    }
    plat_unlock(p->lock);
    return paused;
}

void sched_stop_world(VM *vm) {
    Sched *s = vm->sched;
    if (!s || !s->running || s->nrun <= 1) return;
    plat_mutex_lock(s->lock);
    while (s->stw && !s->done && s->stw_owner != tls_worker) park_locked(s, s->resume_cv, 0); /* another's turn */
    s->stw = true;
    s->stw_owner = tls_worker;
    if (s->wpolling) plat_poller_wake(atomic_load(&s->poller)); /* (to park) */
    while (!s->done && s->nparked + s->nexited < s->nrun - 1) plat_cond_wait(s->stw_cv, s->lock, 0);
    plat_mutex_unlock(s->lock);
}

void sched_start_world(VM *vm) {
    Sched *s = vm->sched;
    if (!s) return;
    plat_mutex_lock(s->lock);
    if (s->stw) {
        s->stw = false;
        s->stw_owner = NULL;
        plat_cond_broadcast(s->resume_cv);
    }
    plat_mutex_unlock(s->lock);
}

/* ---- the worker loop ---------------------------------------------------------- */

/* The poller, below. */
#define IO_CHECK_NS 1000000u
#define IO_WAIT_MAX_NS 1000000000 /* a worker waiting there looks around at least this often */
static void io_take(Sched *s, PlatPoller *pl, int64_t timeout_ns);
static void io_look(Sched *s);

static bool work_available(Sched *s) {
    for (int i = 0; i < s->nworkers; i++)
        if (q_len(s->workers[i])) return true;
    return false;
}

/* The next ready process, locked: from this worker's queue, else stolen. */
static Process *take(Worker *w) {
    Sched *s = w->vm->sched;
    for (;;) {
        uint64_t pid;
        if (!q_take(w, &pid, 1)) pid = steal(w);
        if (!pid) return NULL;
        Process *p = pin(s, pid);
        if (!p) continue;
        p->in_runq = false;
        if (p->state == PROC_READY) return p;
        plat_unlock(p->lock); /* killed while queued */
    }
}

/* Nothing to run: wait for work, a timer, the end, or (worker 0 with a tool
 * attached) serve the tool. Detects deadlock: every worker idle, no timers. */
static void idle(Worker *w) {
    VM *vm = w->vm;
    Sched *s = vm->sched;
    timers_service(s, plat_now_ns()); /* also drops stale timers, so `next_timer` is real */
    if (atomic_load_explicit(&s->next_deadline, memory_order_relaxed)) deadlines_service(s, plat_now_ns());
    vm_flush(vm); /* nothing to run: let output reach the terminal or file (servers log while idle) */
    bool poller = w->id == 0 && vm->poll;
    bool deadlock = false;
    uint64_t poll_wait = 0;
    plat_mutex_lock(s->lock);
    s->nidle++;
    for (;;) {
        if (s->done) break;
        if (s->stw && s->stw_owner != w) {
            park_locked(s, s->resume_cv, 0);
            continue;
        }
        /* Read what could still wake a process before looking for work. Whoever
         * wakes a process from I/O queues it first and then decrements its
         * counter, so a counter that reads 0 here means the work is visible
         * below. (Checking work first left a window between the two steps in
         * which every process looked stuck, and a busy server was stopped with
         * E_DEADLOCK.) */
        bool quiet = !s->io_inflight && !s->io_waiting && !s->npaused && !vm->external_input && !atomic_load(&vm->async_sources);
        if (work_available(s)) break;
        uint64_t nt = s->next_timer, now = plat_now_ns(), nd = s->next_deadline;
        if (nd && (!nt || nd < nt)) nt = nd; /* the earliest of either */
        if (nt && nt <= now) break;
        if (!nt && s->nidle == s->nrun && quiet) {
            /* nothing can ever run again */
            deadlock = true;
            break;
        }
        if (poller) { /* idle: let the tool wait for requests (other workers may make work) */
            poll_wait = nt ? nt - now : 1000000;
            if (s->nrun > 1 && poll_wait > 1000000) poll_wait = 1000000;
            break;
        }
        PlatPoller *pl = s->io_waiting && !s->wpolling ? atomic_load(&s->poller) : NULL;
        bool no = false;
        if (pl && atomic_compare_exchange_strong(&s->in_poller, &no, true)) { /* wait in the poller */
            s->wpolling = true;
            plat_mutex_unlock(s->lock);
            int64_t wait = nt ? (int64_t)(nt - now) : IO_WAIT_MAX_NS;
            io_take(s, pl, wait < IO_WAIT_MAX_NS ? wait : IO_WAIT_MAX_NS);
            plat_mutex_lock(s->lock);
            s->wpolling = false;
            atomic_store(&s->in_poller, false);
            atomic_store(&s->waking, false); /* back: the next ready process may wake another */
            continue;
        }
        if (pl) atomic_store(&s->look_missed, true); /* (a busy worker looks in it: it calls one back) */
        s->nwaiting++;
        park_locked(s, s->work_cv, nt ? nt - now : 0);
        s->nwaiting--;
        atomic_store(&s->waking, false); /* back: the next ready process may wake another */
    }
    s->nidle--;
    plat_mutex_unlock(s->lock);
    if (deadlock) { /* each main waiting with no possible sender: its recv raises E_DEADLOCK */
        for (size_t i = 0; i < vm->progs.n; i++) {
            Process *m = pin(s, vm->progs.v[i]->main_pid);
            if (!m) continue;
            if (m->state == PROC_WAITING) {
                m->deadlock = true;
                ready_locked(s, m);
            }
            plat_unlock(m->lock);
        }
    }
    if (poll_wait) {
        vm->poll(vm, poll_wait);
        w->last_poll = plat_now_ns();
        if (s->io_waiting) io_look(s); /* (worker 0 serves the tool: it never waits in the poller) */
    }
}

/* A kill_req is carried out: the process ends with the killer's error and no
 * backtrace (it was stopped from outside). */
static void kill_from_outside(Process *p) {
    snprintf(p->err.code, sizeof p->err.code, "%s", p->kill_code);
    snprintf(p->err.msg, sizeof p->err.msg, "%s", p->kill_msg);
    p->backtrace.n = 0;
    if (p->backtrace.s) p->backtrace.s[0] = 0;
}

/* ---- the I/O thread pool ------------------------------------------------------- */

/* Blocking natives run here, so a worker thread is never stuck in one. The
 * process is in PROC_NATIVE, and only this thread touches it until the call
 * has returned and the process is ready again. */
static void io_main(void *arg) {
    Sched *s = arg;
    tls_io_frag = frag_new(s->workers[0]->vm);
    plat_mutex_lock(s->io_lock);
    for (;;) {
        while (!s->io_stop && s->io_head == s->io_queue.n) {
            s->io_idle++;
            plat_cond_wait(s->io_cv, s->io_lock, 0);
            s->io_idle--;
        }
        if (s->io_stop) break;
        Process *p = s->io_queue.v[s->io_head++];
        if (s->io_head == s->io_queue.n) s->io_head = s->io_queue.n = 0;
        s->io_busy++;
        plat_mutex_unlock(s->io_lock);
        p->on_io_thread = true;
        native_invoke(p, p->bcall.nd, p->bcall.args, p->bcall.rets);
        p->on_io_thread = false;
        plat_mutex_lock(s->io_lock);
        bool stopping = s->io_stop;
        plat_mutex_unlock(s->io_lock);
        if (!stopping) { /* the process continues: its ncall completes when it runs again */
            plat_lock(p->lock);
            p->bcall.state = BCALL_DONE;
            ready_locked(s, p);
            plat_unlock(p->lock);
        }
        s->io_inflight--;
        plat_mutex_lock(s->io_lock);
        s->io_busy--;
        plat_cond_broadcast(s->io_done_cv);
    }
    plat_mutex_unlock(s->io_lock);
    heap_free_all(tls_io_frag);
    free(tls_io_frag);
    tls_io_frag = NULL;
    copy_state_free(); /* a callback's sends used this thread's copy scratch */
    node_wire_free();  /* and its frames for other nodes */
}

static void io_submit(Sched *s, Process *p) {
    plat_mutex_lock(s->io_lock);
    VEC_PUSH(s->io_queue, p);
    if (s->io_idle == 0 && (int)s->io_threads.n < IO_MAX_THREADS) {
        PlatThread *t = plat_thread_start(io_main, s);
        if (t) VEC_PUSH(s->io_threads, t);
    }
    plat_cond_signal(s->io_cv);
    plat_mutex_unlock(s->io_lock);
}

/* At the end of the program: drop calls not yet started, and wait (a while)
 * for those in progress. A call that never returns (say, a read from a
 * terminal) is abandoned with its process, and the VM is then leaked rather
 * than freed under it. */
static void io_shutdown(Sched *s) {
    plat_mutex_lock(s->io_lock);
    s->io_stop = true;
    s->io_queue.n = s->io_head = 0;
    plat_cond_broadcast(s->io_cv);
    uint64_t deadline = plat_now_ns() + IO_SHUTDOWN_WAIT_NS;
    while (s->io_busy > 0) {
        uint64_t now = plat_now_ns();
        if (now >= deadline) break;
        plat_cond_wait(s->io_done_cv, s->io_lock, deadline - now);
    }
    s->io_abandoned = s->io_busy > 0;
    plat_mutex_unlock(s->io_lock);
    if (s->io_abandoned) return;
    for (size_t i = 0; i < s->io_threads.n; i++) plat_thread_join(s->io_threads.v[i]);
    s->io_threads.n = 0;
    s->io_stop = false; /* the VM may run again (embedding) */
}

bool sched_abandoned(VM *vm) { return vm->sched && vm->sched->io_abandoned; }

/* ---- the poller ------------------------------------------------------------------- *
 * Processes waiting for descriptors (PROC_IOWAIT) are armed in one poller, which
 * one thread at a time waits in or looks in (Sched.in_poller), so that a wake-up
 * meant for a worker waiting there is never taken by another. A worker with
 * nothing to run waits there (idle), instead of on work_cv, and runs what it
 * wakes itself, with no handoff to another thread, as Erlang's schedulers and
 * Go's do; whoever makes work for an idle worker, adds an earlier timer, stops
 * the world or ends the run wakes it (plat_poller_wake). A busy worker looks
 * there, without waiting, at most every IO_CHECK_NS between slices (io_look),
 * so that a descriptor is seen while every worker runs. */

/* Make ready the processes whose descriptors are; the caller holds in_poller. */
static void io_take(Sched *s, PlatPoller *pl, int64_t timeout_ns) {
    uint64_t tokens[64];
    int n = plat_poller_wait(pl, tokens, 64, timeout_ns);
    for (int i = 0; i < n; i++) {
        Process *p = pin(s, tokens[i] >> 16);
        if (!p) continue;
        if (p->state == PROC_IOWAIT && (p->fdwait.gen & 0xFFFFu) == (tokens[i] & 0xFFFFu)) {
            ready_locked(s, p);
            s->io_waiting--; /* only once it is queued: see idle() */
        }
        plat_unlock(p->lock);
    }
}

/* A busy worker's look, between slices. */
static void io_look(Sched *s) {
    PlatPoller *pl = atomic_load(&s->poller);
    bool no = false;
    if (!pl || !atomic_compare_exchange_strong(&s->in_poller, &no, true)) return;
    io_take(s, pl, 0);
    atomic_store(&s->in_poller, false);
    /* An idle worker that found the poller taken meanwhile waits on work_cv:
     * call it back to wait in the poller. */
    if (atomic_exchange(&s->look_missed, false)) {
        plat_mutex_lock(s->lock);
        if (s->nwaiting && !s->wpolling) plat_cond_signal(s->work_cv);
        plat_mutex_unlock(s->lock);
    }
}

/* Make the poller on first use. Called with a process lock held (leaf locks only). */
static bool poller_ready(Sched *s) {
    if (atomic_load(&s->poller)) return true;
    plat_mutex_lock(s->lock);
    if (!atomic_load(&s->poller)) atomic_store(&s->poller, plat_poller_new());
    bool ok = atomic_load(&s->poller) != NULL;
    plat_mutex_unlock(s->lock);
    return ok;
}

/* A process asked to wait for a descriptor (SLICE_IOWAIT); p is locked. */
static void wait_for_fd(Sched *s, Process *p) {
    p->state = PROC_IOWAIT;
    bool first = atomic_fetch_add(&s->io_waiting, 1) == 0;
    p->fdwait.gen++;
    uint64_t token = p->pid << 16 | (p->fdwait.gen & 0xFFFFu);
    if (!poller_ready(s) || !plat_poller_arm(atomic_load(&s->poller), p->fdwait.fd, p->fdwait.events, token)) {
        ready_locked(s, p); /* cannot wait: run again now, and the operation reports the error */
        s->io_waiting--;
        return;
    }
    if (p->fdwait.deadline) {
        p->wake_at = p->fdwait.deadline;
        timer_add(s, p);
    }
    /* The first to wait: idle workers had nothing to wait for in the poller,
     * so one goes there now. (Later ones find one there, or a busy worker
     * looks, or the next to be idle goes.) */
    if (first) {
        plat_mutex_lock(s->lock);
        if (!s->wpolling && s->nwaiting) plat_cond_signal(s->work_cv);
        plat_mutex_unlock(s->lock);
    }
}

void sched_request_exit(VM *vm, int64_t code) {
    Sched *s = vm->sched;
    vm->exit_code = code;
    vm->exit_requested = true;
    plat_mutex_lock(s->lock);
    s->done = true;
    wake_idle_locked(s);
    plat_cond_broadcast(s->resume_cv);
    plat_cond_broadcast(s->stw_cv);
    plat_mutex_unlock(s->lock);
}

/* After a time slice: requeue, park, or finish the process. Returns true if a
 * tool hook stopped the scheduler. */
static bool after_slice(Worker *w, Process *p, int r) {
    Sched *s = w->vm->sched;
    /* An unfinished line waits while p runs on, so that another process's
     * lines cannot cut it; once p stops running, it goes out (a prompt
     * before a read, the dots of a progress line before a sleep). */
    if (r != SLICE_YIELD) proc_write_line_out(p);
    if (r == SLICE_DONE || r == SLICE_FAILED) {
        finish(s, p, r == SLICE_FAILED);
        return false;
    }
    plat_lock(p->lock);
    if (p->kill_req) { /* killed from another thread during the slice */
        kill_from_outside(p);
        plat_unlock(p->lock);
        finish(s, p, true);
        return false;
    }
    bool stop = false;
    /* A debugged process that waits may do so in the middle of an instruction
     * (a recv, a blocking call; not a sleep), which runs again when it wakes:
     * its debugger let it begin that one, and is not to stop it there again. */
    if (r != SLICE_YIELD && r != SLICE_BREAK && atomic_load_explicit(&p->dbg_on, memory_order_relaxed) && p->nframes) {
        ProcDebug *d = p->dbg;
        if (p->nframes == d->at_depth && p->frames[p->nframes - 1].fn == d->at_fn && p->frames[p->nframes - 1].pc == d->at_pc) {
            d->skip = true;
            d->skip_fn = d->at_fn;
            d->skip_pc = d->at_pc;
            d->skip_depth = d->at_depth;
        }
    }
    switch (r) {
    case SLICE_YIELD: ready_locked(s, p); break;
    case SLICE_BLOCK:
        if (p->inbox.n || p->reply_ready) { /* a message (or proc.call's reply) arrived after it looked */
            ready_locked(s, p);
            break;
        }
        p->state = PROC_WAITING;
        if (p->deadline_set) timer_add(s, p);
        break;
    case SLICE_SLEEP:
        p->state = PROC_SLEEPING;
        timer_add(s, p);
        break;
    case SLICE_BREAK:
        if (!w->vm->hook) { /* its own debugger's (Process.dbg): it alone stops, until sched_resume */
            p->state = PROC_PAUSED;
            s->npaused++;
            break;
        }
        p->state = PROC_READY;
        w->vm->stopped = p;
        stop = true;
        break;
    case SLICE_IOWAIT: wait_for_fd(s, p); break;
    case SLICE_BUSY: /* after a send to a node whose connection is busy (send_far) */
        if (p->busy_woken || !atomic_load(&p->busy_on)) {
            p->busy_woken = false;
            ready_locked(s, p);
            break;
        }
        p->busy_sleep = true;
        p->state = PROC_SLEEPING;
        p->wake_at = plat_now_ns() + BUSY_WAIT_NS;
        timer_add(s, p);
        break;
    case SLICE_NATIVE: /* a blocking native call: the I/O pool makes it */
        p->state = PROC_NATIVE;
        if (!p->bcall.seen) p->bcall.seen = xmalloc(sizeof *p->bcall.seen);
        seen_now(p, p->bcall.seen); /* what a tool reads of it until the call is done */
        s->io_inflight++;
        plat_unlock(p->lock);
        io_submit(s, p);
        return false;
    default: break;
    }
    plat_unlock(p->lock);
    return stop;
}

uint64_t sched_slices(const VM *vm) {
    uint64_t total = atomic_load_explicit(&vm->slices, memory_order_relaxed);
    const Sched *s = vm->sched;
    if (s)
        for (int i = 0; i < s->nworkers; i++)
            total += atomic_load_explicit(&s->workers[i]->slices, memory_order_relaxed);
    return total;
}

uint64_t sched_straight(const VM *vm) {
    uint64_t total = 0;
    const Sched *s = vm->sched;
    if (s)
        for (int i = 0; i < s->nworkers; i++)
            total += atomic_load_explicit(&s->workers[i]->straight, memory_order_relaxed);
    return total;
}

bool sched_fast_continue(const Process *p) {
    Worker *w = tls_worker;
    if (!w || w->current != p || p->cb_base || w->run_streak >= 64) return false;
    const VM *vm = w->vm;
    const Sched *s = vm->sched;
    if (atomic_load_explicit(&s->done, memory_order_relaxed) ||
        atomic_load_explicit(&s->stw, memory_order_relaxed) ||
        atomic_load_explicit(&w->qlen_hint, memory_order_relaxed) ||
        atomic_load_explicit(&p->kill_req, memory_order_relaxed) ||
        (w->id == 0 && vm->poll) || vm->stopped)
        return false;
    /* What worker_loop sees to between slices, if it is time for it: a timer,
     * or a look in the poller when nobody waits there. */
    uint64_t timer = atomic_load_explicit(&s->next_timer, memory_order_relaxed);
    bool look = atomic_load_explicit(&s->io_waiting, memory_order_relaxed) &&
                !atomic_load_explicit(&s->in_poller, memory_order_relaxed);
    if (timer || look) {
        uint64_t now = plat_now_ns();
        if ((timer && timer <= now) || (look && now - w->last_io >= IO_CHECK_NS)) return false;
    }
    w->run_streak++;
    atomic_store_explicit(&w->straight, atomic_load_explicit(&w->straight, memory_order_relaxed) + 1, memory_order_relaxed);
    atomic_store_explicit(&w->slices, atomic_load_explicit(&w->slices, memory_order_relaxed) + 1, memory_order_relaxed);
    return true;
}

/* Returns true if a tool hook stopped the scheduler (single-threaded only). */
static bool worker_loop(Worker *w) {
    VM *vm = w->vm;
    Sched *s = vm->sched;
    tls_worker = w;
    bool stopped = false;
    /* One clock read per slice: the end of one slice is the start of the next. */
    uint64_t now = plat_now_ns();
    while (!s->done) {
        if (s->stw) { /* a tool is reading other processes: pause here */
            plat_mutex_lock(s->lock);
            while (s->stw && !s->done && s->stw_owner != w) park_locked(s, s->resume_cv, 0);
            plat_mutex_unlock(s->lock);
            now = plat_now_ns();
        }
        if (w->id == 0 && vm->poll && now - w->last_poll > 1000000) { /* serve tools about once a millisecond */
            vm->poll(vm, 0);
            now = w->last_poll = plat_now_ns();
        }
        if (atomic_load_explicit(&s->io_waiting, memory_order_relaxed) && !atomic_load_explicit(&s->in_poller, memory_order_relaxed) &&
            now - w->last_io >= IO_CHECK_NS) {
            w->last_io = now; /* nobody waits in the poller: someone must look */
            io_look(s);
        }
        uint64_t nt = s->next_timer, nd = s->next_deadline;
        if (nt && nt <= now) timers_service(s, now);
        if (nd && nd <= now) deadlines_service(s, now);
        Process *p = NULL;
        if (vm->stopped) { /* a process stopped by a tool resumes first */
            Process *q = vm->stopped;
            vm->stopped = NULL;
            plat_lock(q->lock);
            if (q->state == PROC_READY && !q->in_runq) p = q; /* if queued, take it in order */
            else plat_unlock(q->lock);
        }
        if (!p) p = take(w);
        if (!p) {
            idle(w);
            now = plat_now_ns();
            continue;
        }
        if (p->kill_req) { /* killed during a blocking native call */
            kill_from_outside(p);
            plat_unlock(p->lock);
            finish(s, p, true);
            continue;
        }
        p->state = PROC_RUNNING;
        take_inbox_locked(p);
        plat_unlock(p->lock);
        w->current = p;
        w->run_streak = 0;
        int r = proc_run_slice(p, vm->slice_insns);
        uint64_t end = plat_now_ns();
        p->cpu_ns += end - now;
        now = end;
        w->current = NULL;
        atomic_store_explicit(&w->slices, atomic_load_explicit(&w->slices, memory_order_relaxed) + 1, memory_order_relaxed);
        if (after_slice(w, p, r)) {
            stopped = true;
            break;
        }
    }
    tls_worker = NULL;
    return stopped;
}

static void worker_main(void *arg) {
    Worker *w = arg;
    Sched *s = w->vm->sched;
    worker_loop(w);
    copy_state_free();
    node_wire_free();
    plat_mutex_lock(s->lock);
    s->nexited++;
    plat_cond_signal(s->stw_cv);
    plat_mutex_unlock(s->lock);
}

bool sched_run(VM *vm, Process *main) {
    Sched *s = sched_of(vm);
    if (!vm->slice_insns) vm->slice_insns = 2000;
    s->done = !is_live(main);
    if (s->done) return false;
    /* Tools that see every instruction (debugger, trace, profiler) run on one thread. */
    int n = vm->hook ? 1 : s->nworkers;
    s->nrun = n;
    s->nidle = 0;
    s->nparked = s->nexited = 0;
    s->stw = false;
    s->running = true;
    for (int i = 1; i < n; i++) {
        s->workers[i]->thread = plat_thread_start(worker_main, s->workers[i]);
        if (!s->workers[i]->thread) { /* run with the threads we have */
            plat_mutex_lock(s->lock);
            s->nrun = i;
            wake_idle_locked(s);
            plat_mutex_unlock(s->lock);
            n = i;
            break;
        }
    }
    bool stopped = worker_loop(s->workers[0]);
    for (int i = 1; i < n; i++) {
        plat_thread_join(s->workers[i]->thread);
        s->workers[i]->thread = NULL;
    }
    s->running = false;
    return stopped;
}

/* ---- teardown -------------------------------------------------------------------- */

/* Free every process except `keep` and the programs' main processes (their
 * runner frees them). Single-threaded. */
void sched_shutdown(VM *vm, Process *keep) {
    Sched *s = vm->sched;
    if (!s) return;
    if (!s->io_stop) io_shutdown(s);
    if (s->io_abandoned) return; /* a blocking call still uses its process: free nothing */
    for (uint32_t c = 0; c < PT_CHUNKS; c++) {
        Process **chunk = atomic_load(&s->chunks[c]);
        if (!chunk) continue;
        for (uint32_t i = 0; i < PT_CHUNK; i++)
            if (chunk[i] && chunk[i] != keep && !(chunk[i]->prog && chunk[i]->prog->main == chunk[i]))
                proc_free(chunk[i]);
    }
    for (int i = 0; i < s->nworkers; i++) {
        s->workers[i]->qlen = 0;
        atomic_store_explicit(&s->workers[i]->qlen_hint, 0, memory_order_relaxed);
    }
    s->timers.n = 0;
    timers_changed(s);
    s->deadlines.n = 0; /* (their processes are freed) */
    deadlines_changed(s);
    smap_free(&vm->registry); /* every named process is gone */
}

bool sched_post_build(VM *vm, uint64_t pid, Word (*build)(Process *heap, void *ctx), void *ctx) {
    Sched *s = vm->sched;
    if (!s) return false; /* no program is running */
    plat_lock(s->host_lock);
    frag_reset(s->host_frag);
    InMsg m = frag_take(s->host_frag, build(s->host_frag, ctx), T_R);
    Process *to = pin(s, pid);
    bool ok = to && accepts(to);
    if (ok) push_locked(s, to, &m);
    else gc_free_list(m.objs);
    if (to) plat_unlock(to->lock);
    plat_unlock(s->host_lock);
    return ok;
}

/* A message of JSON text, from outside the VM (the monitor's send): false, with
 * why, if the text is not JSON (E_JSON) or the process is not there (E_NOPROC). */
bool sched_post_json(VM *vm, uint64_t pid, const char *json, size_t n, char *err, size_t errlen) {
    Sched *s = vm->sched;
    if (!s) return snprintf(err, errlen, "no program is running"), false;
    plat_lock(s->host_lock);
    frag_reset(s->host_frag);
    Word v;
    uint8_t tag;
    if (!text_json_parse(s->host_frag, json, n, &v, &tag, err, errlen)) {
        frag_reset(s->host_frag);
        plat_unlock(s->host_lock);
        return false;
    }
    InMsg m = frag_take(s->host_frag, v, tag);
    Process *to = pin(s, pid);
    bool ok = to && accepts(to);
    if (ok) push_locked(s, to, &m);
    else gc_free_list(m.objs);
    if (to) plat_unlock(to->lock);
    plat_unlock(s->host_lock);
    if (!ok) snprintf(err, errlen, "process %llu does not exist or has finished", (unsigned long long)pid);
    return ok;
}

/* Kill a process from outside any process (the monitor's kill): false if it
 * is not there. */
bool sched_kill_from_outside(VM *vm, uint64_t pid, const char *code, const char *msg) {
    Sched *s = vm->sched;
    Process *t = s ? pin(s, pid) : NULL;
    if (!t) return false;
    bool live = is_live(t) && !t->kill_req;
    bool claimed = live && kill_locked(t, code, msg);
    plat_unlock(t->lock);
    if (claimed) finish(s, t, true);
    return live;
}

bool sched_post(VM *vm, uint64_t pid, Word v, uint8_t tag, const char *str, size_t len) {
    Sched *s = sched_of(vm);
    plat_lock(s->host_lock);
    InMsg m = {v, tag, NULL, 0, 0};
    if (str) {
        frag_reset(s->host_frag);
        m = frag_take(s->host_frag, (Word){.r = str_new(s->host_frag, str, len)}, T_R);
    }
    Process *to = pin(s, pid);
    bool ok = to && accepts(to);
    if (ok) push_locked(s, to, &m);
    else gc_free_list(m.objs);
    if (to) plat_unlock(to->lock);
    plat_unlock(s->host_lock);
    return ok;
}

void sched_free(VM *vm) {
    Sched *s = vm->sched;
    if (!s) return;
    sched_shutdown(vm, NULL);
    if (s->io_abandoned) return; /* see io_shutdown */
    plat_mutex_free(s->io_lock);
    plat_cond_free(s->io_cv);
    plat_cond_free(s->io_done_cv);
    VEC_FREE(s->io_queue);
    VEC_FREE(s->io_threads);
    for (uint32_t c = 0; c < PT_CHUNKS; c++) free(atomic_load(&s->chunks[c]));
    for (int i = 0; i < s->nworkers; i++) {
        Worker *w = s->workers[i];
        vm->slices += atomic_load_explicit(&w->slices, memory_order_relaxed);
        heap_free_all(w->frag);
        free(w->frag);
        free(w->q);
        plat_lock_free(w->qlock);
        xfree_line(w);
    }
    free(s->workers);
    for (unsigned i = 0; i < PT_STRIPES; i++) plat_lock_free(s->stripes[i]);
    plat_mutex_free(s->lock);
    plat_mutex_free(s->dl_lock);
    plat_cond_free(s->work_cv);
    plat_cond_free(s->stw_cv);
    plat_cond_free(s->resume_cv);
    plat_poller_free(atomic_load(&s->poller));
    heap_free_all(s->host_frag);
    free(s->host_frag);
    plat_lock_free(s->host_lock);
    VEC_FREE(s->timers);
    VEC_FREE(s->deadlines);
    free(s);
    vm->sched = NULL;
}
