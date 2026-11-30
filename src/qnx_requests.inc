/* SPDX-License-Identifier: MIT
 * Request lifetime is independent of client wait lifetime. Never cancel a
 * foreign callback thread: it may own locks in third-party code.
 */
static _Thread_local int dispatching;
static _Thread_local struct open_file *deferred_ocbs;
static void drain_closed_ocbs(void);
static void *release_worker(void *);
static unsigned pool_serial;
static _Thread_local unsigned namespace_depth;
static _Thread_local int namespace_exclusive;
static _Thread_local struct node *operation_owner;
/* Node whose attributes this request already fetched under its operation lock. */
static _Thread_local struct node *fresh_attr;
/* Advances whenever any per-file operation lock is released or a deferred
 * flush/release runs: the points after which a file's attributes may differ.
 * An unchanged value proves that attributes read earlier are still current. */
static _Atomic uint64_t operation_epoch;
static void operation_unlock(pthread_mutex_t *mutex)
{
    atomic_fetch_add(&operation_epoch, 1);
    pthread_mutex_unlock(mutex);
}
#define REQUEST_LIMIT 32
#define OCB_LIMIT 1024
/* Handles kept for root, so that no other user can lock root, the system's
 * managers or qfuse-unmount out of a mount by holding every handle. */
#define OCB_ROOT_RESERVE 64
/* A close may queue briefly for a flush callback, but it must never trap its
 * caller. Process exit closes descriptors on behalf of a client that can no
 * longer be unblocked, so the wait is bounded in time and in receiver threads. */
#define CLOSE_WAIT_NS 1000000000ULL
#define CLOSE_WAITERS 16
static unsigned payload_requests, cancelled_requests, close_waiters;
static pthread_mutex_t state_mutex;
static pthread_once_t state_once = PTHREAD_ONCE_INIT;
static int state_error;
static _Thread_local unsigned state_depth;
static pthread_mutex_t pending_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t payload_ready = PTHREAD_COND_INITIALIZER;
static struct qf_path_gate namespace_gate;
static _Thread_local struct qf_path_lease namespace_lease;
struct pending_request {
    rcvid_t rcvid;
    resmgr_context_t *context;
    int waiting, interrupt_requested, payload, close_wait;
    /* Who asked, for the system log. */
    pid_t client;
    int priority;
    unsigned type;
    uint64_t arrived;
    struct open_handle *handle;
    uint64_t close_deadline, deadline;
    _Atomic int cancelled, close_expired;
    struct pending_request *next;
};
static struct pending_request *pending;
static _Thread_local struct pending_request *current_request;
static _Thread_local unsigned callback_depth;
static int init_recursive_mutex(pthread_mutex_t *mutex)
{
    pthread_mutexattr_t attr;
    int e = pthread_mutexattr_init(&attr);
    if (!e) {
        e = pthread_mutexattr_settype(&attr, PTHREAD_MUTEX_RECURSIVE);
        if (!e)
            e = pthread_mutexattr_setprotocol(&attr, PTHREAD_PRIO_INHERIT);
        if (!e)
            e = pthread_mutex_init(mutex, &attr);
        pthread_mutexattr_destroy(&attr);
    }
    return e;
}
static void init_state_mutex(void)
{
    state_error = init_recursive_mutex(&state_mutex);
    if (!state_error)
        state_error = qf_gate_init(&namespace_gate);
}
static void state_lock(void)
{
    pthread_once(&state_once, init_state_mutex);
    if (state_error || pthread_mutex_lock(&state_mutex))
        abort();
    state_depth++;
}
static void state_unlock(void)
{
    if (!state_depth)
        abort();
    state_depth--;
    if (pthread_mutex_unlock(&state_mutex))
        abort();
}
static unsigned state_drop(void)
{
    unsigned depth = state_depth;
    while (state_depth)
        state_unlock();
    return depth;
}
static void state_restore(unsigned depth)
{
    while (depth--)
        state_lock();
}
static int request_cancelled(void)
{
    return current_request && atomic_load(&current_request->cancelled);
}
static uint64_t monotonic_ns(void)
{
    struct timespec t;
    if (clock_gettime(CLOCK_MONOTONIC, &t))
        abort();
    return (uint64_t)t.tv_sec * 1000000000ULL + (uint64_t)t.tv_nsec;
}
/* A queued close gives up when its client is unblocked, its handle was already
 * interrupted, or the cancel monitor reports that its deadline has passed. */
