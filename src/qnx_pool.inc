/* SPDX-License-Identifier: MIT
 * Worker contexts outlive thread_pool_destroy()'s return; drain them before
 * destroying dispatch or session state. The state mutex is held only around
 * backend state, never around third-party callbacks. Per-file operation
 * locks serialize same-file I/O; the namespace gate protects path lifetimes.
 */
static pthread_mutex_t pool_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t pool_drained = PTHREAD_COND_INITIALIZER;
static unsigned pool_contexts;
static dispatch_context_t *pool_alloc(dispatch_t *d)
{
    dispatch_context_t *ctp = dispatch_context_alloc(d);
    if (ctp) {
        pthread_mutex_lock(&pool_mutex);
        pool_contexts++;
        pthread_mutex_unlock(&pool_mutex);
    }
    return ctp;
}
static void pool_free(dispatch_context_t *ctp)
{
    dispatch_context_free(ctp);
    pthread_mutex_lock(&pool_mutex);
    pool_contexts--;
    pthread_cond_broadcast(&pool_drained);
    pthread_mutex_unlock(&pool_mutex);
}
static int namespace_mutation(resmgr_context_t *c)
{
    if (pool_serial)
        return 1;
    if (c->msg->type != _IO_CONNECT)
        return 0;
    unsigned subtype = c->msg->connect.subtype;
    return (subtype != _IO_CONNECT_OPEN && subtype != _IO_CONNECT_COMBINE &&
            subtype != _IO_CONNECT_COMBINE_CLOSE && subtype != _IO_CONNECT_READLINK) ||
           (c->msg->connect.ioflag & (O_CREAT | O_TRUNC));
}
static int control_message(resmgr_context_t *c)
{
    if (c->msg->type == _IO_CONNECT || (c->msg->read.i.combine_len & _IO_COMBINE_FLAG))
        return 0;
    switch (c->msg->type) {
    case _IO_DUP:
    case _IO_OPENFD:
    case _IO_CLOSE:
    case _IO_DEVCTL:
    case _IO_MMAP:
    case _IO_FDINFO:
    case _IO_PATHCONF:
        return 1;
    default:
        return 0;
    }
}
/* With a priority ceiling the channel does not inherit, so a worker waits at
 * a fixed priority: the ceiling, or the deadline's priority when that is
 * higher. A blocked receiver uses no CPU. QFuse's own handling of a request
 * then runs at the client's priority, capped at that same level, and only the
 * filesystem's callbacks drop to the ceiling (callback_pause). So a request
 * sent while threads above the ceiling keep every CPU busy is still received
 * and reaches the point where its deadline can be answered, while third-party
 * code never runs above the ceiling. */
static int receive_priority(void)
{
    if (server.deadline_ns && server.deadline_priority > server.ceiling)
        return server.deadline_priority;
    return server.ceiling;
}
static dispatch_context_t *pool_block(dispatch_context_t *ctp)
{
    if (server.ceiling)
        pthread_setschedprio(pthread_self(), receive_priority());
    return dispatch_block(ctp);
}
static void capped_priority(int client, int cap)
{
    if (server.ceiling)
        pthread_setschedprio(pthread_self(), client < cap ? client : cap);
}
static void work_priority(int client)
{
    capped_priority(client, server.ceiling);
}
static void callback_priority(int client, int entering)
{
    capped_priority(client, entering ? server.ceiling : receive_priority());
}
static void monitor_follow(int priority);
/* Linux FUSE lets only the user that mounted a filesystem use it unless it was
 * mounted with allow_other. QFuse does the same at every path lookup, and also
 * lets root through, since the QNX system's own managers run as root. A file
 * already open is not checked again, as on Linux. */
