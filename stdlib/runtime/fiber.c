// Fibers: lightweight threads on the program's one OS thread, for std/async.
//
// Each fiber has a stack of its own (mmap'd, with a guard page below it),
// given to it when it first runs, and runs until it waits: on a task, a channel, or a timer (sleep). Then the
// scheduler switches to the next ready fiber. Only one runs at a time, so qiq
// code needs no locks, and reference counts stay plain.
//
// The program's own stack is the main fiber. The few pieces of global state
// that belong to the code running (the pending exception, and the innermost
// guarded runtime call) are saved and restored on each switch.
//
// std/async builds Task, Job, and Channel on these primitives:
//   __fiber_spawn(body)   starts a fiber running a qiq `function(): void`
//   __fiber_current()     the running fiber, as a handle for __fiber_wake
//   __fiber_park()        waits until another fiber wakes this one
//   __fiber_wake(fiber)   makes a parked fiber ready to run again
//   __fiber_yield()       lets the other ready fibers run first
//   qiq_poll(fds, n, ms)  poll() for the runtime's I/O (sockets, pipes):
//                         other fibers run until a descriptor is ready
//   qiq_offload(work, c)  runs blocking work (file I/O, SQLite) on a helper
//                         thread while other fibers run
//   qiq_fiber_lock(lock)  one fiber at a time (the database results)
//   __fiber_cancel(f)     makes the fiber's next wait (or its current one)
//                         throw CancelledException
//   __fiber_failed(e)     notes a task's exception, reported at the end
//   __fiber_observed(e)   unless an await sees it first
// The compiled program calls qiq_fibers_finish at the end of its main code,
// and std/time's sleep and usleep park the fiber on a timer when other
// fibers exist (see qiq_fiber_sleep).

#include "qiq_runtime.h"

#include <errno.h>
#include <fcntl.h>
#include <setjmp.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <poll.h>
#include <pthread.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

// From core.c: the innermost guarded runtime call (see QIQ_GUARDED).
jmp_buf *qiq_guard_get(void);
void qiq_guard_set(jmp_buf *guard);
// Defined in every compiled program (see qiq_raise in core.c).
extern void qiq_raise(int32_t kind, const char *message);
// In qiq's patched musl (see build.rs): the poll() its DNS resolver waits
// with, set to qiq_poll once tasks start, so lookups let them run.
extern int (*__qiq_poll_hook)(struct pollfd *, nfds_t, int);
int qiq_poll(struct pollfd *fds, nfds_t count, int timeout_ms);

// Each fiber's stack: 1 MiB of address space, committed only as it's used.
#define QIQ_FIBER_STACK (1024 * 1024)
#define QIQ_FIBER_GUARD 4096
// Finished fibers' stacks kept for reuse.
#define QIQ_STACK_POOL 64

#ifdef QIQ_ADDRESS_SANITIZER
// AddressSanitizer needs to know which stack is in use (see its
// common_interface_defs.h): before each switch the stack being switched
// to, and after it, in the fiber that now runs, the stack switched from.
void __sanitizer_start_switch_fiber(void **fake_stack_save, const void *bottom, size_t size);
void __sanitizer_finish_switch_fiber(void *fake_stack_save, const void **bottom_old, size_t *size_old);
void __asan_unpoison_memory_region(const volatile void *address, size_t size);
#endif

typedef enum { QIQ_FIBER_READY, QIQ_FIBER_RUNNING, QIQ_FIBER_PARKED, QIQ_FIBER_DONE } QiqFiberState;

typedef struct QiqFiber QiqFiber;
struct QiqFiber {
    void *sp;            // the stack pointer saved when it's switched out
    // The mapping, guard page first; NULL for the main fiber, and for a
    // fiber that hasn't started: a program that starts many tasks before
    // they run (a loop of spawns, then awaits) then needs only as many
    // stacks as run at once, not one each.
    char *stack;
    void *body;          // the qiq function value it runs
    void *pending;       // qiq_pending_exception while it's switched out
    jmp_buf *guard;      // the innermost guarded call while it's switched out
    QiqFiberState state;
    // Counts its waits: a timer or I/O registration wakes it only if it's
    // still in the wait that made it (not a later one).
    uint64_t wait;
    // Task::cancel: asked for, and whether its wait has thrown
    // CancelledException for it yet (once).
    bool cancel_requested;
    bool cancel_delivered;
    struct QiqFiber *next;  // in the ready queue, or the free list
#ifdef QIQ_ADDRESS_SANITIZER
    // The main fiber's stack, as the sanitizer reports it when a fiber
    // first switches away from it.
    const void *sanitizer_bottom;
    size_t sanitizer_size;
#endif
};

static QiqFiber qiq_main_fiber = {.state = QIQ_FIBER_RUNNING};
static QiqFiber *qiq_current = &qiq_main_fiber;
// The fiber that waits for the others at the end and hears of deadlocks:
// the main fiber, or in a worker process (std/async's parallel) the one that
// forked it.
static QiqFiber *qiq_root = &qiq_main_fiber;
// Fibers ready to run, first in first out.
static QiqFiber *qiq_ready_head = NULL;
static QiqFiber *qiq_ready_tail = NULL;
// Fibers that have started and not ended, not counting the main fiber.
static int64_t qiq_alive = 0;
// Whether the main fiber is waiting for every other fiber to end.
static int qiq_main_waits_for_all = 0;
// A fiber that has ended, whose stack is freed by the next fiber to run (it
// can't free the stack it's running on).
static QiqFiber *qiq_finished = NULL;
// Ended fibers' stacks kept to be used again, and the fibers themselves.
static char *qiq_stack_pool[QIQ_STACK_POOL];
static int qiq_stack_pool_size = 0;
static QiqFiber *qiq_spare_fibers = NULL;

