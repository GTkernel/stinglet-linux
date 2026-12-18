// SPDX-License-Identifier: GPL-2.0
#define _GNU_SOURCE
#include <fcntl.h>
#include <linux/limits.h>
#include <linux/mempolicy.h>
#include <linux/userfaultfd.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>

#include "kselftest.h"
#include "cgroup_util.h"

#define PG ((unsigned long)sysconf(_SC_PAGESIZE))
#define BASE (64UL << 20)
#define NTHREADS 64
#define NUMA_BALANCING "/proc/sys/kernel/numa_balancing"

static char *src, *dst;
static int uffd;
static atomic_int go[NTHREADS], done[NTHREADS];

static int set_limit(const char *cg, int node, unsigned long bytes)
{
	char buf[64];

	snprintf(buf, sizeof(buf), "%d %lu", node, bytes);
	return cg_write(cg, "memory.max_per_node", buf);
}

static char *map_pages(size_t len)
{
	char *p = mmap(NULL, len, PROT_READ | PROT_WRITE,
		       MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);

	if (p == MAP_FAILED || madvise(p, len, MADV_NOHUGEPAGE))
		ksft_exit_fail_perror("mmap");
	return p;
}

static int node_of(void *p)
{
	int node = -1;

	if (syscall(SYS_move_pages, 0, 1UL, &p, NULL, &node, 0))
		ksft_exit_fail_perror("move_pages");
	return node;
}

static void *worker(void *arg)
{
	long i = (long)arg;
	struct uffdio_copy c;

	while (!atomic_load(&go[i]))
		usleep(100);
	c = (struct uffdio_copy){ .dst = (uintptr_t)(dst + i * PG),
				  .src = (uintptr_t)(src + i * PG), .len = PG };
	if (ioctl(uffd, UFFDIO_COPY, &c))
		ksft_exit_fail_perror("UFFDIO_COPY");
	atomic_store(&done[i], 1);
	/* never exit: that would free stack pages and open more headroom */
	for (;;)
		pause();
}

static void watch(char *p)
{
	struct uffdio_register reg = { .mode = UFFDIO_REGISTER_MODE_MISSING,
				       .range = { (uintptr_t)p, NTHREADS * PG } };

	if (ioctl(uffd, UFFDIO_REGISTER, &reg))
		ksft_exit_fail_perror("UFFDIO_REGISTER");
}

/* Wait until a worker is stuck reading its source page. */
static uint64_t wait_parked(void)
{
	struct uffd_msg msg;

	if (read(uffd, &msg, sizeof(msg)) != sizeof(msg) ||
	    msg.event != UFFD_EVENT_PAGEFAULT)
		ksft_exit_fail_perror("read uffd");
	return msg.arg.pagefault.address & ~(PG - 1);
}

/* Let it continue. The zero page allocates and charges nothing. */
static void release(uint64_t addr)
{
	struct uffdio_zeropage z = { .range = { addr, PG } };

	if (ioctl(uffd, UFFDIO_ZEROPAGE, &z))
		ksft_exit_fail_perror("UFFDIO_ZEROPAGE");
}

/*
 * This test fills node 0 to its limit, raises the limit by one page, and has
 * NTHREADS threads each allocate one page. At most one may land on node 0.
 *
 * To line the threads up, each page is filled with UFFDIO_COPY from a source
 * page that is itself registered with userfaultfd. The kernel allocates the
 * destination page (per-node check), blocks while copying from the source, and
 * only charges it (per-node count) once the source fault is resolved.
 */
