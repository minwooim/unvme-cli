// SPDX-License-Identifier: LGPL-2.1-or-later OR MIT

#include <sys/uio.h>
#include <vfn/nvme.h>
#include <vfn/support/atomic.h>

#include "libunvmed.h"
#include "libunvmed-private.h"
#include "libunvmed-logs.h"

#define UNVME_VCQ_MAX		4096
#define UNVME_VCQ_QID_BITS	12	/* log2(UNVME_VCQ_MAX) */
#define UNVME_VCQ_QID_MASK	(UNVME_VCQ_MAX - 1)

/*
 * VCQ ID pool with lock-free free stack (Treiber stack), modeled after
 * nvme_rq_acquire_atomic() / nvme_rq_release_atomic() in libvfn.
 *
 * A fixed-size array of ID slots (__vcq_slots[]) is pre-linked into a free
 * stack at initialization.  Allocation pops from the stack, free pushes back
 * — both lock-free via atomic CAS.
 *
 * A separate mapping array (__vcq_map[]) maps qid -> vcq pointer, since vcq
 * instances live in caller-owned memory (embedded in usq, thread-local, etc.).
 *
 * Slot 0 is reserved so that cmd->vcq == 0 means "no application vcq".
 * Valid IDs range from 1 to (UNVME_VCQ_MAX - 1).
 *
 * A qid slot gets reused as soon as its vcq is freed.  A @cmd whose owning vcq
 * died stays pointing at that now-recycled qid, so a bare qid isn't enough to
 * tell "my original vcq" apart from "some unrelated vcq that happened to reuse
 * this slot".  @vcq->qid (and every value handed out through it, including
 * cmd->vcq) is therefore a packed (generation << UNVME_VCQ_QID_BITS | qid)
 * handle: __vcq_gen[qid] bumps on every unvmed_vcq_init() of that slot, and
 * unvmed_vcq_get() rejects a handle whose generation doesn't match the slot's
 * current occupant.
 */
struct unvme_vcq_slot {
	uint32_t qid;
	struct unvme_vcq_slot *next;
};

static struct unvme_vcq_slot __vcq_slots[UNVME_VCQ_MAX];
static struct unvme_vcq_slot *__vcq_free_top;
static struct unvme_vcq *__vcq_map[UNVME_VCQ_MAX];
static uint32_t __vcq_gen[UNVME_VCQ_MAX];
static __thread int __vcq_qid = -1;

/*
 * Caller threads are expected to unvmed_vcq_free() their vcq themselves on a
 * clean shutdown path.  But that path can be skipped entirely if the owning
 * thread dies some other way, leaving the vcq registered and looking perfectly
 * "alive" forever -- which would make every dead-vcq check in this file a
 * permanent false negative.
 *
 * A pthread TLS destructor is the backstop: it fires whenever the thread that
 * called unvmed_vcq_init() exits, by any means short of being killed outright,
 * regardless of whether the caller's own cleanup callback ever ran.
 */
static pthread_key_t __vcq_destructor_key;

static void unvmed_vcq_destructor(void *arg)
{
	struct unvme_vcq *vcq = arg;

	/* Already unvmed_vcq_free()'d via the normal shutdown path. */
	if (vcq->qid)
		unvmed_vcq_free(vcq);
}

static void unvmed_vcq_destructor_key_init(void)
{
	pthread_key_create(&__vcq_destructor_key, unvmed_vcq_destructor);
}

static pthread_once_t __vcq_destructor_once = PTHREAD_ONCE_INIT;

void unvmed_vcq_pool_init(void)
{
	/* Link slots [1 .. UNVME_VCQ_MAX-1] into the free stack; skip 0 */
	for (int i = 1; i < UNVME_VCQ_MAX; i++) {
		__vcq_slots[i].qid = i;
		__vcq_slots[i].next = (i + 1 < UNVME_VCQ_MAX) ?
						&__vcq_slots[i + 1] : NULL;
	}
	__vcq_free_top = &__vcq_slots[1];
}

static uint32_t unvmed_vcq_acquire(void)
{
	struct unvme_vcq_slot *slot;

	slot = atomic_load_acquire(&__vcq_free_top);

	while (slot && !atomic_cmpxchg(&__vcq_free_top, slot, slot->next))
		;

	if (!slot) {
		errno = ENOSPC;
		return 0;
	}

	return slot->qid;
}

