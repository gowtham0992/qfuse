/* SPDX-License-Identifier: MIT
 * All dispatch workers may be occupied. Kernel unblock monitoring must still
 * service timeouts, without cancelling foreign code or releasing live handles.
 */
#include <sys/stat.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <sys/neutrino.h>
#include <sys/procfs.h>
#include <sys/states.h>
#include <devctl.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdint.h>
#include <fcntl.h>
#include <unistd.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <errno.h>
#include "inflight_protocol.h"
#include "gap_probe.h"
#define CLIENTS 32
#define EXITERS 40
struct result {
    _Atomic int done;
    int returned, error;
    uint64_t deadline, finished;
};
static struct shared {
    _Atomic int ready, go, held, interrupt;
    _Atomic uint64_t signalled;
    struct result result[CLIENTS];
    struct result closing, live_close;
    _Atomic int exit_ready, close_now, live_fd_closed;
    struct qf_gap_probe probe;
} * shared;
static int file, notices[2], releases[2];
static pid_t server, client, closing_client, prober, closer, exiters[EXITERS];
static char root[256], source[512], other_source[512], view[768], other_view[768];
static int open_waiters, close_pressure, close_exit, healthy_file = -1;
#define CHECK(x)                                                                                   \
    do {                                                                                           \
        if (!(x)) {                                                                                \
            fprintf(stderr, "FAIL saturation line %d: %s errno=%d\n", __LINE__, #x, errno);        \
            exit(1);                                                                               \
        }                                                                                          \
    } while (0)
static uint64_t now(void)
{
    struct timespec t;
    CHECK(!clock_gettime(CLOCK_MONOTONIC, &t));
    return (uint64_t)t.tv_sec * 1000000000ULL + t.tv_nsec;
}
static void pause_short(void)
{
    struct timespec t = {0, 1000000};
    nanosleep(&t, NULL);
}
static void cleanup(void)
{
    if (server > 0) {
        kill(server, SIGKILL);
        waitpid(server, NULL, 0);
        server = 0;
    }
    if (client > 0) {
        kill(client, SIGKILL);
        waitpid(client, NULL, 0);
        client = 0;
    }
    if (closing_client > 0) {
        kill(closing_client, SIGKILL);
        waitpid(closing_client, NULL, 0);
        closing_client = 0;
    }
    if (prober > 0) {
        kill(prober, SIGKILL);
        waitpid(prober, NULL, 0);
        prober = 0;
    }
    if (closer > 0) {
        kill(closer, SIGKILL);
        waitpid(closer, NULL, 0);
        closer = 0;
    }
    for (int i = 0; i < EXITERS; i++)
        if (exiters[i] > 0) {
            kill(exiters[i], SIGKILL);
            waitpid(exiters[i], NULL, 0);
            exiters[i] = 0;
        }
    if (source[0])
        unlink(source);
    if (other_source[0])
        unlink(other_source);
    if (root[0])
        rmdir(root);
}
static void timeout_test(int n)
{
    (void)n;
    if (server > 0)
        kill(server, SIGKILL);
    if (client > 0)
        kill(client, SIGKILL);
    if (closing_client > 0)
        kill(closing_client, SIGKILL);
    if (prober > 0)
        kill(prober, SIGKILL);
    if (closer > 0)
        kill(closer, SIGKILL);
    for (int i = 0; i < EXITERS; i++)
        if (exiters[i] > 0)
            kill(exiters[i], SIGKILL);
    _exit(124);
}
static void signal_client(int n)
{
    (void)n;
}
static void *read_client(void *p)
{
    struct result *r = p;
    atomic_fetch_add(&shared->ready, 1);
    while (!atomic_load(&shared->go))
        pause_short();
    int opening = open_waiters && r != &shared->result[0];
    while (opening && !atomic_load(&shared->held))
        pause_short();
    uint64_t duration = 15000000000ULL;
    r->deadline = now() + duration;
    /* open() may send multiple path-resolution messages, so the open mode
     * uses a thread-directed signal after the final waits are observed. */
    if (!open_waiters && TimerTimeout(CLOCK_MONOTONIC, _NTO_TIMEOUT_SEND | _NTO_TIMEOUT_REPLY,
                                     NULL, &duration, NULL))
        _exit(8);
    char bytes[4096];
    errno = 0;
    r->returned = opening ? open(view, O_RDONLY) : pread(file, bytes, sizeof(bytes), 4096);
    r->error = errno;
    r->finished = now();
    if (opening && r->returned >= 0)
        close(r->returned);
    atomic_store(&r->done, 1);
    return NULL;
}
/* Query procfs directly: diagnostic children must not duplicate descriptors
 * belonging to the very filesystem whose callback admission is saturated. */
static unsigned blocked_count(pid_t pid, const char *state)
{
    int wanted = !strcmp(state, "REPLY") ? STATE_REPLY : STATE_MUTEX;
    CHECK(!strcmp(state, "REPLY") || !strcmp(state, "MUTEX"));
    char name[64];
    snprintf(name, sizeof(name), "/proc/%d/as", pid);
    int fd = open(name, O_RDONLY | O_CLOEXEC);
    CHECK(fd >= 0);
    unsigned count = 0;
    procfs_status status = {0};
    status.tid = 1;
    for (;;) {
        int e = devctl(fd, DCMD_PROC_TIDSTATUS, &status, sizeof(status), NULL);
        if (e == ESRCH)
            break;
        CHECK(!e);
        count += status.state == wanted;
        status.tid++;
    }
    CHECK(!close(fd));
    return count;
}
static void check_unrelated(int priority)
{
    int policy = sched_getscheduler(0);
    struct sched_param original;
    CHECK(policy != -1 && !sched_getparam(0, &original));
    if (priority) {
        struct sched_param elevated = {.sched_priority = priority};
        CHECK(!sched_setscheduler(0, SCHED_RR, &elevated));
    }
    uint64_t end = now() + 1000000000ULL;
    int fd = -1;
    do {
        uint64_t duration = 1000000000ULL;
        CHECK(!TimerTimeout(CLOCK_MONOTONIC, _NTO_TIMEOUT_SEND | _NTO_TIMEOUT_REPLY, NULL,
                            &duration, NULL));
        fd = open(other_view, O_RDONLY);
        if (fd >= 0 || errno != EAGAIN)
            break;
        pause_short();
    } while (now() < end);
    CHECK(fd >= 0);
    char byte;
    CHECK(pread(fd, &byte, 1, 0) == 1 && byte == 'O');
    CHECK(!close(fd) && now() < end);
    CHECK(!sched_setscheduler(0, policy, &original));
    printf("PASS cancelled-waiter regression: unrelated file works at priority %d before callback release\n",
           priority ? priority : original.sched_priority);
}
int main(int argc, char **argv)
{
    close_pressure = argc == 2 && !strcmp(argv[1], "--close-pressure");
    close_exit = argc == 2 && !strcmp(argv[1], "--close-exit");
    open_waiters = close_pressure || close_exit || (argc == 2 && !strcmp(argv[1], "--open"));
    CHECK(argc == 1 || open_waiters);
    setvbuf(stdout, NULL, _IOLBF, 0);
    atexit(cleanup);
    signal(SIGALRM, timeout_test);
    alarm(60);
    shared = mmap(NULL, sizeof(*shared), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANON, -1, 0);
    CHECK(shared != MAP_FAILED);
    memset(shared, 0, sizeof(*shared));
    strcpy(root, "/data/qfuse-load.XXXXXX");
    CHECK(mkdtemp(root));
    snprintf(source, sizeof(source), "%s/big", root);
    int f = open(source, O_CREAT | O_EXCL | O_WRONLY, 0600);
    CHECK(f >= 0);
    char bytes[8192];
    memset(bytes, 'Q', sizeof(bytes));
    CHECK(write(f, bytes, sizeof(bytes)) == sizeof(bytes));
    CHECK(!close(f));
    snprintf(other_source, sizeof(other_source), "%s/other", root);
    f = open(other_source, O_CREAT | O_EXCL | O_WRONLY, 0600);
    CHECK(f >= 0 && write(f, "O", 1) == 1 && !close(f));
    CHECK(!pipe(notices) && !pipe(releases));
    CHECK(fcntl(notices[0], F_SETFL, O_NONBLOCK) != -1);
    server = fork();
    CHECK(server >= 0);
    if (!server) {
        char a[32], b[32];
        snprintf(a, sizeof(a), "%d", notices[1]);
        snprintf(b, sizeof(b), "%d", releases[0]);
        setenv("QFUSE_INFLIGHT_NOTIFY_FD", a, 1);
        setenv("QFUSE_INFLIGHT_RELEASE_FD", b, 1);
        setenv("QFUSE_INFLIGHT_PATH", source, 1);
        if (close_pressure || close_exit)
            setenv("QFUSE_ENABLE_FLUSH", "1", 1);
        const char *binary = getenv("QFUSE_INFLIGHT_BINARY");
        execl(binary ? binary : "/data/qfuse/qfuse-inflight", "inflight", "-f", "-o", "ro",
              "/qfuse-load", NULL);
        _exit(127);
    }
    snprintf(view, sizeof(view), "/qfuse-load%s", source);
    snprintf(other_view, sizeof(other_view), "/qfuse-load%s", other_source);
    for (int i = 0; i < 200; i++) {
        struct stat st;
        if (!stat(view, &st))
            break;
        CHECK(i < 199);
        struct timespec t = {0, 100000000};
        nanosleep(&t, NULL);
    }
    file = open(view, O_RDONLY);
    CHECK(file >= 0);
    if (close_pressure) {
        healthy_file = open(other_view, O_RDONLY);
        CHECK(healthy_file >= 0);
    }
    if (close_exit) {
        /* Each child holds one healthy flush-capable descriptor, opened before
         * admission fills. Killing it makes the kernel close on its behalf. */
        for (int i = 0; i < EXITERS; i++) {
            exiters[i] = fork();
            CHECK(exiters[i] >= 0);
            if (!exiters[i]) {
                close(file);
                if (open(other_view, O_RDONLY) < 0)
                    _exit(12);
                atomic_fetch_add(&shared->exit_ready, 1);
                for (;;)
                    pause();
            }
        }
        closer = fork();
        CHECK(closer >= 0);
        if (!closer) {
            close(file);
            int fd = open(other_view, O_RDONLY);
            if (fd < 0)
                _exit(12);
            atomic_fetch_add(&shared->exit_ready, 1);
            while (!atomic_load(&shared->close_now))
                pause_short();
            shared->live_close.deadline = now();
            errno = 0;
            shared->live_close.returned = close(fd);
            shared->live_close.error = errno;
            shared->live_close.finished = now();
            atomic_store(&shared->live_fd_closed, fcntl(fd, F_GETFD) == -1 && errno == EBADF);
            atomic_store(&shared->live_close.done, 1);
            _exit(0);
        }
        uint64_t ready_end = now() + 10000000000ULL;
        while (atomic_load(&shared->exit_ready) != EXITERS + 1 && now() < ready_end)
            pause_short();
        CHECK(atomic_load(&shared->exit_ready) == EXITERS + 1);
    }
    prober = qf_gap_start(&shared->probe);
    CHECK(prober > 0);
    client = fork();
    CHECK(client >= 0);
    if (!client) {
        struct sigaction action = {0};
        action.sa_handler = signal_client;
        sigemptyset(&action.sa_mask);
        if (sigaction(SIGUSR1, &action, NULL))
            _exit(9);
        char check;
        if (pread(file, &check, 1, 0) != 1 || check != 'Q')
            _exit(6);
        pthread_t threads[CLIENTS];
        for (int i = 0; i < CLIENTS; i++)
            if (pthread_create(&threads[i], NULL, read_client, &shared->result[i]))
                _exit(7);
        if (open_waiters) {
            while (!atomic_load(&shared->interrupt))
                pause_short();
            atomic_store(&shared->signalled, now());
            for (int i = 0; i < CLIENTS; i++)
                if (pthread_kill(threads[i], SIGUSR1))
                    _exit(10);
        }
        for (int i = 0; i < CLIENTS; i++)
            pthread_join(threads[i], NULL);
        close(file);
        _exit(0);
    }
    uint64_t end = now() + 10000000000ULL;
    while (atomic_load(&shared->ready) != CLIENTS && now() < end)
        pause_short();
    CHECK(atomic_load(&shared->ready) == CLIENTS);
    atomic_store(&shared->go, 1);
    struct qf_inflight_event event;
    end = now() + 10000000000ULL;
    int entered = 0;
    while (now() < end) {
        if (read(notices[0], &event, sizeof(event)) == sizeof(event)) {
            entered = 1;
            break;
        }
        CHECK(errno == EAGAIN || errno == EINTR);
        pause_short();
    }
    CHECK(entered && event.caller == client && event.offset == 4096);
    atomic_store(&shared->held, 1);
    unsigned blocked = 0;
    end = now() + 10000000000ULL;
    while (now() < end && (blocked = blocked_count(client, "REPLY")) < CLIENTS)
        pause_short();
    CHECK(blocked == CLIENTS);
    puts("PASS saturation precondition: all 32 admitted read clients are kernel REPLY-blocked "
         "while one callback is held");
    qf_gap_measure(1);
    if (close_exit) {
        uint64_t killed = now();
        for (int i = 0; i < EXITERS; i++)
            CHECK(!kill(exiters[i], SIGKILL));
        /* While those closes are queued the mount must still answer. */
        struct timespec settle = {0, 200000000};
        nanosleep(&settle, NULL);
        uint64_t asked = now(), limit = 1000000000ULL;
        CHECK(!TimerTimeout(CLOCK_MONOTONIC, _NTO_TIMEOUT_SEND | _NTO_TIMEOUT_REPLY, NULL, &limit,
                            NULL));
        errno = 0;
        int answer = open(other_view, O_RDONLY), answer_error = errno;
        uint64_t answered = now();
        if (answer >= 0)
            close(answer);
        int responsive =
            answer == -1 && answer_error == EAGAIN && answered - asked < 1000000000ULL;
        printf("%s saturated mount answers a new open with EAGAIN while exit closes are queued\n",
               responsive ? "PASS" : "FAIL");
        if (!responsive)
            fprintf(stderr, "new open result=%d errno=%d after_ms=%llu\n", answer, answer_error,
                    (unsigned long long)((answered - asked) / 1000000));
        int reaped = 0;
        end = killed + 5000000000ULL;
        while (reaped < EXITERS && now() < end) {
            for (int i = 0; i < EXITERS; i++) {
                int status;
                if (exiters[i] > 0 && waitpid(exiters[i], &status, WNOHANG) == exiters[i]) {
                    exiters[i] = 0;
                    reaped++;
                }
            }
            pause_short();
        }
        uint64_t exited = now();
        printf("%s %d of %d killed clients holding healthy descriptors exited while admission "
               "stayed saturated\n",
               reaped == EXITERS ? "PASS" : "FAIL", reaped, EXITERS);
        printf("INFO killed clients were reaped %llu ms after SIGKILL\n",
               (unsigned long long)((exited - killed) / 1000000));
        atomic_store(&shared->close_now, 1);
        end = now() + 4000000000ULL;
        while (!atomic_load(&shared->live_close.done) && now() < end)
            pause_short();
        struct result *l = &shared->live_close;
        int bounded = atomic_load(&l->done) && l->returned == -1 && l->error == EAGAIN &&
                      atomic_load(&shared->live_fd_closed) &&
                      l->finished - l->deadline < 3000000000ULL;
        printf("%s healthy close under a persistent stall returns EAGAIN within the close bound, "
               "descriptor closed\n",
               bounded ? "PASS" : "FAIL");
        if (atomic_load(&l->done))
            printf("INFO live close returned %d errno=%d after %llu ms\n", l->returned, l->error,
                   (unsigned long long)((l->finished - l->deadline) / 1000000));
        CHECK(responsive && reaped == EXITERS && bounded);
        int status;
        CHECK(waitpid(closer, &status, 0) == closer && WIFEXITED(status) && !WEXITSTATUS(status));
        closer = 0;
    }
    if (close_pressure) {
        closing_client = fork();
        CHECK(closing_client >= 0);
        if (!closing_client) {
            errno = 0;
            shared->closing.returned = close(healthy_file);
            shared->closing.error = errno;
            atomic_store(&shared->closing.done, 1);
            _exit(shared->closing.returned ? 1 : 0);
        }
        end = now() + 5000000000ULL;
        while (!blocked_count(closing_client, "REPLY")) {
            CHECK(!atomic_load(&shared->closing.done) && now() < end);
            pause_short();
        }
        CHECK(!atomic_load(&shared->closing.done));
        puts("PASS close-pressure precondition: healthy close waits while all admission slots are occupied");
    }
    if (open_waiters)
        atomic_store(&shared->interrupt, 1);
    int completed = 0;
    end = now() + 17000000000ULL;
    while (now() < end) {
        completed = 0;
        for (int i = 0; i < CLIENTS; i++)
            completed += atomic_load(&shared->result[i].done) != 0;
        if (completed == CLIENTS)
            break;
        pause_short();
    }
    int valid = completed == CLIENTS;
    for (int i = 0; i < CLIENTS && valid; i++) {
        struct result *r = &shared->result[i];
        uint64_t deadline = open_waiters ? atomic_load(&shared->signalled) : r->deadline;
        valid = r->returned == -1 && r->error == (open_waiters ? EINTR : ETIMEDOUT) &&
                r->finished >= deadline && r->finished - deadline < 1000000000ULL;
    }
    qf_gap_measure(0);
    printf("%s all 32 %s waits return %s before callback release, within the functional deadline\n",
           valid ? "PASS" : "FAIL", open_waiters ? "read/open" : "read",
           open_waiters ? "EINTR" : "ETIMEDOUT");
    long long worst = 0;
    for (int i = 0; i < CLIENTS; i++) {
        struct result *r = &shared->result[i];
        uint64_t deadline = open_waiters ? atomic_load(&shared->signalled) : r->deadline;
        long long late = ((long long)r->finished - (long long)deadline) / 1000000;
        if (atomic_load(&r->done) && late > worst)
            worst = late;
        if (!valid && atomic_load(&r->done))
            fprintf(stderr, "client %d result=%d errno=%d late_ms=%lld\n", i, r->returned,
                    r->error, late);
        else if (!valid)
            fprintf(stderr, "client %d still waiting\n", i);
    }
    printf("INFO worst client lateness after its deadline: %lld ms\n", worst);
    qf_gap_report(stdout);
    CHECK(valid);
    if (close_pressure) {
        end = now() + 3000000000ULL;
        while (!atomic_load(&shared->closing.done)) {
            CHECK(now() < end);
            pause_short();
        }
        CHECK(shared->closing.returned == 0);
        int status;
        CHECK(waitpid(closing_client, &status, 0) == closing_client && WIFEXITED(status) && !WEXITSTATUS(status));
        closing_client = 0;
        CHECK(!close(healthy_file));
        healthy_file = -1;
        puts("PASS close pressure: flush-capable healthy close succeeds after admission becomes available");
    }
    /* The hold is deliberately still active. Reply delivery alone did not
     * reclaim the old implementation's mutex waiters or admission slots. */
    check_unrelated(0);
    check_unrelated(50);
    end = now() + 3000000000ULL;
    do {
        blocked = blocked_count(server, "MUTEX");
        if (!blocked)
            break;
        pause_short();
    } while (now() < end);
    CHECK(!blocked);
    CHECK(read(notices[0], &event, sizeof(event)) == -1 && errno == EAGAIN);
    puts("PASS cancelled workers leave mutex waits without entering another held callback");
    CHECK(write(releases[1], "x", 1) == 1);
    int status;
    CHECK(waitpid(client, &status, 0) == client && WIFEXITED(status) && !WEXITSTATUS(status));
    client = 0;
    close(file);
    cleanup();
    alarm(0);
    return 0;
}