static int allocate_one_slot(const char *cg, void *arg)
{
	int serial = (long)arg;
	struct uffdio_api api = { .api = UFFD_API };
	uint64_t parked[NTHREADS];
	pthread_attr_t attr;
	pthread_t th;
	int i, on_node0 = 0;
	size_t off;
	char *fill;

	/* small stacks: mlockall() below charges all of them to node 0 */
	pthread_attr_init(&attr);
	pthread_attr_setstacksize(&attr, 128 * 1024);
	for (i = 0; i < NTHREADS; i++)
		if (pthread_create(&th, &attr, worker, (void *)(long)i))
			return KSFT_FAIL;
	usleep(100000);
	/* fault everything in, and break COW, before limiting memory */
	if (mlockall(MCL_CURRENT))
		return KSFT_FAIL;

	src = map_pages(NTHREADS * PG);
	dst = map_pages(NTHREADS * PG);
	uffd = syscall(SYS_userfaultfd, O_CLOEXEC);
	if (uffd < 0 || ioctl(uffd, UFFDIO_API, &api))
		return KSFT_SKIP;
	watch(src);
	watch(dst);

	/* fill node 0 to its limit: stop at the first page that spills over */
	if (set_limit(cg, 0, BASE))
		return KSFT_FAIL;
	fill = map_pages(2 * BASE);
	for (off = 0; off < 2 * BASE; off += PG) {
		fill[off] = 1;
		if (node_of(fill + off) != 0)
			break;
	}
	if (off == 0 || off == 2 * BASE) {
		ksft_print_msg("could not fill node 0 to its limit (%zu)\n", off);
		return KSFT_FAIL;
	}

	/* room for exactly one more page */
	if (set_limit(cg, 0, BASE + PG))
		return KSFT_FAIL;

	if (serial) {
		for (i = 0; i < NTHREADS; i++) {
			atomic_store(&go[i], 1);
			release(wait_parked());
			while (!atomic_load(&done[i]))
				usleep(100);
		}
	} else {
		for (i = 0; i < NTHREADS; i++)
			atomic_store(&go[i], 1);
		/* every thread now has passed the check and not been counted */
		for (i = 0; i < NTHREADS; i++)
			parked[i] = wait_parked();
		for (i = 0; i < NTHREADS; i++)
			release(parked[i]);
		for (i = 0; i < NTHREADS; i++)
			while (!atomic_load(&done[i]))
				usleep(100);
	}

	for (i = 0; i < NTHREADS; i++)
		on_node0 += node_of(dst + i * PG) == 0;
	ksft_print_msg("room for 1 page on node 0, %d of %d threads got one\n",
		       on_node0, NTHREADS);
	return on_node0 == 1 ? KSFT_PASS : KSFT_FAIL;
}

static void set_policy(int mode, int node)
{
	unsigned long mask = 1UL << node;

	if (syscall(SYS_set_mempolicy, mode, mode == MPOL_DEFAULT ? NULL : &mask,
		    8 * sizeof(mask)))
		ksft_exit_fail_perror("set_mempolicy");
}

/* Bytes that fit on @node before a page lands elsewhere. */
static size_t room_on(int node)
{
	size_t len = 2 * BASE, off;
	char *p;

	set_policy(MPOL_PREFERRED, node);
	p = map_pages(len);
	for (off = 0; off < len; off += PG) {
		p[off] = 1;
		if (node_of(p + off) != node)
			break;
	}
	munmap(p, len);
	set_policy(MPOL_DEFAULT, node);
	return off;
}

/*
 * This test moves 32 MiB from node 0 to node 1, with a 64 MiB limit on each.
 * The count must follow the pages, leaving room for 32 MiB more on node 1 and
 * 64 MiB on node 0.
 */
static int migrate_to_node1(const char *cg, void *arg)
{
	size_t len = BASE / 2, off, room0, room1;
	char *p;

	if (set_limit(cg, 0, BASE) || set_limit(cg, 1, BASE))
		return KSFT_FAIL;

	set_policy(MPOL_BIND, 0);
	p = map_pages(len);
	for (off = 0; off < len; off += PG)
		p[off] = 1;
	set_policy(MPOL_DEFAULT, 0);

	for (off = 0; off < len; off += PG) {
		void *page = p + off;
		int target = 1, status = -1;

		if (syscall(SYS_move_pages, 0, 1UL, &page, &target, &status,
			    MPOL_MF_MOVE) || status != 1)
			return KSFT_FAIL;
	}

	room1 = room_on(1);
	room0 = room_on(0);
	ksft_print_msg("after moving 32 MiB: room on node 1 %zu MiB, node 0 %zu MiB\n",
		       room1 >> 20, room0 >> 20);
	if (!values_close(room1, BASE - len, 10) || !values_close(room0, BASE, 10))
		return KSFT_FAIL;
	return KSFT_PASS;
}

/* True if all of node 1's memory is in ZONE_MOVABLE, as for hot-plugged CXL. */
static bool node1_movable_only(void)
{
	char line[256], zone[32] = "";
	bool movable = false;
	int node = -1;
	FILE *f = fopen("/proc/zoneinfo", "r");

	if (!f)
		return false;
	while (fgets(line, sizeof(line), f)) {
		unsigned long present;

		if (sscanf(line, "Node %d, zone %31s", &node, zone) == 2)
			continue;
		if (node != 1 || sscanf(line, " present %lu", &present) != 1 ||
		    !present)
			continue;
		if (strcmp(zone, "Movable")) {
			movable = false;
			break;
		}
		movable = true;
	}
	fclose(f);
	return movable;
}

