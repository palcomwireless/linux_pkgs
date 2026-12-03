/*
 * pwl_ipc.h - named message queues between the PWL daemons.
 *
 * The daemons exchange fixed-size msg_buffer_t records over five named
 * queues (PWL_MQ_PATH_*). They used POSIX message queues (mq_*), which a
 * strict snap can only be granted through snapd's posix-mq interface, and
 * that interface needs AppArmor mqueue mediation in the kernel - present in
 * Ubuntu kernels, absent from mainline ones. To keep the snap independent of
 * the kernel build, the same five queues are now System V message queues:
 * the msg* syscalls are in snapd's default seccomp template and AppArmor does
 * not mediate System V IPC on any kernel. The deb uses the same code.
 *
 * Semantics kept from the POSIX version: one receiver per queue, any number
 * of senders, message boundaries preserved, blocking receive, owner-only
 * mode (0600, report F8), a receiver drops a stale queue before creating its
 * own. Names stay the "/pwl_xxx" strings; they map to fixed System V keys.
 */
#ifndef __PWL_IPC_H__
#define __PWL_IPC_H__

#include <sys/types.h>
#include <stddef.h>

typedef int pwl_mq_t;                 /* System V queue id, -1 = invalid */
#define PWL_MQ_INVALID   ((pwl_mq_t) -1)
#define PWL_MQ_NONBLOCK  0x1          /* flag for open/send/receive */

/* Largest payload the queues carry. msg_buffer_t is ~580 bytes; the kernel
 * default msgmax is 8192. */
#define PWL_IPC_MAX_MSG  4096

/* Receiver side: drop any stale queue of that name, create a fresh one with
 * the given mode (0600). Returns the queue id or PWL_MQ_INVALID (errno set). */
pwl_mq_t pwl_mq_create(const char *name, mode_t mode);

/* Sender side: look up an existing queue. Returns PWL_MQ_INVALID with
 * errno == ENOENT when the receiver has not created it (yet). flags may be
 * PWL_MQ_NONBLOCK, kept only for call-site compatibility - blocking is
 * decided per send/receive. */
pwl_mq_t pwl_mq_open(const char *name, int flags);

/* 0 on success, -1 with errno (EAGAIN when PWL_MQ_NONBLOCK and the queue is
 * full; ETIMEDOUT when a blocking send found no room for
 * PWL_MQ_SEND_TIMEOUT_SEC; EIDRM/EINVAL when the receiver re-created the
 * queue - re-open). A blocking send never waits longer than the timeout:
 * the daemons reply from the same thread that drains their own queue, and
 * an unbounded msgsnd() there deadlocks them in a ring. */
#define PWL_MQ_SEND_TIMEOUT_SEC  5
#define PWL_MQ_SEND_POLL_MS      50
int pwl_mq_send(pwl_mq_t q, const void *buf, size_t len, int flags);

/* Bytes received, or -1 with errno (ENOMSG when PWL_MQ_NONBLOCK and the queue
 * is empty; EINTR on a signal; EIDRM when the queue was removed). */
ssize_t pwl_mq_receive(pwl_mq_t q, void *buf, size_t len, int flags);

/* Number of messages currently queued, -1 on error. */
long pwl_mq_count(pwl_mq_t q);

/* Give another group access to a queue you own (used by a root creator that
 * must be answered by the pwl user, cf. pwl_unlock). */
int pwl_mq_set_group(pwl_mq_t q, gid_t gid, mode_t mode);

/* System V ids need no close; kept so call sites read like before. */
int pwl_mq_close(pwl_mq_t q);

/* Remove the queue of that name. -1 with errno == ENOENT if absent. */
int pwl_mq_unlink(const char *name);

/* Remove the queue of that name when SIGTERM arrives, then exit(0).
 * systemd sends SIGTERM on stop / restart / snap remove; the default action
 * would leave the queue in the kernel until the next start or a reboot.
 * NAME must stay valid for the life of the process (a string literal). */
int pwl_mq_unlink_on_term(const char *name);

#endif