// ---------------------------------------------------------------------------
// Switching stacks
//
// qiq_fiber_switch(&from->sp, to->sp) saves the callee-saved registers and
// the floating-point control state on the current stack, stores the stack
// pointer, then loads `to`'s and restores what it saved. A new fiber's stack
// is laid out (qiq_fiber_spawn's qiq_initial_frame) so that this "returns"
// into qiq_fiber_start, which calls qiq_fiber_main with the fiber.

void qiq_fiber_switch(void **save, void *load);
void qiq_fiber_start(void);
void qiq_fiber_main(QiqFiber *fiber);

#if defined(__x86_64__)
// x86-64, System V: rbp, rbx, and r12 to r15, then MXCSR and the x87
// control word. A new fiber starts with the fiber in r12 and
// qiq_fiber_main in r13.
__asm__(
    ".text\n"
    ".globl qiq_fiber_switch\n"
    ".type qiq_fiber_switch,@function\n"
    "qiq_fiber_switch:\n"
    "    pushq %rbp\n"
    "    pushq %rbx\n"
    "    pushq %r12\n"
    "    pushq %r13\n"
    "    pushq %r14\n"
    "    pushq %r15\n"
    "    subq $8, %rsp\n"
    "    stmxcsr (%rsp)\n"
    "    fnstcw 4(%rsp)\n"
    "    movq %rsp, (%rdi)\n"
    "    movq %rsi, %rsp\n"
    "    ldmxcsr (%rsp)\n"
    "    fldcw 4(%rsp)\n"
    "    addq $8, %rsp\n"
    "    popq %r15\n"
    "    popq %r14\n"
    "    popq %r13\n"
    "    popq %r12\n"
    "    popq %rbx\n"
    "    popq %rbp\n"
    "    ret\n"
    ".size qiq_fiber_switch, .-qiq_fiber_switch\n"
    ".globl qiq_fiber_start\n"
    ".type qiq_fiber_start,@function\n"
    "qiq_fiber_start:\n"
    "    movq %r12, %rdi\n"
    "    andq $-16, %rsp\n"
    "    call *%r13\n"
    "    ud2\n"
    ".size qiq_fiber_start, .-qiq_fiber_start\n");

// The stack as qiq_fiber_switch leaves it, to "return" into
// qiq_fiber_start: the control words, six registers (r12 holding the
// fiber), and the return address, below the 16-byte aligned top.
static void *qiq_initial_frame(uint64_t *top, QiqFiber *fiber) {
    uint64_t *sp = top;
    *--sp = 0;
    *--sp = (uint64_t)(uintptr_t)qiq_fiber_start;
    *--sp = 0;                          // rbp
    *--sp = 0;                          // rbx
    *--sp = (uint64_t)(uintptr_t)fiber; // r12
    *--sp = (uint64_t)(uintptr_t)qiq_fiber_main;  // r13
    *--sp = 0;                          // r14
    *--sp = 0;                          // r15
    *--sp = 0x1F80u | ((uint64_t)0x037Fu << 32);  // MXCSR and the x87 control word, as at startup
    return sp;
}

#elif defined(__aarch64__)
// AArch64, AAPCS64: x19 to x28, the frame pointer (x29) and the link
// register (x30), the low halves of v8 to v15 (d8 to d15), and FPCR, in a
// 176-byte frame (22 slots, keeping the stack 16-byte aligned). `ret`
// returns to x30, so a new fiber's frame has qiq_fiber_start there, with
// the fiber in x19 and qiq_fiber_main in x20.
__asm__(
    ".text\n"
    ".globl qiq_fiber_switch\n"
    ".type qiq_fiber_switch,%function\n"
    "qiq_fiber_switch:\n"
    "    sub sp, sp, #176\n"
    "    stp x19, x20, [sp, #0]\n"
    "    stp x21, x22, [sp, #16]\n"
    "    stp x23, x24, [sp, #32]\n"
    "    stp x25, x26, [sp, #48]\n"
    "    stp x27, x28, [sp, #64]\n"
    "    stp x29, x30, [sp, #80]\n"
    "    stp d8, d9, [sp, #96]\n"
    "    stp d10, d11, [sp, #112]\n"
    "    stp d12, d13, [sp, #128]\n"
    "    stp d14, d15, [sp, #144]\n"
    "    mrs x9, fpcr\n"
    "    str x9, [sp, #160]\n"
    "    mov x9, sp\n"
    "    str x9, [x0]\n"
    "    mov sp, x1\n"
    "    ldr x9, [sp, #160]\n"
    "    msr fpcr, x9\n"
    "    ldp x19, x20, [sp, #0]\n"
    "    ldp x21, x22, [sp, #16]\n"
    "    ldp x23, x24, [sp, #32]\n"
    "    ldp x25, x26, [sp, #48]\n"
    "    ldp x27, x28, [sp, #64]\n"
    "    ldp x29, x30, [sp, #80]\n"
    "    ldp d8, d9, [sp, #96]\n"
    "    ldp d10, d11, [sp, #112]\n"
    "    ldp d12, d13, [sp, #128]\n"
    "    ldp d14, d15, [sp, #144]\n"
    "    add sp, sp, #176\n"
    "    ret\n"
    ".size qiq_fiber_switch, .-qiq_fiber_switch\n"
    ".globl qiq_fiber_start\n"
    ".type qiq_fiber_start,%function\n"
    "qiq_fiber_start:\n"
    "    mov x0, x19\n"
    "    blr x20\n"
    "    brk #0\n"
    ".size qiq_fiber_start, .-qiq_fiber_start\n");