static void unvmed_vcq_release(uint32_t qid)
{
	struct unvme_vcq_slot *slot = &__vcq_slots[qid];

	slot->next = atomic_load_acquire(&__vcq_free_top);

	while (!atomic_cmpxchg(&__vcq_free_top, slot->next, slot))
		;
}

struct unvme_vcq *unvmed_vcq_get(uint32_t qid)
{
	/*
	 * The given @qid from caller is actually an handle contains @__qid and
	 * @gen.
	 */
	uint32_t handle = qid;
	uint32_t __qid = handle & UNVME_VCQ_QID_MASK;
	struct unvme_vcq *vcq;

	if (__qid == 0 || __qid >= UNVME_VCQ_MAX)
		return NULL;

	vcq = atomic_load_acquire(&__vcq_map[__qid]);

	/*
	 * @__qid may have been freed and handed out again to an unrelated vcq
	 * since @handle was captured; a generation mismatch means @handle's
	 * original vcq is gone even though the slot is occupied again.
	 */
	if (!vcq || vcq->qid != handle)
		return NULL;

	return vcq;
}

int unvmed_vcq_init(struct unvme_vcq *vcq, uint32_t qsize, uint32_t *qid)
{
	uint32_t __qid;
	uint32_t handle;

	__qid = unvmed_vcq_acquire();
	if (!__qid)
		return -1;

	handle = (++__vcq_gen[__qid] << UNVME_VCQ_QID_BITS) | __qid;

	vcq->qid = handle;
	vcq->head = 0;
	vcq->tail = 0;
	vcq->qsize = qsize;
	pthread_spin_init(&vcq->tail_lock, 0);
	vcq->vcqe = malloc(sizeof(struct unvme_vcqe) * qsize);

	if (!vcq->vcqe) {
		unvmed_vcq_release(__qid);
		errno = ENOMEM;
		return -1;
	}

	atomic_store_release(&__vcq_map[__qid], vcq);
	*qid = handle;
	__vcq_qid = handle;

	/*
	 * Register teardown destructor for the current thread for this vcq to
	 * successfully free up the instance in teardown.
	 */
	pthread_once(&__vcq_destructor_once, unvmed_vcq_destructor_key_init);
	pthread_setspecific(__vcq_destructor_key, vcq);

	unvmed_log_info("vcq initialized (qid=%u, gen=%u, qsize=%u, qaddr=%p)",
			__qid, __vcq_gen[__qid], vcq->qsize, vcq->vcqe);
	return 0;
}

void unvmed_vcq_free(struct unvme_vcq *vcq)
{
	uint32_t qid = vcq->qid & UNVME_VCQ_QID_MASK;

	atomic_store_release(&__vcq_map[qid], NULL);
	unvmed_vcq_release(qid);

	unvmed_log_info("vcq freed (qid=%u, gen=%u, qsize=%u, qaddr=%p)",
			qid, __vcq_gen[qid], vcq->qsize, vcq->vcqe);

	free(vcq->vcqe);
	memset(vcq, 0, sizeof(struct unvme_vcq));
}

static int __unvmed_vcq_push(struct unvme *u, struct unvme_vcq *q,
			     struct nvme_cqe *cqe,
			     uint32_t injected)
{
	uint16_t tail;

	pthread_spin_lock(&q->tail_lock);

	tail = atomic_load_acquire(&q->tail);
	if ((tail + 1) % q->qsize == atomic_load_acquire(&q->head)) {
		pthread_spin_unlock(&q->tail_lock);
		return -EAGAIN;
	}

	q->vcqe[tail] = (struct unvme_vcqe){ .cqe = *cqe, .bdf = u->u_bdf, .injected = injected };
	atomic_store_release(&q->tail, (tail + 1) % q->qsize);
	unvmed_log_cmd_vcq_push(cqe);

	pthread_spin_unlock(&q->tail_lock);
	return 0;
}

