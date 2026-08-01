// SPDX-License-Identifier: LGPL-2.1-or-later OR MIT
/*
 * unvmed_ctrl_enabled() must treat UNVME_VF_ENABLED the same as
 * UNVME_ENABLED: a VF that recovered from a PF reset reaches VF_ENABLED
 * (see unvmed_enable_vf()), and callers like `unvme enable`/`unvme disable`
 * rely on unvmed_ctrl_enabled() to tell live controllers from disabled ones.
 */
#include <assert.h>
#include <pthread.h>
#include <string.h>
#include <sys/uio.h>

#include <vfn/nvme.h>
#include <vfn/vfio/pci.h>

#include "libunvmed.h"
#include "libunvmed-private.h"

int main(void)
{
	struct unvme u;

	memset(&u, 0, sizeof(u));
	pthread_rwlock_init(&u.lock, NULL);
	u.state = UNVME_DISABLED;

	assert(!unvmed_ctrl_enabled(&u));

	/* DISABLED -> VF_ENABLED is a valid source transition, same path
	 * unvmed_enable_vf() takes after VF_RECOVERED. */
	assert(unvmed_ctrl_set_state(&u, UNVME_VF_ENABLED));
	assert(unvmed_ctrl_enabled(&u));

	return 0;
}