static void *qiq_initial_frame(uint64_t *top, QiqFiber *fiber) {
    uint64_t *frame = top - 22;
    for (int slot = 0; slot < 22; slot++) frame[slot] = 0;  // FPCR 0: the default rounding and no traps
    frame[0] = (uint64_t)(uintptr_t)fiber;           // x19
    frame[1] = (uint64_t)(uintptr_t)qiq_fiber_main;  // x20
    frame[11] = (uint64_t)(uintptr_t)qiq_fiber_start;  // x30, where `ret` goes
    return frame;
}

#else
#error "qiq's fibers support x86-64 and AArch64"
#endif

// ---------------------------------------------------------------------------
// Timers: fibers asleep until a time, in a binary heap by deadline.

typedef struct {
    uint64_t deadline;  // CLOCK_MONOTONIC nanoseconds
    uint64_t order;     // ties wake in the order they slept
    QiqFiber *fiber;
    uint64_t wait;      // the fiber's wait it ends
} QiqTimer;

static QiqTimer *qiq_timers = NULL;
static size_t qiq_timer_count = 0;
static size_t qiq_timer_capacity = 0;
static uint64_t qiq_timer_order = 0;

static uint64_t qiq_now(void) {
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (uint64_t)now.tv_sec * 1000000000u + (uint64_t)now.tv_nsec;
}

static int qiq_timer_before(const QiqTimer *a, const QiqTimer *b) {
    return a->deadline < b->deadline || (a->deadline == b->deadline && a->order < b->order);
}

static void qiq_timer_push(uint64_t deadline, QiqFiber *fiber, uint64_t wait) {
    if (qiq_timer_count == qiq_timer_capacity) {
        qiq_timer_capacity = qiq_timer_capacity ? qiq_timer_capacity * 2 : 16;
        QiqTimer *grown = realloc(qiq_timers, qiq_timer_capacity * sizeof *qiq_timers);
        if (grown == NULL) qiq_fatal("out of memory");
        qiq_timers = grown;
    }
    size_t at = qiq_timer_count++;
    qiq_timers[at] = (QiqTimer){deadline, qiq_timer_order++, fiber, wait};
    while (at > 0) {
        size_t above = (at - 1) / 2;
        if (!qiq_timer_before(&qiq_timers[at], &qiq_timers[above])) break;
        QiqTimer held = qiq_timers[at];
        qiq_timers[at] = qiq_timers[above];
        qiq_timers[above] = held;
        at = above;
    }
}

static QiqTimer qiq_timer_pop(void) {
    QiqTimer popped = qiq_timers[0];
    qiq_timers[0] = qiq_timers[--qiq_timer_count];
    size_t at = 0;
    for (;;) {
        size_t first = at, left = 2 * at + 1, right = left + 1;
        if (left < qiq_timer_count && qiq_timer_before(&qiq_timers[left], &qiq_timers[first])) first = left;
        if (right < qiq_timer_count && qiq_timer_before(&qiq_timers[right], &qiq_timers[first])) first = right;
        if (first == at) break;
        QiqTimer held = qiq_timers[at];
        qiq_timers[at] = qiq_timers[first];
        qiq_timers[first] = held;
        at = first;
    }
    return popped;
}

// ---------------------------------------------------------------------------
// The scheduler

static void qiq_make_ready(QiqFiber *fiber);

// Wakes `fiber` if it's still parked in wait `wait`.
static void qiq_end_wait(QiqFiber *fiber, uint64_t wait) {
    if (fiber->state == QIQ_FIBER_PARKED && fiber->wait == wait) qiq_make_ready(fiber);
}

// ---------------------------------------------------------------------------
// Waiting for I/O: an epoll instance, made when first needed, with each
// descriptor a parked fiber waits on registered to wake it.

typedef struct {
    QiqFiber *fiber;
    uint64_t wait;
    bool registered;  // whether its descriptor is in the epoll instance
    // The descriptor registered: the one waited on, or a dup() of it when
    // another fiber already waits on that one (one reading a socket while
    // another writes to it), since epoll holds each descriptor once.
    int fd;
} QiqIoWaiter;

static int qiq_epoll = -1;
// Registrations: descriptors fibers are waiting on.
static int64_t qiq_io_waiting = 0;

static uint64_t qiq_begin_wait(void);
static void qiq_wait(void);
static bool qiq_take_cancel(void);
static void qiq_raise_cancelled(void);
int qiq_fibers_active(void);

// ---------------------------------------------------------------------------
// Helper threads, for work that blocks and that epoll can't wait for: file
// I/O and SQLite. A fiber hands a job to the pool and parks; a helper thread
// runs it, puts it on the finished list, and signals an eventfd that the
// scheduler's epoll watches. The work touches only C memory, never qiq
// objects (whose reference counts aren't atomic), and never throws.

typedef struct QiqJob {
    void (*work)(void *);
    void *context;
    QiqFiber *fiber;
    uint64_t wait;
    int done;
    struct QiqJob *next;
} QiqJob;

#define QIQ_POOL_THREADS 4

