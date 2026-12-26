// SPDX-License-Identifier: GPL-2.0
/*
 * ares bring-up diagnostics: there is no serial port, so mirror printk from
 * early boot into the console-ramoops zone of the 4.14 kernel that is installed
 * on the phone. After a crash that kernel shows it in /sys/fs/pstore.
 *
 * Does nothing unless "ares_ramlog=<phys>,<size>" is on the command line. Use it
 * together with "initcall_blacklist=ramoops_init": the 6.12 ramoops layout
 * would otherwise overwrite this zone.
 */
#include <linux/console.h>
#include <linux/init.h>
#include <linux/io.h>
#include <linux/memblock.h>
#include <linux/minmax.h>
#include <asm/cacheflush.h>
#include <asm/early_ioremap.h>

#define RAMLOG_SIG	0x43474244	/* "DBGC", struct persistent_ram_buffer */
#define RAMLOG_HDR	12

static void __iomem *ramlog_base;
static phys_addr_t ramlog_phys;
static size_t ramlog_size, ramlog_pos, ramlog_len;
static bool ramlog_cached;

static void ramlog_write(struct console *con, const char *s, unsigned int n)
{
	size_t cap = ramlog_size - RAMLOG_HDR;

	while (n) {
		size_t c = min_t(size_t, n, cap - ramlog_pos);

		memcpy_toio(ramlog_base + RAMLOG_HDR + ramlog_pos, s, c);
		ramlog_pos = (ramlog_pos + c) % cap;
		ramlog_len = min(ramlog_len + c, cap);
		s += c;
		n -= c;
	}
	writel_relaxed(ramlog_pos, ramlog_base + 4);
	writel_relaxed(ramlog_len, ramlog_base + 8);
	if (ramlog_cached)
		dcache_clean_inval_poc((unsigned long)ramlog_base,
				       (unsigned long)ramlog_base + ramlog_size);
	wmb();
}

static struct console ramlog_console = {
	.name	= "ramlog",
	.write	= ramlog_write,
	.flags	= CON_PRINTBUFFER | CON_ENABLED | CON_ANYTIME,
	.index	= -1,
};

static int __init ramlog_setup(char *arg)
{
	char *end;

	if (!arg)
		return -EINVAL;
	ramlog_phys = memparse(arg, &end);
	if (*end != ',')
		return -EINVAL;
	ramlog_size = memparse(end + 1, NULL);
	ramlog_base = early_ioremap(ramlog_phys, ramlog_size);
	if (!ramlog_base)
		return -ENOMEM;
	writel_relaxed(0, ramlog_base + 4);
	writel_relaxed(0, ramlog_base + 8);
	writel_relaxed(RAMLOG_SIG, ramlog_base);
	register_console(&ramlog_console);
	return 0;
}
early_param("ares_ramlog", ramlog_setup);

/* the early mapping must be gone before the end of boot */
static int __init ramlog_remap(void)
{
	void __iomem *va;
	bool cached = false;

	if (!ramlog_base)
		return 0;
	if (pfn_is_map_memory(__phys_to_pfn(ramlog_phys))) {
		va = (void __iomem *)memremap(ramlog_phys, ramlog_size, MEMREMAP_WB);
		cached = true;
	} else {
		va = ioremap_wc(ramlog_phys, ramlog_size);
	}

	console_lock();
	early_iounmap(ramlog_base, ramlog_size);
	ramlog_base = va;
	ramlog_cached = cached;
	if (!va)
		ramlog_console.flags &= ~CON_ENABLED;
	console_unlock();
	return 0;
}
core_initcall(ramlog_remap);