int unvmed_vcq_push(struct unvme_cmd *cmd, struct nvme_cqe *cqe)
{
	struct unvme_vcq *vcq;
	int ret;

	if (!cmd) {
		unvmed_log_err("failed to get command (sqid=%d, cid=%d)",
				cqe->sqid, cqe->cid);
		return -ENOENT;
	}

	vcq = unvmed_cmd_get_vcq(cmd);
	if (!vcq) {
		/*
		 * @cmd's owning @vcq is gone (e.g. its thread exited without
		 * draining.  Nobody will ever pop this completion, so free
		 * @cmd here instead of leaving @usq->nr_cmds stays > 0
		 * forever.
		 */
		unvmed_log_err("failed to get @vcq for cmd (sqid=%d, cid=%d), "
				"freeing orphaned cmd instead", cqe->sqid, cqe->cid);
		unvmed_dec_nr_cmds(cmd->u, 1);
		unvmed_cmd_put(cmd);
		return -ENODEV;
	}

	do {
		ret = __unvmed_vcq_push(cmd->u, vcq, cqe, cmd->injected);
	} while (ret == -EAGAIN);

	return 0;
}

int unvmed_vcq_push_to_other(struct unvme *u, struct nvme_cqe *cqe)
{
	struct unvme_cmd *cmd = unvmed_get_cmd_from_cqe(u, cqe);
	enum unvme_cmd_state old = UNVME_CMD_S_SUBMITTED;

	if (!cmd) {
		unvmed_log_err("failed to get command (sqid=%d, cid=%d)",
				cqe->sqid, cqe->cid);
		return -ENOENT;
	}

	if (__vcq_qid != -1 && __vcq_qid == cmd->vcq) {
		unvmed_log_err("@cqe must not be this thread's one");
		return -EPERM;
	}

	/*
	 * When pushing a CQE to another thread's VCQ, the command state must
	 * be UNVME_CMD_S_SUBMITTED. This atomic transition ensures that the
	 * command has been submitted but not yet completed, preventing
	 * duplicate completion or race conditions between threads.
	 */
	if (!atomic_cmpxchg(&cmd->state, old, UNVME_CMD_S_TO_BE_COMPLETED)) {
		unvmed_log_err("MUST-NOT: failed to update @cmd->state\n");
		return -EBADE;
	}

	return unvmed_vcq_push(cmd, cqe);
}

int unvmed_vcq_pop(struct unvme_vcq *q, struct unvme_vcqe *vcqe)
{
	uint16_t head;

	if (!q)
		return -ENOENT;

	head = atomic_load_acquire(&q->head);

	if (head == atomic_load_acquire(&q->tail))
		return -ENOENT;

	*vcqe = q->vcqe[head];
	atomic_store_release(&q->head, (head + 1) % q->qsize);
	unvmed_log_cmd_vcq_pop(&vcqe->cqe);
	return 0;
}

static int __unvmed_vcq_run_n(struct unvme *u, struct unvme_vcq *vcq,
			      struct unvme_vcqe *vcqes, int nr_vcqes,
			      bool nowait)
{
	struct unvme_vcqe __vcqe;
	struct unvme_vcqe *vcqe = &__vcqe;
	int nr_cmds;
	int nr = 0;
	int ret;

	while (nr < nr_vcqes) {
		do {
			ret = unvmed_vcq_pop(vcq, &__vcqe);
		} while (ret == -ENOENT && !nowait);

		if (ret)
			break;

		if (vcqes)
			memcpy(&vcqes[nr], vcqe, sizeof(*vcqe));
		nr++;
	}

	do {
		nr_cmds = u->nr_cmds;
	} while (!atomic_cmpxchg(&u->nr_cmds, nr_cmds, nr_cmds - nr));

	return nr;
}

int unvmed_vcq_run_n(struct unvme *u, struct unvme_vcq *vcq,
		     struct unvme_vcqe *vcqes, int min, int max)
{
	int ret;
	int n;

	n = __unvmed_vcq_run_n(u, vcq, vcqes, min, false);
	if (n < 0)
		return 0;

	ret = n;

	if (ret >= max)
		return ret;

	n = __unvmed_vcq_run_n(u, vcq, vcqes ? vcqes + n : NULL, max - n, true);
	if (n < 0)
		return ret;

	return ret + n;
}
