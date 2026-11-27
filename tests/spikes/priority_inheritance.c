/* SPDX-License-Identifier: MIT
 * Not part of the test suite: the experiment behind the priority ceiling
 * design. Build with qcc and run on a QNX 8.0 target, with and without the
 * argument "fixed". Results: docs/proof/priority-ceiling.txt.
 */
#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/neutrino.h>
#include <time.h>
#include <unistd.h>
static int chid, coid;
static int my_prio(void)
{
    struct sched_param p; int pol;
    pthread_getschedparam(pthread_self(), &pol, &p);
    return p.sched_curpriority;
}
static uint64_t now(void){struct timespec t;clock_gettime(CLOCK_MONOTONIC,&t);return t.tv_sec*1000000000ULL+t.tv_nsec;}
static void *client(void *arg)
{
    int prio = (int)(intptr_t)arg;
    pthread_setschedprio(pthread_self(), prio);
    int msg = prio, reply = 0;
    uint64_t a = now();
    long r = MsgSend(coid, &msg, sizeof msg, &reply, sizeof reply);
    printf("  client prio %d: MsgSend=%ld errno=%d after %llu ms\n", prio, r, r ? errno : 0, (unsigned long long)((now()-a)/1000000));
    return NULL;
}
static void *server(void *unused)
{
    (void)unused;
    for (int n = 0; n < 2; n++) {
        int msg; struct _msg_info info;
        rcvid_t rcvid = MsgReceive(chid, &msg, sizeof msg, &info);
        printf("  server received from client prio %d (info.priority %d): running at %d\n", msg, info.priority, my_prio());
        int e = pthread_setschedprio(pthread_self(), 20);
        printf("  after pthread_setschedprio(20): rc=%d running at %d\n", e, my_prio());
        if (n == 0) {
            uint64_t end = now() + 600000000ULL; int seen = my_prio();
            while (now() < end) { int p = my_prio(); if (p != seen) { printf("  priority changed during work: %d -> %d\n", seen, p); seen = p; } }
            printf("  end of work: running at %d\n", my_prio());
        }
        MsgReply(rcvid, 0, &msg, sizeof msg);
    }
    return NULL;
}
int main(int argc, char **argv)
{
    unsigned flags = argc > 1 && !strcmp(argv[1], "fixed") ? _NTO_CHF_FIXED_PRIORITY : 0;
    printf("channel flags: %s\n", flags ? "_NTO_CHF_FIXED_PRIORITY" : "default (inheritance)");
    chid = ChannelCreate(flags);
    coid = ConnectAttach(0, 0, chid, _NTO_SIDE_CHANNEL, 0);
    pthread_t s, a, b;
    pthread_attr_t at; struct sched_param sp = {.sched_priority = 30};
    pthread_attr_init(&at); pthread_attr_setinheritsched(&at, PTHREAD_EXPLICIT_SCHED);
    pthread_attr_setschedpolicy(&at, SCHED_RR); pthread_attr_setschedparam(&at, &sp);
    pthread_create(&s, &at, server, NULL);
    usleep(100000);
    pthread_create(&a, NULL, client, (void *)(intptr_t)55);
    usleep(200000);
    pthread_create(&b, NULL, client, (void *)(intptr_t)60);
    pthread_join(a, NULL); pthread_join(b, NULL); pthread_join(s, NULL);
    return 0;
}