static pthread_mutex_t qiq_pool_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t qiq_pool_work = PTHREAD_COND_INITIALIZER;
static QiqJob *qiq_pool_queue_head = NULL;
static QiqJob *qiq_pool_queue_tail = NULL;
static QiqJob *qiq_pool_finished = NULL;
// Signalled when a job finishes (in the epoll instance, as qiq_pool_marker).
static int qiq_pool_signal = -1;
static int qiq_pool_started = 0;
static char qiq_pool_marker;

static void *qiq_pool_thread(void *unused) {
    (void)unused;
    for (;;) {
        pthread_mutex_lock(&qiq_pool_mutex);
        while (qiq_pool_queue_head == NULL) pthread_cond_wait(&qiq_pool_work, &qiq_pool_mutex);
        QiqJob *job = qiq_pool_queue_head;
        qiq_pool_queue_head = job->next;
        if (qiq_pool_queue_head == NULL) qiq_pool_queue_tail = NULL;
        pthread_mutex_unlock(&qiq_pool_mutex);
        job->work(job->context);
        pthread_mutex_lock(&qiq_pool_mutex);
        job->next = qiq_pool_finished;
        qiq_pool_finished = job;
        pthread_mutex_unlock(&qiq_pool_mutex);
        uint64_t one = 1;
        while (write(qiq_pool_signal, &one, sizeof one) < 0 && errno == EINTR) {
        }
    }
    return NULL;
}

// The scheduler, when the eventfd says jobs finished: wakes their fibers.
static void qiq_pool_collect(void) {
    uint64_t count;
    while (read(qiq_pool_signal, &count, sizeof count) < 0 && errno == EINTR) {
    }
    pthread_mutex_lock(&qiq_pool_mutex);
    QiqJob *finished = qiq_pool_finished;
    qiq_pool_finished = NULL;
    pthread_mutex_unlock(&qiq_pool_mutex);
    while (finished != NULL) {
        QiqJob *job = finished;
        finished = job->next;
        job->done = 1;
        qiq_io_waiting--;
        qiq_end_wait(job->fiber, job->wait);
    }
}

// A forked child (exec, the HTTP server's workers) has none of the parent's
// threads, and its epoll instance is the parent's: it starts afresh.
static void qiq_pool_after_fork(void) {
    pthread_mutex_init(&qiq_pool_mutex, NULL);
    pthread_cond_init(&qiq_pool_work, NULL);
    qiq_pool_queue_head = qiq_pool_queue_tail = qiq_pool_finished = NULL;
    if (qiq_pool_signal >= 0) close(qiq_pool_signal);
    if (qiq_epoll >= 0) close(qiq_epoll);
    qiq_pool_signal = qiq_epoll = -1;
    qiq_pool_started = 0;
    qiq_io_waiting = 0;
}

// The epoll instance, made when first needed. A forked child (the HTTP
// server's workers) gets one of its own (see qiq_pool_after_fork).
static void qiq_epoll_ready(void) {
    if (qiq_epoll >= 0) return;
    qiq_epoll = epoll_create1(EPOLL_CLOEXEC);
    if (qiq_epoll < 0) qiq_fatal("could not create an epoll instance");
    static int registered = 0;
    if (!registered) {
        pthread_atfork(NULL, NULL, qiq_pool_after_fork);
        registered = 1;
    }
}

static void qiq_pool_start(void) {
    qiq_epoll_ready();
    qiq_pool_signal = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    if (qiq_pool_signal < 0) qiq_fatal("could not create an eventfd for helper threads");
    struct epoll_event event = {.events = EPOLLIN, .data.ptr = &qiq_pool_marker};
    if (epoll_ctl(qiq_epoll, EPOLL_CTL_ADD, qiq_pool_signal, &event) != 0) qiq_fatal("could not watch the helper threads' eventfd");
    for (int index = 0; index < QIQ_POOL_THREADS; index++) {
        pthread_t thread;
        pthread_attr_t attributes;
        pthread_attr_init(&attributes);
        pthread_attr_setdetachstate(&attributes, PTHREAD_CREATE_DETACHED);
        // SQLite and file I/O need little stack.
        pthread_attr_setstacksize(&attributes, 512 * 1024);
        if (pthread_create(&thread, &attributes, qiq_pool_thread, NULL) != 0) qiq_fatal("could not start a helper thread");
        pthread_attr_destroy(&attributes);
    }
    qiq_pool_started = 1;
}

// Runs `work(context)`: with other fibers, on a helper thread while they
// run (the current fiber waits); otherwise right here.
void qiq_offload(void (*work)(void *), void *context) {
    if (!qiq_fibers_active()) {
        work(context);
        return;
    }
    if (!qiq_pool_started) qiq_pool_start();
    QiqJob job = {work, context, qiq_current, 0, 0, NULL};
    qiq_io_waiting++;
    job.wait = qiq_begin_wait();
    pthread_mutex_lock(&qiq_pool_mutex);
    if (qiq_pool_queue_tail != NULL) qiq_pool_queue_tail->next = &job;
    else qiq_pool_queue_head = &job;
    qiq_pool_queue_tail = &job;
    pthread_cond_signal(&qiq_pool_work);
    pthread_mutex_unlock(&qiq_pool_mutex);
    // The job lives on this fiber's stack, so the fiber waits for it to end,
    // whatever else wakes it.
    for (;;) {
        qiq_wait();
        if (job.done) break;
        job.wait = qiq_begin_wait();
    }
    // Cancelled meanwhile: the work is done, and the task hears of it now.
    if (qiq_take_cancel()) qiq_raise_cancelled();
}

