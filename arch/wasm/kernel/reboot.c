/* SPDX-License-Identifier: GPL-2.0-only */

#include <linux/reboot.h>
#include <linux/irqflags.h>
#include <linux/printk.h>
#include <asm/wasm.h>

void machine_restart(char *cmd)
{
	local_irq_disable();
	do_kernel_restart(cmd);
	wasm_halt(2);
	for (;;)
		;
}

void machine_halt(void)
{
	local_irq_disable();
	wasm_halt(1);
	for (;;)
		;
}

void machine_power_off(void)
{
	local_irq_disable();
	do_kernel_power_off();
	wasm_halt(0);
	for (;;)
		;
}

static int wasm_power_off(struct sys_off_data *data)
{
	wasm_halt(0);
	return NOTIFY_DONE;
}

static int __init wasm_power_off_init(void)
{
	register_sys_off_handler(SYS_OFF_MODE_POWER_OFF, SYS_OFF_PRIO_DEFAULT,
				 wasm_power_off, NULL);
	return 0;
}
device_initcall(wasm_power_off_init);