static int connect_allowed(resmgr_context_t *c)
{
    if (server.owner->allow_other)
        return 0;
    struct _client_info info;
    if (ConnectClientInfo(c->info.scoid, &info, 0) == -1)
        return errno;
    return info.cred.euid == 0 || info.cred.euid == server.owner->mounter ? 0 : EACCES;
}
static int pool_handler(dispatch_context_t *ctp)
{
    resmgr_context_t *c = &ctp->resmgr_context;
    /* Pulses, including client unblocks, must never wait on backend state. */
    if (c->rcvid <= 0) {
        work_priority(server.ceiling);
        dispatching++;
        int result = dispatch_handler(ctp);
        dispatching--;
        drain_closed_ocbs();
        return result;
    }
    int control = control_message(c);
    struct pending_request r = {.rcvid = c->rcvid, .context = c, .payload = !control,
                                .client = c->info.pid, .priority = c->info.priority,
                                .type = c->msg->type, .arrived = monotonic_ns()};
    atomic_init(&r.cancelled, 0);
    atomic_init(&r.close_expired, 0);
    if (server.deadline_ns && !control && c->info.priority >= server.deadline_priority)
        r.deadline = r.arrived + server.deadline_ns;
    pthread_mutex_lock(&pending_mutex);
    if (r.payload && payload_requests == REQUEST_LIMIT) {
        pthread_mutex_unlock(&pending_mutex);
        MsgError(c->rcvid, EAGAIN);
        return 0;
    }
    payload_requests += r.payload;
    r.next = pending;
    pending = &r;
    monitor_follow(r.priority);
    pthread_mutex_unlock(&pending_mutex);
    /* The request is known to the monitor now, which follows the client's
     * priority. QFuse's handling runs at the client's priority up to the
     * receive level; callbacks run under the ceiling. */
    capped_priority(c->info.priority, receive_priority());
    current_request = &r;
    fresh_attr = NULL;
    int e = 0;
    if (!control && c->msg->type == _IO_CONNECT)
        e = connect_allowed(c);
    if (!e && !control && c->msg->type == _IO_CONNECT)
        e = namespace_connect(c);
    int result;
    if (e || request_cancelled()) {
        if (!request_cancelled())
            MsgError(c->rcvid, e);
        namespace_leave();
        result = 0;
    } else {
        dispatching++;
        result = dispatch_handler(ctp);
        dispatching--;
    }
    pthread_mutex_lock(&pending_mutex);
    struct pending_request **link = &pending;
    while (*link && *link != &r)
        link = &(*link)->next;
    if (*link)
        *link = r.next;
    payload_requests -= r.payload;
    if (r.payload)
        pthread_cond_broadcast(&payload_ready);
    pthread_mutex_unlock(&pending_mutex);
    current_request = NULL;
    fresh_attr = NULL;
    drain_closed_ocbs();
    namespace_leave();
    return result;
}
/* A receiver-independent fallback handles kernel unblock flags even when all
 * dispatch workers are inside foreign callbacks or waiting for per-file locks.
 * It also expires queued closes. It never takes per-file or state locks,
 * invokes callbacks, or consumes SDK pulses. */
static _Atomic int cancel_monitor_stop;
/* The monitor answers clients that gave up and clients past the deadline, so
 * it must run whenever they would: at the priority of the most important
 * client it is watching, not at the server's own. Otherwise any thread busy
 * above the server's priority starves it, and the deadline never fires. A
 * starved thread cannot raise itself, so the worker that receives a request,
 * which runs at the client's priority, raises the monitor; the monitor lowers
 * itself again when no such client is waiting. Guarded by pending_mutex. */
static pthread_t monitor_thread;
static int monitor_running, monitor_base, monitor_now;
/* The monitor follows the waiting client's priority even above a priority
 * ceiling: it runs no filesystem code, it only answers the client at its
 * deadline, and a deadline that load between the ceiling and the client could
 * delay would not be one. */