static int close_abandoned(struct pending_request *r)
{
    return atomic_load(&r->cancelled) || atomic_load(&r->close_expired) ||
           (r->handle && atomic_load(&r->handle->interrupted));
}
static void close_wait_begin(void)
{
    pthread_mutex_lock(&pending_mutex);
    current_request->close_deadline = monotonic_ns() + CLOSE_WAIT_NS;
    current_request->close_wait = 1;
    pthread_mutex_unlock(&pending_mutex);
}
static void close_wait_end(void)
{
    pthread_mutex_lock(&pending_mutex);
    current_request->close_deadline = 0;
    current_request->close_wait = 0;
    pthread_mutex_unlock(&pending_mutex);
}
static void request_handle(struct open_handle *handle)
{
    if (!current_request)
        return;
    pthread_mutex_lock(&pending_mutex);
    current_request->handle = handle;
    if (atomic_load(&current_request->cancelled))
        atomic_store(&handle->interrupted, 1);
    pthread_mutex_unlock(&pending_mutex);
}
/* Unlink, rename and rmdir wait here for a release that is on its way. The
 * condition uses the monotonic clock; see settle_start(). */
static pthread_mutex_t settle_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t settle_changed;
static uint64_t settle_epoch;
static int settle_start(void)
{
    pthread_condattr_t attr;
    int e = pthread_condattr_init(&attr);
    if (e)
        return e;
    e = pthread_condattr_setclock(&attr, CLOCK_MONOTONIC);
    if (!e)
        e = pthread_cond_init(&settle_changed, &attr);
    pthread_condattr_destroy(&attr);
    return e;
}
static void settle_notify(void)
{
    pthread_mutex_lock(&settle_mutex);
    settle_epoch++;
    pthread_cond_broadcast(&settle_changed);
    pthread_mutex_unlock(&settle_mutex);
}
static void namespace_changed(void)
{
    pthread_mutex_lock(&release_mutex);
    release_epoch++;
    pthread_cond_signal(&release_ready);
    pthread_mutex_unlock(&release_mutex);
}
static unsigned deadline_replies;
/* ERROR is -1 to let the kernel select EINTR or ETIMEDOUT for a client that
 * asked to be unblocked, or the error to give a client that did not ask. */
static void cancel_request(struct pending_request *r, int error)
{
    if (!atomic_load(&r->cancelled)) {
        atomic_store(&r->cancelled, 1);
        if (r->handle)
            atomic_store(&r->handle->interrupted, 1);
        cancelled_requests++;
        pthread_cond_broadcast(&payload_ready);
        qf_gate_notify(&namespace_gate);
        namespace_changed();
        settle_notify();
        MsgError(r->rcvid, error);
        unsigned long long waited = (unsigned long long)((monotonic_ns() - r->arrived) / 1000000ULL);
        if (error == ETIMEDOUT)
            qf_log(SLOG2_WARNING,
                   "%s: deadline: client pid %d at priority %d got ETIMEDOUT after %llu ms "
                   "(message type 0x%x); the callback is still running",
                   server.owner->mountpoint, (int)r->client, r->priority, waited, r->type);
        else
            qf_log(SLOG2_INFO,
                   "%s: client pid %d at priority %d stopped waiting after %llu ms "
                   "(message type 0x%x); the callback is still running",
                   server.owner->mountpoint, (int)r->client, r->priority, waited, r->type);
    }
}
static void cancel_waiter(struct pending_request *r)
{
    cancel_request(r, -1);
}
static void waiting_begin(void)
{
    if (!current_request)
        return;
    pthread_mutex_lock(&pending_mutex);
    current_request->waiting = 1;
    struct _msg_info info;
    if (!atomic_load(&current_request->cancelled) && MsgInfo(current_request->rcvid, &info) != -1 &&
        (info.flags & _NTO_MI_UNBLOCK_REQ))
        current_request->interrupt_requested = 1;
    if (current_request->interrupt_requested)
        cancel_waiter(current_request);
    pthread_mutex_unlock(&pending_mutex);
}
static void waiting_end(void)
{
    if (!current_request)
        return;
    pthread_mutex_lock(&pending_mutex);
    current_request->waiting = callback_depth != 0;
    /* rcvid values may be reused by a later send from the same client.
     * Invalidate this worker's context before any late SDK automatic reply.
     * The SDK retains its OCB binding while this handler is still running. */
    if (atomic_load(&current_request->cancelled))
        current_request->context->rcvid = -1;
    pthread_mutex_unlock(&pending_mutex);
}
static int claim_payload(void)
{
    if (!current_request || current_request->payload)
        return 1;
    pthread_mutex_lock(&pending_mutex);
    int available = payload_requests < REQUEST_LIMIT;
    if (available) {
        payload_requests++;
        current_request->payload = 1;
    }
    pthread_mutex_unlock(&pending_mutex);
    return available;
}
/* A healthy close is lifecycle work, but a supplied flush is a callback.
 * Queue for callback admission instead of turning normal load into close errors.
 * The monitor wakes this wait on client unblock and on the close deadline. At
 * most CLOSE_WAITERS closes queue here, so stalled callbacks plus exiting
 * clients cannot consume every receiver; the rest defer their flush at once.
 */
