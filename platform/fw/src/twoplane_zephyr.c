/* SPDX-License-Identifier: Apache-2.0 */
/* The two-plane backend's port under Zephyr (twoplane_zephyr.h). */

#include "twoplane_zephyr.h"
#include "compositor.h"
#include <errno.h>

static unsigned int port_irq_lock(void)
{
	return irq_lock();
}

static void port_irq_unlock(unsigned int key)
{
	irq_unlock(key);
}

static void port_wake(void *sem)
{
	k_sem_give(sem);
}

/* The compositor's table: its entries begin with the backend's record. */
static const struct ce_twoplane_record *port_lookup(void *arg, uint32_t id)
{
	const struct fw_comp_buffer *b = fw_comp_get(id);

	ARG_UNUSED(arg);
	return b != NULL ? &b->record : NULL;
}

static bool port_device_ready(const void *dev)
{
	return device_is_ready(dev);
}

static struct ce_twoplane_port port = {
	.irq_lock = port_irq_lock,
	.irq_unlock = port_irq_unlock,
	.wake = port_wake,
	.lookup = port_lookup,
	.device_ready = port_device_ready,
};

int fw_twoplane_init(struct ce_twoplane *b, const struct ce_twoplane_hw *hw,
		     const struct device *dev, struct k_sem *wake)
{
	BUILD_ASSERT(CE_TWOPLANE_ENODEV == ENODEV);
	port.wake_arg = wake;
	return ce_twoplane_init(b, hw, &port, dev);
}
