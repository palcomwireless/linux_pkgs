/*
 * pwl_ipc.c - System V message queue backend for the PWL daemons' IPC.
 * See pwl_ipc.h for why System V and not POSIX mqueues.
 */
#include "pwl_ipc.h"

#include <errno.h>
#include <signal.h>
#include <string.h>
#include <sys/ipc.h>
#include <sys/msg.h>
#include <unistd.h>

/* 'P' 'W' 'L' 0x00 + queue index. Fixed, so a sender and a receiver built
 * from the same header always meet, and `ipcs -q` shows recognisable keys. */
#define PWL_IPC_KEY_BASE 0x50574C00

static const struct {
    const char *name;
    int         index;
} queue_keys[] = {
    { "/pwl_core",     1 },
    { "/pwl_madpt",    2 },
    { "/pwl_pref",     3 },
    { "/pwl_fwupdate", 4 },
    { "/pwl_unlock",   5 },
};

struct pwl_ipc_msg {
    long          mtype;                 /* always 1: a single FIFO stream */
    unsigned char mtext[PWL_IPC_MAX_MSG];
};

static key_t key_for(const char *name)
{
    size_t i;

    if (name == NULL)
        return (key_t) -1;
    for (i = 0; i < sizeof(queue_keys) / sizeof(queue_keys[0]); i++) {
        if (strcmp(name, queue_keys[i].name) == 0)
            return (key_t) (PWL_IPC_KEY_BASE + queue_keys[i].index);
    }
    /* Unknown name: derive a key from it so callers still get a queue,
     * staying inside the PWL range (low byte only). */
    {
        unsigned int h = 5381;
        const unsigned char *p = (const unsigned char *) name;
        while (*p)
            h = h * 33 + *p++;
        return (key_t) (PWL_IPC_KEY_BASE + 0x80 + (h & 0x7f));
    }
}

pwl_mq_t pwl_mq_create(const char *name, mode_t mode)
{
    key_t key = key_for(name);
    int   id;

    if (key == (key_t) -1) {
        errno = EINVAL;
        return PWL_MQ_INVALID;
    }

    /* A stale queue keeps its old mode and any unread messages; drop it so
     * the new one is ours, empty, and 0600 (report F8). */
    id = msgget(key, 0);
    if (id != -1)
        msgctl(id, IPC_RMID, NULL);

    return msgget(key, IPC_CREAT | IPC_EXCL | (int) (mode & 0777));
}

pwl_mq_t pwl_mq_open(const char *name, int flags)
{
    key_t key = key_for(name);

    (void) flags;
    if (key == (key_t) -1) {
        errno = EINVAL;
        return PWL_MQ_INVALID;
    }
    return msgget(key, 0);
}

int pwl_mq_send(pwl_mq_t q, const void *buf, size_t len, int flags)
{
    struct pwl_ipc_msg m;

    if (buf == NULL || len == 0 || len > PWL_IPC_MAX_MSG) {
        errno = EMSGSIZE;
        return -1;
    }
    m.mtype = 1;
    memcpy(m.mtext, buf, len);
    if (flags & PWL_MQ_NONBLOCK)
        return msgsnd(q, &m, len, IPC_NOWAIT);

    /* A "blocking" send waits at most PWL_MQ_SEND_TIMEOUT_SEC for room in
     * the queue, then fails with ETIMEDOUT. Every daemon here both receives
     * on its own queue and sends replies into the others', and a reply
     * thread that blocks in msgsnd() stops draining its own queue -- so one
     * full queue can stall madpt, then pref, then fwupdate in a ring, and
     * nothing recovers (ZM16, 2026-09-18: madpt's last line was "Sending
     * reply msg to /pwl_pref", then silence for 13 minutes). A dropped
     * message costs the requester one timeout; a hung daemon costs the
     * whole modem. */
    for (int waited_ms = 0; ; waited_ms += PWL_MQ_SEND_POLL_MS) {
        if (msgsnd(q, &m, len, IPC_NOWAIT) == 0)
            return 0;
        if (errno != EAGAIN)
            return -1;
        if (waited_ms >= PWL_MQ_SEND_TIMEOUT_SEC * 1000) {
            errno = ETIMEDOUT;
            return -1;
        }
        usleep(PWL_MQ_SEND_POLL_MS * 1000);
    }
}

ssize_t pwl_mq_receive(pwl_mq_t q, void *buf, size_t len, int flags)
{
    struct pwl_ipc_msg m;
    ssize_t            n;

    if (buf == NULL || len == 0) {
        errno = EINVAL;
        return -1;
    }
    if (len > PWL_IPC_MAX_MSG)
        len = PWL_IPC_MAX_MSG;

    /* No MSG_NOERROR: a message larger than the caller's buffer is a
     * protocol mismatch and must surface as E2BIG, not as silent truncation. */
    n = msgrcv(q, &m, len, 0, (flags & PWL_MQ_NONBLOCK) ? IPC_NOWAIT : 0);
    if (n > 0)
        memcpy(buf, m.mtext, (size_t) n);
    return n;
}

long pwl_mq_count(pwl_mq_t q)
{
    struct msqid_ds ds;

    if (msgctl(q, IPC_STAT, &ds) == -1)
        return -1;
    return (long) ds.msg_qnum;
}

int pwl_mq_set_group(pwl_mq_t q, gid_t gid, mode_t mode)
{
    struct msqid_ds ds;

    if (msgctl(q, IPC_STAT, &ds) == -1)
        return -1;
    ds.msg_perm.gid  = gid;
    ds.msg_perm.mode = (unsigned short) (mode & 0777);
    return msgctl(q, IPC_SET, &ds);
}

int pwl_mq_close(pwl_mq_t q)
{
    (void) q;
    return 0;
}

int pwl_mq_unlink(const char *name)
{
    key_t key = key_for(name);
    int   id;

    if (key == (key_t) -1) {
        errno = EINVAL;
        return -1;
    }
    id = msgget(key, 0);
    if (id == -1)
        return -1;                       /* errno == ENOENT: nothing to do */
    return msgctl(id, IPC_RMID, NULL);
}

static const char *term_queue;   /* dropped by on_term() */

/* Signal handler: only syscalls (msgget, msgctl, _exit) and strcmp, so it
 * is safe to run here. No logging. */
static void on_term(int sig)
{
    (void) sig;
    if (term_queue != NULL)
        pwl_mq_unlink(term_queue);
    _exit(0);
}

int pwl_mq_unlink_on_term(const char *name)
{
    struct sigaction sa;

    term_queue = name;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_term;
    sigemptyset(&sa.sa_mask);
    return sigaction(SIGTERM, &sa, NULL);
}