static int claim_payload_wait(void)
{
    if (!current_request || current_request->payload)
        return 1;
    unsigned depth = state_drop();
    waiting_begin();
    pthread_mutex_lock(&pending_mutex);
    int e = 0, queued = close_waiters < CLOSE_WAITERS;
    close_waiters += queued;
    while (queued && payload_requests >= REQUEST_LIMIT && !close_abandoned(current_request)) {
        e = pthread_cond_wait(&payload_ready, &pending_mutex);
        if (e)
            break;
    }
    close_waiters -= queued;
    int available =
        !e && payload_requests < REQUEST_LIMIT && !close_abandoned(current_request);
    if (available) {
        payload_requests++;
        current_request->payload = 1;
    }
    pthread_mutex_unlock(&pending_mutex);
    waiting_end();
    state_restore(depth);
    return available;
}
static int operation_abandoned(void)
{
    return request_cancelled() ||
           (current_request && current_request->close_wait && close_abandoned(current_request));
}
static int namespace_cancelled(void *p)
{
    struct pending_request *r = p;
    return r && (atomic_load(&r->cancelled) || (r->close_wait && close_abandoned(r)));
}
static int namespace_enter(const char *const *paths, unsigned count, int exclusive, int wait)
{
    if (namespace_depth)
        return 0;
    const char *serial[] = {"/"};
    if (pool_serial) {
        paths = serial;
        count = 1;
        exclusive = 1;
    }
    waiting_begin();
    unsigned depth = wait ? state_drop() : 0;
    int e = qf_gate_enter(&namespace_gate, &namespace_lease, paths, count, exclusive,
                          namespace_cancelled, current_request, wait);
    if (wait)
        state_restore(depth);
    waiting_end();
    if (wait && e)
        namespace_changed();
    if (!e) {
        namespace_depth = 1;
        namespace_exclusive = exclusive;
    }
    return e;
}
static void namespace_leave(void)
{
    if (!namespace_depth)
        return;
    namespace_depth = 0;
    namespace_exclusive = 0;
    qf_gate_leave(&namespace_gate, &namespace_lease);
    namespace_changed();
}
/* Node paths may move while a request sleeps behind rename. Physical OCB
 * references pin the node; copy its path under state, acquire the lease, then
 * revalidate before any callback sees that path. */