// ---------------------------------------------------------------------------
// Fiber locks: one fiber at a time holds one; others wait, letting the rest
// run. For the runtime's own shared state (database results).

typedef struct QiqLockWaiter {
    QiqFiber *fiber;
    uint64_t wait;
    struct QiqLockWaiter *next;
} QiqLockWaiter;

typedef struct {
    QiqFiber *owner;
    QiqLockWaiter *head;
    QiqLockWaiter *tail;
} QiqFiberLock;

// Takes `lock`, waiting while another fiber has it. False (with the pending
// exception set) if waiting deadlocked.
bool qiq_fiber_lock(QiqFiberLock *lock) {
    while (lock->owner != NULL && lock->owner != qiq_current) {
        QiqLockWaiter waiter = {qiq_current, qiq_begin_wait(), NULL};
        if (lock->tail != NULL) lock->tail->next = &waiter;
        else lock->head = &waiter;
        lock->tail = &waiter;
        qiq_wait();
        // Off the queue, wherever it is (woken, or by something else).
        QiqLockWaiter **link = &lock->head;
        QiqLockWaiter *previous = NULL;
        while (*link != NULL && *link != &waiter) {
            previous = *link;
            link = &(*link)->next;
        }
        if (*link == &waiter) {
            *link = waiter.next;
            if (lock->tail == &waiter) lock->tail = previous;
        }
        if (qiq_pending_exception != NULL) return false;
        if (qiq_take_cancel()) {
            qiq_raise_cancelled();
            return false;
        }
    }
    lock->owner = qiq_current;
    return true;
}

void qiq_fiber_unlock(QiqFiberLock *lock) {
    lock->owner = NULL;
    if (lock->head != NULL) qiq_end_wait(lock->head->fiber, lock->head->wait);
}

// The lock on the database drivers' shared results (see sql.c).
static QiqFiberLock qiq_database_lock;

bool qiq_database_lock_take(void) {
    return qiq_fiber_lock(&qiq_database_lock);
}

void qiq_database_lock_give(void) {
    qiq_fiber_unlock(&qiq_database_lock);
}

// Waits up to `timeout_ms` (-1: no limit) for registered descriptors, and
// wakes the fibers waiting on those that are ready.
static void qiq_poll_io(int timeout_ms) {
    struct epoll_event events[64];
    int count;
    do {
        count = epoll_wait(qiq_epoll, events, 64, timeout_ms);
    } while (count < 0 && errno == EINTR);
    for (int index = 0; index < count; index++) {
        if (events[index].data.ptr == &qiq_pool_marker) {
            qiq_pool_collect();
            continue;
        }
        QiqIoWaiter *waiter = events[index].data.ptr;
        qiq_end_wait(waiter->fiber, waiter->wait);
    }
}

static void qiq_make_ready(QiqFiber *fiber) {
    fiber->state = QIQ_FIBER_READY;
    fiber->next = NULL;
    if (qiq_ready_tail != NULL) qiq_ready_tail->next = fiber;
    else qiq_ready_head = fiber;
    qiq_ready_tail = fiber;
}

// Frees (or keeps for reuse) the stack of a fiber that has ended, and keeps
// the fiber for reuse.
static void qiq_reclaim_finished(void) {
    QiqFiber *fiber = qiq_finished;
    if (fiber == NULL) return;
    qiq_finished = NULL;
    if (qiq_stack_pool_size < QIQ_STACK_POOL) {
        qiq_stack_pool[qiq_stack_pool_size++] = fiber->stack;
    } else {
        munmap(fiber->stack, QIQ_FIBER_STACK + QIQ_FIBER_GUARD);
    }
    fiber->stack = NULL;
    fiber->next = qiq_spare_fibers;
    qiq_spare_fibers = fiber;
}


