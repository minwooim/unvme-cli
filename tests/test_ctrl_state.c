// SPDX-License-Identifier: LGPL-2.1-or-later OR MIT
/*
 * Covers the ____unvmed_ctrl_set_state() transition table (now a lookup
 * table keyed by target state instead of a nested switch) and the
 * unvmed_ctrl_enabled() helper built on top of it.
 *
 * unvmed_ctrl_enabled() must treat UNVME_VF_ENABLED the same as
 * UNVME_ENABLED: a VF that recovered from a PF reset reaches VF_ENABLED
 * (see unvmed_enable_vf()), and callers like `unvme enable`/`unvme disable`
 * rely on unvmed_ctrl_enabled() to tell live controllers from disabled ones.
 */
#include <assert.h>
#include <errno.h>
#include <pthread.h>
#include <string.h>
#include <sys/uio.h>

#include <vfn/nvme.h>
#include <vfn/vfio/pci.h>

#include "libunvmed.h"
#include "libunvmed-private.h"

static void init(struct unvme *u, enum unvme_state state)
{
	memset(u, 0, sizeof(*u));
	pthread_rwlock_init(&u->lock, NULL);
	u->state = state;
}

int main(void)
{
	struct unvme u;

	/* Normal lifecycle: DISABLED -> ENABLING -> ENABLED -> RESETTING -> DISABLED. */
	init(&u, UNVME_DISABLED);
	assert(!unvmed_ctrl_enabled(&u));
	assert(unvmed_ctrl_set_state(&u, UNVME_ENABLING));
	assert(unvmed_ctrl_set_state(&u, UNVME_ENABLED));
	assert(unvmed_ctrl_enabled(&u));

	/* ENABLED can only leave via RESETTING (or TEARDOWN/FATAL), not straight to DISABLED. */
	assert(!unvmed_ctrl_set_state(&u, UNVME_DISABLED));
	assert(errno == EINVAL);

	assert(unvmed_ctrl_set_state(&u, UNVME_RESETTING));
	assert(unvmed_ctrl_set_state(&u, UNVME_DISABLED));
	assert(!unvmed_ctrl_enabled(&u));

	/* ENABLED -> TEARDOWN is a valid direct transition. */
	init(&u, UNVME_ENABLED);
	assert(unvmed_ctrl_set_state(&u, UNVME_TEARDOWN));

	/* DISABLED -> VF_ENABLED is a valid source transition, same path
	 * unvmed_enable_vf() takes after VF_RECOVERED. */
	init(&u, UNVME_DISABLED);
	assert(unvmed_ctrl_set_state(&u, UNVME_VF_ENABLED));
	assert(unvmed_ctrl_enabled(&u));

	/* A VF that recovered once must be resettable/disable-able just like
	 * a plain ENABLED controller: VF_ENABLED -> RESETTING must not be
	 * rejected (this is what unvme_del()/unvmed_reset_ctrl() route
	 * through). */
	init(&u, UNVME_VF_ENABLED);
	assert(unvmed_ctrl_set_state(&u, UNVME_RESETTING));

	/* Likewise VF_ENABLED -> TEARDOWN must be a valid direct transition,
	 * so unvmed_free_ctrl() actually closes the ctrl instead of assuming
	 * some other in-flight path already did (there's a daemon-shutdown
	 * path where nothing else did). */
	init(&u, UNVME_VF_ENABLED);
	assert(unvmed_ctrl_set_state(&u, UNVME_TEARDOWN));

	return 0;
}