static int namespace_node(struct node *n, int exclusive, int wait)
{
    if (namespace_depth)
        return 0;
    for (;;) {
        state_lock();
        char path[4097];
        strcpy(path, n->path);
        const char *paths[] = {path};
        int mode = exclusive < 0 ? n->hidden && n->physical_ocbs == 1 : exclusive;
        int e = namespace_enter(paths, 1, mode, wait);
        if (e) {
            state_unlock();
            return e;
        }
        int same = !strcmp(path, n->path) &&
                   (exclusive >= 0 || mode == (n->hidden && n->physical_ocbs == 1));
        state_unlock();
        if (same)
            return 0;
        namespace_leave();
        if (!wait)
            return EAGAIN;
    }
}
static int namespace_connect(resmgr_context_t *);
static int borrow_namespace(void)
{
    const char *paths[] = {"/"};
    return !namespace_enter(paths, 1, 0, 0);
}
static void callback_priority(int client, int entering);
static int callback_pause(unsigned *depth)
{
    /* Control messages cannot smuggle a foreign callback past admission. */
    if (current_request && (!claim_payload() || !borrow_namespace()))
        return -EAGAIN;
    callback_depth++;
    waiting_begin();
    /* The filesystem's own code runs under the priority ceiling. */
    if (current_request && callback_depth == 1)
        callback_priority(current_request->priority, 1);
    *depth = state_drop();
    return 0;
}
static void callback_resume(unsigned depth)
{
    /* Back to QFuse's level first, while the request still counts as
     * waiting: a worker starved at the ceiling after its callback returned can
     * then still be answered at the client's deadline. */
    if (current_request && callback_depth == 1)
        callback_priority(current_request->priority, 0);
    state_restore(depth);
    callback_depth--;
    waiting_end();
}
static int unblock_request(resmgr_context_t *ctp)
{
    struct _msg_info info;
    pthread_mutex_lock(&pending_mutex);
    if (MsgInfo(ctp->rcvid, &info) != -1 && (info.flags & _NTO_MI_UNBLOCK_REQ)) {
        /* A request that has already replied stays listed until its worker
         * unwinds, and its receive ID may already belong to a new send from the
         * same client. Mark every match rather than stopping at the first. */
        for (struct pending_request *r = pending; r; r = r->next) {
            if (r->rcvid == ctp->rcvid && !atomic_load(&r->cancelled)) {
                r->interrupt_requested = 1;
                if (r->waiting)
                    cancel_waiter(r);
            }
        }
    }
    pthread_mutex_unlock(&pending_mutex);
    return _RESMGR_NOREPLY;
}
static int unblock_io(resmgr_context_t *c, io_pulse_t *m, iofunc_ocb_t *o)
{
    (void)m;
    (void)o;
    return unblock_request(c);
}
static int unblock_connect(resmgr_context_t *c, io_pulse_t *m, iofunc_attr_t *a, void *v)
{
    (void)m;
    (void)a;
    (void)v;
    return unblock_request(c);
}
static int attr_state_lock(iofunc_attr_t *attr)
{
    (void)attr;
    state_lock();
    return EOK;
}
static int attr_state_unlock(iofunc_attr_t *attr)
{
    (void)attr;
    state_unlock();
    return EOK;
}
static int attr_state_trylock(iofunc_attr_t *attr)
{
    (void)attr;
    pthread_once(&state_once, init_state_mutex);
    if (state_error)
        return state_error;
    int e = pthread_mutex_trylock(&state_mutex);
    if (!e)
        state_depth++;
    return e;
}
/* A kernel wait retains the mutex's priority-inheritance protocol. Periodic
 * monotonic deadlines let an unblocked client abandon a lock it never owned;
 * its dispatcher can then unwind and return the admission slot. Never unlock
 * a mutex on behalf of a thread already executing a foreign callback. */
static int operation_lock(pthread_mutex_t *mutex)
{
    if (!current_request)
        return pthread_mutex_lock(mutex);
    if (operation_abandoned())
        return ECANCELED;
    int e = pthread_mutex_trylock(mutex);
    while (e == EBUSY || e == ETIMEDOUT) {
        if (operation_abandoned())
            return ECANCELED;
        struct timespec deadline;
        if (clock_gettime(CLOCK_MONOTONIC, &deadline))
            return errno;
        deadline.tv_nsec += 10000000;
        if (deadline.tv_nsec >= 1000000000) {
            deadline.tv_sec++;
            deadline.tv_nsec -= 1000000000;
        }
        e = pthread_mutex_clocklock(mutex, CLOCK_MONOTONIC, &deadline);
    }
    if (!e && operation_abandoned()) {
        operation_unlock(mutex);
        return ECANCELED;
    }
    return e;
}
static int lock_ocb(resmgr_context_t *c, void *v, iofunc_ocb_t *o)
{
    request_handle(((struct open_file *)o)->handle);
    waiting_begin();
    struct node *n = (struct node *)o->attr;
    int e = 0;
    if (current_request && current_request->payload) {
        e = namespace_node(n, 0, 1);
        waiting_begin();
        if (!e)
            e = operation_lock(&n->operation_mutex);
        if (!e)
            operation_owner = n;
    }
    if (!e) {
        e = iofunc_lock_ocb_default(c, v, o);
        if (e && operation_owner) {
            operation_unlock(&n->operation_mutex);
            operation_owner = NULL;
        }
    }
    if (!e)
        state_lock();
    waiting_end();
    return e;
}
static int unlock_ocb(resmgr_context_t *c, void *v, iofunc_ocb_t *o)
{
    int e = iofunc_unlock_ocb_default(c, v, o);
    if (operation_owner) {
        operation_unlock(&operation_owner->operation_mutex);
        operation_owner = NULL;
    }
    state_unlock();
    return e;
}
static int guarded_reply(resmgr_context_t *c, void *data, size_t size)
{
    return request_cancelled() ? 0 : resmgr_msgreply(c, data, size);
}
static int guarded_replyv(resmgr_context_t *c, const iov_t *iov, int parts)
{
    return request_cancelled() ? 0 : resmgr_msgreplyv(c, iov, parts);
}
/* SDK calls above retain their native declarations; only backend replies use
 * these guards. Cancellation is only issued while a request is waiting. */
#define resmgr_msgreply guarded_reply
#define resmgr_msgreplyv guarded_replyv