// Gives a fiber that's about to run for the first time its stack, laid out
// so that switching to it starts it (see qiq_initial_frame).
static void qiq_give_stack(QiqFiber *fiber) {
    char *stack;
    if (qiq_stack_pool_size > 0) {
        stack = qiq_stack_pool[--qiq_stack_pool_size];
    } else {
        stack = mmap(NULL, QIQ_FIBER_STACK + QIQ_FIBER_GUARD, PROT_READ | PROT_WRITE,
                     MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
        if (stack == MAP_FAILED) qiq_fatal("out of memory for a task's stack");
        // A stack that grows past its end hits the guard page and stops the
        // program, rather than overwriting other memory.
        mprotect(stack, QIQ_FIBER_GUARD, PROT_NONE);
    }
#ifdef QIQ_ADDRESS_SANITIZER
    // A reused stack's shadow still marks the last fiber's frames.
    __asan_unpoison_memory_region(stack + QIQ_FIBER_GUARD, QIQ_FIBER_STACK);
#endif
    fiber->stack = stack;
    fiber->sp = qiq_initial_frame((uint64_t *)(stack + QIQ_FIBER_GUARD + QIQ_FIBER_STACK), fiber);
}

#ifdef QIQ_ADDRESS_SANITIZER
// (The sanitizer's functions are declared at the top.)
static QiqFiber *qiq_switched_from = NULL;

static void qiq_sanitizer_arrived(void *fake_stack) {
    const void *bottom;
    size_t size;
    __sanitizer_finish_switch_fiber(fake_stack, &bottom, &size);
    if (qiq_switched_from != NULL && qiq_switched_from->stack == NULL) {
        qiq_switched_from->sanitizer_bottom = bottom;
        qiq_switched_from->sanitizer_size = size;
    }
}
#endif

// Runs `to` in place of the current fiber, carrying each fiber's own
// pending exception and guarded call with it.
static void qiq_switch_to(QiqFiber *to) {
    QiqFiber *from = qiq_current;
    if (to == from) {
        to->state = QIQ_FIBER_RUNNING;
        return;
    }
    if (to->stack == NULL && to != &qiq_main_fiber) qiq_give_stack(to);
    from->pending = qiq_pending_exception;
    from->guard = qiq_guard_get();
    qiq_current = to;
    to->state = QIQ_FIBER_RUNNING;
    qiq_pending_exception = to->pending;
    to->pending = NULL;
    qiq_guard_set(to->guard);
#ifdef QIQ_ADDRESS_SANITIZER
    void *fake_stack = NULL;
    qiq_switched_from = from;
    // An ended fiber's stack is done with: NULL lets the sanitizer free
    // what it kept for it.
    if (to->stack != NULL) {
        __sanitizer_start_switch_fiber(from->state == QIQ_FIBER_DONE ? NULL : &fake_stack, to->stack + QIQ_FIBER_GUARD, QIQ_FIBER_STACK);
    } else {
        __sanitizer_start_switch_fiber(from->state == QIQ_FIBER_DONE ? NULL : &fake_stack, to->sanitizer_bottom, to->sanitizer_size);
    }
#endif
    qiq_fiber_switch(&from->sp, to->sp);
#ifdef QIQ_ADDRESS_SANITIZER
    qiq_sanitizer_arrived(fake_stack);
#endif
    // Back in `from`: whichever fiber ran before may have ended.
    qiq_reclaim_finished();
}

// The fiber to run next: the first ready one, or, when none is, the first
// woken by I/O or a timer (waiting until one is). NULL when every fiber is
// waiting on something only another fiber could do: a deadlock.
static QiqFiber *qiq_next_fiber(void) {
    for (;;) {
        if (qiq_ready_head != NULL) {
            QiqFiber *fiber = qiq_ready_head;
            qiq_ready_head = fiber->next;
            if (qiq_ready_head == NULL) qiq_ready_tail = NULL;
            return fiber;
        }
        if (qiq_timer_count == 0 && qiq_io_waiting == 0) return NULL;
        uint64_t now = qiq_now();
        uint64_t until = qiq_timer_count > 0 && qiq_timers[0].deadline > now ? qiq_timers[0].deadline - now : 0;
        if (qiq_io_waiting > 0) {
            // Milliseconds, rounded up so a timer isn't woken early.
            int timeout_ms = qiq_timer_count == 0 ? -1 : (int)((until + 999999u) / 1000000u);
            qiq_poll_io(timeout_ms);
        } else if (until > 0) {
            struct timespec duration = {.tv_sec = (time_t)(until / 1000000000u), .tv_nsec = (long)(until % 1000000000u)};
            while (nanosleep(&duration, &duration) != 0 && errno == EINTR) {
            }
        }
        now = qiq_now();
        while (qiq_timer_count > 0 && qiq_timers[0].deadline <= now) {
            QiqTimer timer = qiq_timer_pop();
            qiq_end_wait(timer.fiber, timer.wait);
        }
    }
}

// Starts a new wait for the current fiber: what wakes it must name this.
static uint64_t qiq_begin_wait(void) {
    qiq_current->state = QIQ_FIBER_PARKED;
    return ++qiq_current->wait;
}

#define QIQ_DEADLOCK "deadlock: every task is waiting (for a task, a channel, or the end of the program), so none can go on"

// Whether the current fiber was cancelled and hasn't been told: then it has
// been, and the wait it was in throws CancelledException.
static bool qiq_take_cancel(void) {
    if (!qiq_current->cancel_requested || qiq_current->cancel_delivered) return false;
    qiq_current->cancel_delivered = true;
    return true;
}

// Raises CancelledException (kind 18, from std/async).
static void qiq_raise_cancelled(void) {
    static const char text[] = "the task was cancelled";
    char *message = qiq_string_from(text, sizeof text - 1);
    qiq_raise(18, message);
    qiq_release(message);
}

// Raises the deadlock LogicException (it becomes qiq_pending_exception).
static void qiq_raise_deadlock(void) {
    char *text = qiq_string_from(QIQ_DEADLOCK, strlen(QIQ_DEADLOCK));
    qiq_raise(QIQ_LOGIC_EXCEPTION, text);
    qiq_release(text);
}

// Waits (the current fiber being parked, or asleep) until it's woken, running
// the other fibers meanwhile. A deadlock raises LogicException in the
// waiting fiber, which then goes on to see it.
static void qiq_wait(void) {
    QiqFiber *next = qiq_next_fiber();
    if (next == NULL) {
        qiq_current->state = QIQ_FIBER_RUNNING;
        qiq_raise_deadlock();
        return;
    }
    qiq_switch_to(next);
}

// Where every fiber starts, on its own stack: runs its body, then ends.
// (qiq_fiber_start calls it through r13, which spawn sets, so the reference
// is in C and link-time optimization keeps it.)
void qiq_fiber_main(QiqFiber *fiber) {
#ifdef QIQ_ADDRESS_SANITIZER
    qiq_sanitizer_arrived(NULL);
#endif
    // A fiber that ended just before this one started.
    qiq_reclaim_finished();
    void *body = fiber->body;
    // A closure's first field is its code.
    void (*code)(void *) = ((void (**)(void *))body)[0];
    code(body);
    if (qiq_pending_exception != NULL) {
        // std/async's tasks catch every exception, so this is a bug.
        qiq_fatal("internal error: an exception escaped a fiber");
    }
    qiq_release(body);
    fiber->body = NULL;
    fiber->state = QIQ_FIBER_DONE;
    qiq_alive--;
    if (qiq_alive == 0 && qiq_main_waits_for_all) {
        qiq_main_waits_for_all = 0;
        qiq_make_ready(qiq_root);
    }
    QiqFiber *next = qiq_next_fiber();
    if (next == NULL) {
        // Everything left is waiting: the main fiber hears about it.
        next = qiq_root;
        void *saved = qiq_pending_exception;
        qiq_raise_deadlock();
        next->pending = qiq_pending_exception;
        qiq_pending_exception = saved;
        qiq_main_waits_for_all = 0;
    }
    qiq_reclaim_finished();
    qiq_finished = fiber;
    qiq_switch_to(next);
    qiq_fatal("internal error: an ended fiber was resumed");
}

// A fiber, without a stack until it runs (see qiq_give_stack).
static QiqFiber *qiq_new_fiber(void) {
    if (qiq_spare_fibers != NULL) {
        QiqFiber *fiber = qiq_spare_fibers;
        qiq_spare_fibers = fiber->next;
        return fiber;
    }
    QiqFiber *fiber = calloc(1, sizeof *fiber);
    if (fiber == NULL) qiq_fatal("out of memory");
    return fiber;
}

// ---------------------------------------------------------------------------
// The primitives std/async uses

static int qiq_resolver_poll(struct pollfd *fds, nfds_t count, int timeout_ms);

void qiq_stdlib___fiber_spawn(void *body) {
    __qiq_poll_hook = qiq_resolver_poll;
    QiqFiber *fiber = qiq_new_fiber();
    qiq_retain(body);
    fiber->body = body;
    fiber->pending = NULL;
    fiber->guard = NULL;
    fiber->cancel_requested = false;
    fiber->cancel_delivered = false;
    qiq_alive++;
    qiq_make_ready(fiber);
}

int64_t qiq_stdlib___fiber_current(void) {
    return (int64_t)(uintptr_t)qiq_current;
}

void qiq_stdlib___fiber_park(void) {
    if (qiq_take_cancel()) {
        qiq_raise_cancelled();
        return;
    }
    qiq_begin_wait();
    qiq_wait();
    if (qiq_pending_exception == NULL && qiq_take_cancel()) qiq_raise_cancelled();
}

void qiq_stdlib___fiber_cancel(int64_t handle) {
    QiqFiber *fiber = (QiqFiber *)(uintptr_t)handle;
    if (fiber->state == QIQ_FIBER_DONE || fiber->cancel_requested) return;
    fiber->cancel_requested = true;
    fiber->cancel_delivered = false;
    // Woken now, whatever it's waiting for: its wait sees the request.
    if (fiber->state == QIQ_FIBER_PARKED) qiq_make_ready(fiber);
}

bool qiq_stdlib___fiber_cancelled(void) {
    return qiq_current->cancel_requested;
}

void qiq_stdlib___fiber_wake(int64_t handle) {
    QiqFiber *fiber = (QiqFiber *)(uintptr_t)handle;
    if (fiber->state == QIQ_FIBER_PARKED) qiq_make_ready(fiber);
}

void qiq_stdlib___fiber_yield(void) {
    if (qiq_ready_head == NULL) return;
    qiq_make_ready(qiq_current);
    qiq_wait();
}

// The exceptions tasks ended with that no await has seen yet.
static void **qiq_unobserved = NULL;
static size_t qiq_unobserved_count = 0;
static size_t qiq_unobserved_capacity = 0;

void qiq_stdlib___fiber_failed(void *error) {
    if (qiq_unobserved_count == qiq_unobserved_capacity) {
        qiq_unobserved_capacity = qiq_unobserved_capacity ? qiq_unobserved_capacity * 2 : 8;
        void **grown = realloc(qiq_unobserved, qiq_unobserved_capacity * sizeof *qiq_unobserved);
        if (grown == NULL) qiq_fatal("out of memory");
        qiq_unobserved = grown;
    }
    qiq_retain(error);
    qiq_unobserved[qiq_unobserved_count++] = error;
}

void qiq_stdlib___fiber_observed(void *error) {
    for (size_t index = 0; index < qiq_unobserved_count; index++) {
        if (qiq_unobserved[index] == error) {
            memmove(&qiq_unobserved[index], &qiq_unobserved[index + 1], (qiq_unobserved_count - index - 1) * sizeof *qiq_unobserved);
            qiq_unobserved_count--;
            qiq_release(error);
            return;
        }
    }
}

// At the end of the main program: waits for every task to end, then makes
// the first exception a task ended with that nothing awaited the pending
// exception, which the program reports as uncaught. Without tasks, it
// returns at once.
void qiq_fibers_finish(void) {
    if (qiq_current != qiq_root) return;
    if (qiq_alive > 0) {
        qiq_main_waits_for_all = 1;
        qiq_begin_wait();
        qiq_wait();
        qiq_main_waits_for_all = 0;
        if (qiq_pending_exception != NULL) return;
    }
    if (qiq_unobserved_count > 0) {
        // The pending exception takes the first's reference.
        qiq_pending_exception = qiq_unobserved[0];
        for (size_t index = 1; index < qiq_unobserved_count; index++) qiq_release(qiq_unobserved[index]);
        qiq_unobserved_count = 0;
    }
}

// Whether there are fibers besides the main one (so sleeping should let
// them run).
int qiq_fibers_active(void) {
    return qiq_alive > 0;
}

// std/time's sleep and usleep, while there are other fibers: parks the
// current fiber until `nanoseconds` from now, running the others meanwhile.
void qiq_fiber_sleep(uint64_t nanoseconds) {
    uint64_t deadline = qiq_now() + nanoseconds;
    // A channel or task may wake it early (it was once waiting on one); it
    // sleeps again until the time.
    while (qiq_now() < deadline) {
        if (qiq_take_cancel()) {
            qiq_raise_cancelled();
            return;
        }
        uint64_t wait = qiq_begin_wait();
        qiq_timer_push(deadline, qiq_current, wait);
        qiq_wait();
        if (qiq_pending_exception != NULL) return;
    }
}

static uint32_t qiq_epoll_events(short events) {
    uint32_t mapped = 0;
    if (events & POLLIN) mapped |= EPOLLIN | EPOLLRDHUP;
    if (events & POLLOUT) mapped |= EPOLLOUT;
    return mapped;
}

// poll(), for the runtime's sockets and pipes: with other fibers, the
// current one waits for a descriptor to be ready (or the timeout) while the
// others run. Returns as poll() does, with each `revents` set.
// A cancelled fiber's wait raises CancelledException and fails with
// ECANCELED, unless `cancellable` is false (musl's resolver, which would
// retry until its own timeout: the lookup finishes, and the next wait sees
// the cancellation).
static int qiq_poll_with(struct pollfd *fds, nfds_t count, int timeout_ms, bool cancellable) {
    if (!qiq_fibers_active()) return poll(fds, count, timeout_ms);
    uint64_t deadline = timeout_ms < 0 ? 0 : qiq_now() + (uint64_t)timeout_ms * 1000000u;
    QiqIoWaiter *waiters = malloc(count * sizeof *waiters);
    if (waiters == NULL) qiq_fatal("out of memory");
    for (;;) {
        int ready = poll(fds, count, 0);
        if (ready != 0 || (timeout_ms >= 0 && qiq_now() >= deadline)) {
            free(waiters);
            return ready;
        }
        if (cancellable && qiq_take_cancel()) qiq_raise_cancelled();
        // Not while an exception is on its way (a cancellation, above or
        // earlier in the same runtime call).
        if (qiq_pending_exception != NULL) {
            free(waiters);
            errno = ECANCELED;
            return -1;
        }
        qiq_epoll_ready();
        uint64_t wait = qiq_begin_wait();
        nfds_t registered = 0;
        for (nfds_t index = 0; index < count; index++) {
            // Negative descriptors are ignored, as poll() ignores them.
            waiters[index] = (QiqIoWaiter){qiq_current, wait, false, fds[index].fd};
            if (fds[index].fd < 0) continue;
            struct epoll_event event = {.events = qiq_epoll_events(fds[index].events), .data.ptr = &waiters[index]};
            int added = epoll_ctl(qiq_epoll, EPOLL_CTL_ADD, fds[index].fd, &event);
            if (added != 0 && errno == EEXIST) {
                int copy = fcntl(fds[index].fd, F_DUPFD_CLOEXEC, 0);
                if (copy >= 0) {
                    added = epoll_ctl(qiq_epoll, EPOLL_CTL_ADD, copy, &event);
                    if (added == 0) waiters[index].fd = copy;
                    else close(copy);
                }
            }
            if (added == 0) {
                waiters[index].registered = true;
                registered++;
            }
        }
        if (registered == 0) {
            // Nothing epoll can watch (as for a regular file): poll as before.
            qiq_current->state = QIQ_FIBER_RUNNING;
            free(waiters);
            return poll(fds, count, timeout_ms);
        }
        qiq_io_waiting += (int64_t)registered;
        if (timeout_ms >= 0) qiq_timer_push(deadline, qiq_current, wait);
        qiq_wait();
        for (nfds_t index = 0; index < count; index++) {
            if (!waiters[index].registered) continue;
            epoll_ctl(qiq_epoll, EPOLL_CTL_DEL, waiters[index].fd, NULL);
            if (waiters[index].fd != fds[index].fd) close(waiters[index].fd);
        }
        qiq_io_waiting -= (int64_t)registered;
        if (qiq_pending_exception != NULL) {
            free(waiters);
            errno = EIO;
            return -1;
        }
    }
}

int qiq_poll(struct pollfd *fds, nfds_t count, int timeout_ms) {
    return qiq_poll_with(fds, count, timeout_ms, true);
}

// musl's resolver's wait (see __qiq_poll_hook).
static int qiq_resolver_poll(struct pollfd *fds, nfds_t count, int timeout_ms) {
    return qiq_poll_with(fds, count, timeout_ms, false);
}

// In a worker process just forked (std/async's parallel): the fiber that
// forked it is the only one it runs. The others it was copied with stay as
// they were, never to run here, and their timers and waits are dropped.
void qiq_fiber_become_root(void) {
    qiq_root = qiq_current;
    qiq_ready_head = qiq_ready_tail = NULL;
    qiq_timer_count = 0;
    qiq_alive = 0;
    qiq_main_waits_for_all = 0;
    qiq_unobserved_count = 0;
    // (The helper threads and epoll instance were reset by the fork handler.)
    qiq_io_waiting = 0;
}