/*
 * This test touches 700 MiB with memory.max at 768 MiB and node 1 limited to
 * 256 MiB. Node 0 has no limit of its own, so only the ZONE_MOVABLE watermark
 * (99% of memory.max minus node 1's limit, about 507 MiB) can send pages to
 * node 1.
 */
static int steer_to_movable_node(const char *cg, void *arg)
{
	size_t len = 700UL << 20, off, on_node1 = 0;
	char *p;

	if (cg_write(cg, "memory.max", "768M") || set_limit(cg, 0, 768UL << 20) ||
	    set_limit(cg, 1, 256UL << 20))
		return KSFT_FAIL;

	p = map_pages(len);
	for (off = 0; off < len; off += PG) {
		p[off] = 1;
		if (node_of(p + off) == 1)
			on_node1 += PG;
	}
	ksft_print_msg("touched 700 MiB: %zu MiB landed on node 1\n", on_node1 >> 20);
	return on_node1 >= (128UL << 20) ? KSFT_PASS : KSFT_FAIL;
}

static int run_in_new_cgroup(const char *root, const char *cpus,
			     int (*fn)(const char *cg, void *arg), void *arg)
{
	char *cg = cg_name(root, "memcg_node_limit_test");
	int ret = KSFT_FAIL;

	if (!cg || cg_create(cg))
		goto out;
	/* CPUs on node 0, so that allocations prefer node 0 */
	if (cg_write(cg, "cpuset.cpus", (char *)cpus) ||
	    cg_write(cg, "cpuset.mems", "0-1"))
		goto out;
	if (access(cg_control(cg, "memory.max_per_node"), F_OK)) {
		ret = KSFT_SKIP;
		goto out;
	}
	ret = cg_run(cg, fn, arg);
out:
	if (cg) {
		cg_destroy(cg);
		free(cg);
	}
	return ret;
}

static void report(int ret, const char *name)
{
	if (ret == KSFT_PASS)
		ksft_test_result_pass("%s\n", name);
	else if (ret == KSFT_SKIP)
		ksft_test_result_skip("%s\n", name);
	else
		ksft_test_result_fail("%s\n", name);
}

int main(void)
{
	char root[PATH_MAX], cpus[PATH_MAX] = {}, balancing[8] = {};
	ssize_t balancing_len;

	ksft_print_header();
	if (geteuid())
		ksft_exit_skip("needs root\n");
	if (access("/sys/devices/system/node/node1", F_OK))
		ksft_exit_skip("needs two NUMA nodes\n");
	if (cg_find_unified_root(root, sizeof(root), NULL))
		ksft_exit_skip("cgroup v2 isn't mounted\n");
	if (cg_write(root, "cgroup.subtree_control", "+cpuset +memory"))
		ksft_exit_skip("cannot enable the cpuset and memory controllers\n");
	if (read_text("/sys/devices/system/node/node0/cpulist", cpus,
		      sizeof(cpus)) <= 0)
		ksft_exit_skip("cannot read the CPUs of node 0\n");

	/* NUMA balancing would move pages behind the test's back */
	balancing_len = read_text(NUMA_BALANCING, balancing, sizeof(balancing));
	if (balancing_len > 0)
		write_text(NUMA_BALANCING, "0", 1);

	ksft_set_plan(4);
	report(run_in_new_cgroup(root, cpus, allocate_one_slot, (void *)1L),
	       "one thread at a time");
	report(run_in_new_cgroup(root, cpus, allocate_one_slot, (void *)0L),
	       "concurrent");
	report(run_in_new_cgroup(root, cpus, migrate_to_node1, NULL),
	       "migration moves the count");
	if (node1_movable_only())
		report(run_in_new_cgroup(root, cpus, steer_to_movable_node, NULL),
		       "steering to a movable-only node");
	else
		ksft_test_result_skip("steering to a movable-only node (node 1 is not movable-only)\n");

	if (balancing_len > 0)
		write_text(NUMA_BALANCING, balancing, balancing_len);
	ksft_finished();
}