static int monitor_cap(int priority)
{
    return priority < monitor_base ? monitor_base : priority;
}
static void monitor_follow(int priority)
{
    priority = monitor_cap(priority);
    if (monitor_running && priority > monitor_now &&
        !pthread_setschedprio(monitor_thread, priority))
        monitor_now = priority;
}
static void *cancel_monitor(void *unused)
{
    (void)unused;
    while (!atomic_load(&cancel_monitor_stop)) {
        uint64_t current = monotonic_ns();
        int expired = 0;
        long pause_ns = 10000000;
        pthread_mutex_lock(&pending_mutex);
        for (struct pending_request *r = pending; r; r = r->next) {
            struct _msg_info info;
            if (r->waiting && !atomic_load(&r->cancelled) && MsgInfo(r->rcvid, &info) != -1 &&
                (info.flags & _NTO_MI_UNBLOCK_REQ)) {
                r->interrupt_requested = 1;
                cancel_waiter(r);
            }
            /* The server's own deadline, for a client that set none. Like an
             * unblock, it answers the client and leaves the callback alone. */
            if (r->deadline && r->waiting && !atomic_load(&r->cancelled)) {
                if (current >= r->deadline) {
                    deadline_replies++;
                    cancel_request(r, ETIMEDOUT);
                } else if (r->deadline - current < (uint64_t)pause_ns)
                    pause_ns = (long)(r->deadline - current);
            }
            /* A close sent for an exiting client has nobody left to unblock. */
            if (r->close_deadline && current >= r->close_deadline &&
                !atomic_load(&r->close_expired)) {
                atomic_store(&r->close_expired, 1);
                expired = 1;
            }
        }
        if (expired) {
            pthread_cond_broadcast(&payload_ready);
            qf_gate_notify(&namespace_gate);
        }
        int wanted = monitor_base;
        for (struct pending_request *r = pending; r; r = r->next)
            if (!atomic_load(&r->cancelled) && monitor_cap(r->priority) > wanted)
                wanted = monitor_cap(r->priority);
        if (wanted < monitor_now && !pthread_setschedprio(pthread_self(), wanted))
            monitor_now = wanted;
        pthread_mutex_unlock(&pending_mutex);
        struct timespec pause = {0, pause_ns < 500000 ? 500000 : pause_ns};
        nanosleep(&pause, NULL);
    }
    return NULL;
}
static int serve_pool(unsigned workers)
{
    pthread_once(&state_once, init_state_mutex);
    if (state_error)
        return -state_error;
    pool_serial = workers == 1;
    pthread_mutex_lock(&pending_mutex);
    cancelled_requests = 0;
    pthread_mutex_unlock(&pending_mutex);
    thread_pool_attr_t a = {0};
    a.handle = server.dispatch;
    a.block_func = pool_block;
    a.unblock_func = dispatch_unblock;
    a.handler_func = pool_handler;
    a.context_alloc = pool_alloc;
    a.context_free = pool_free;
    a.lo_water = workers < 2 ? 2 : workers;
    a.hi_water = a.lo_water;
    a.maximum = 64;
    a.increment = 1;
    thread_pool_t *pool = thread_pool_create(&a, 0);
    if (!pool)
        return -errno;
    pthread_t monitor, releaser;
    release_stop = 0;
    atomic_store(&cancel_monitor_stop, 0);
    struct sched_param own;
    int policy;
    pthread_getschedparam(pthread_self(), &policy, &own);
    pthread_mutex_lock(&pending_mutex);
    monitor_base = monitor_now = own.sched_priority;
    int monitor_error = pthread_create(&monitor, NULL, cancel_monitor, NULL);
    monitor_thread = monitor;
    monitor_running = !monitor_error;
    pthread_mutex_unlock(&pending_mutex);
    if (monitor_error) {
        thread_pool_destroy(pool);
        return -monitor_error;
    }
    int release_error = pthread_create(&releaser, NULL, release_worker, NULL);
    if (release_error) {
        pthread_mutex_lock(&pending_mutex);
        monitor_running = 0;
        pthread_mutex_unlock(&pending_mutex);
        atomic_store(&cancel_monitor_stop, 1);
        pthread_join(monitor, NULL);
        thread_pool_destroy(pool);
        return -release_error;
    }
    if (thread_pool_start(pool)) {
        int e = errno;
        thread_pool_destroy(pool);
        stop_release_worker(releaser);
        pthread_mutex_lock(&pending_mutex);
        monitor_running = 0;
        pthread_mutex_unlock(&pending_mutex);
        atomic_store(&cancel_monitor_stop, 1);
        pthread_join(monitor, NULL);
        return -e;
    }
    atomic_store(&admin_phase, QFUSE_ADMIN_SERVING);
    int signal_number;
    int e = sigwait(&server.signals, &signal_number);
    if (!e)
        server.owner->session.interrupted = signal_number;
    atomic_store(&admin_phase, QFUSE_ADMIN_STOPPING);
    qf_log(SLOG2_INFO, "%s: stopping (signal %d); %u request(s) were answered at the deadline",
           server.owner->mountpoint, e ? 0 : signal_number, deadline_replies);
    unsigned long cache_hits, cache_misses;
    qf_attr_cache_counts(&server.session, &cache_hits, &cache_misses);
    if (cache_hits + cache_misses)
        qf_log(SLOG2_INFO, "%s: attribute cache answered %lu getattr call(s); %lu went to the filesystem",
               server.owner->mountpoint, cache_hits, cache_misses);
    atomic_store(&server.stopping, 1);
    /* Leave the namespace first: a worker stuck in a callback can keep the pool
     * from draining for ever, and until the name is gone new clients would be
     * sent to a server that no longer receives. Open files keep working until
     * the full detach in fuse_unmount(). */
    if (server.path_id != -1)
        resmgr_detach(server.dispatch, server.path_id, _RESMGR_DETACH_PATHNAME);
    int destroyed = thread_pool_destroy(pool);
    int saved = errno;
    pthread_mutex_lock(&pool_mutex);
    while (pool_contexts)
        pthread_cond_wait(&pool_drained, &pool_mutex);
    pthread_mutex_unlock(&pool_mutex);
    stop_release_worker(releaser);
    pthread_mutex_lock(&pending_mutex);
    monitor_running = 0;
    pthread_mutex_unlock(&pending_mutex);
    atomic_store(&cancel_monitor_stop, 1);
    pthread_join(monitor, NULL);
    if (e)
        return -e;
    return destroyed ? -saved : 0;
}
