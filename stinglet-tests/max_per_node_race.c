/*
 * Deterministic reproducer for the memory.max_per_node allocation race.
 *
 * Node 0 is filled to its limit, the limit is raised by one page, and NTHREADS
 * threads each allocate one page. At most one may land on node 0.
 *
 * To line the threads up, each page is filled with UFFDIO_COPY from a source
 * page that is itself registered with userfaultfd. The kernel allocates the
 * destination page (per-node check), blocks while copying from the source, and
 * only charges it (per-node count) once the source fault is resolved.
 *
 * Needs two NUMA nodes, cgroup v2 and root.
 *
 *   gcc -O2 -pthread -o max_per_node_race max_per_node_race.c
 *   sudo ./max_per_node_race           # all threads between check and charge
 *   sudo ./max_per_node_race serial    # control: one thread at a time
 */
#define _GNU_SOURCE
#include <err.h>
#include <fcntl.h>
#include <linux/userfaultfd.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

#define PG 4096UL
#define BASE (64UL << 20)
#define NTHREADS 64
#define CG "/sys/fs/cgroup/max_per_node_race"

static char *src, *dst;
static int uffd;
static atomic_int go[NTHREADS], done[NTHREADS];

/* No stdio: its buffers could fault in a page and use up the headroom. */
static void write_file(const char *path, const char *fmt, ...)
{
	char buf[256];
	va_list ap;
	int fd, n;

	va_start(ap, fmt);
	n = vsnprintf(buf, sizeof(buf), fmt, ap);
	va_end(ap);
	fd = open(path, O_WRONLY);
	if (fd < 0 || write(fd, buf, n) != n || close(fd))
		err(1, "%s", path);
}

/* A cgroup whose CPUs are on node 0, so allocations prefer node 0. */
static void enter_cgroup(void)
{
	char cpus[256];
	FILE *f = fopen("/sys/devices/system/node/node0/cpulist", "r");

	if (!f || !fgets(cpus, sizeof(cpus), f))
		err(1, "node0 cpulist");
	fclose(f);
	write_file("/proc/sys/kernel/numa_balancing", "0");
	write_file("/sys/fs/cgroup/cgroup.subtree_control", "+cpuset +memory");
	if (mkdir(CG, 0755))
		err(1, "mkdir " CG);
	write_file(CG "/cpuset.cpus", "%s", cpus);
	write_file(CG "/cpuset.mems", "0-1");
	write_file(CG "/cgroup.procs", "%d", getpid());
}

static char *map_pages(size_t len)
{
	char *p = mmap(NULL, len, PROT_READ | PROT_WRITE,
		       MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);

	if (p == MAP_FAILED || madvise(p, len, MADV_NOHUGEPAGE))
		err(1, "mmap");
	return p;
}

static int node_of(void *p)
{
	int node = -1;

	if (syscall(SYS_move_pages, 0, 1UL, &p, NULL, &node, 0))
		err(1, "move_pages");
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
		err(1, "UFFDIO_COPY");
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
		err(1, "UFFDIO_REGISTER");
}

/* Wait until a worker is stuck reading its source page. */
static uint64_t wait_parked(void)
{
	struct uffd_msg msg;

	if (read(uffd, &msg, sizeof(msg)) != sizeof(msg) ||
	    msg.event != UFFD_EVENT_PAGEFAULT)
		err(1, "read uffd");
	return msg.arg.pagefault.address & ~(PG - 1);
}

/* Let it continue. The zero page allocates and charges nothing. */
static void release(uint64_t addr)
{
	struct uffdio_zeropage z = { .range = { addr, PG } };

	if (ioctl(uffd, UFFDIO_ZEROPAGE, &z))
		err(1, "UFFDIO_ZEROPAGE");
}

int main(int argc, char **argv)
{
	int serial = argc > 1 && !strcmp(argv[1], "serial");
	struct uffdio_api api = { .api = UFFD_API };
	uint64_t parked[NTHREADS];
	pthread_attr_t attr;
	pthread_t th;
	int i, on_node0 = 0;
	size_t off;
	char *fill;

	enter_cgroup();
	/* create the threads and fault everything in before limiting memory */
	/* small stacks: mlockall() below charges all of them to node 0 */
	pthread_attr_init(&attr);
	pthread_attr_setstacksize(&attr, 128 * 1024);
	for (i = 0; i < NTHREADS; i++)
		if (pthread_create(&th, &attr, worker, (void *)(long)i))
			errx(1, "pthread_create");
	usleep(100000);
	if (mlockall(MCL_CURRENT))
		err(1, "mlockall");

	src = map_pages(NTHREADS * PG);
	dst = map_pages(NTHREADS * PG);
	uffd = syscall(SYS_userfaultfd, O_CLOEXEC);
	if (uffd < 0 || ioctl(uffd, UFFDIO_API, &api))
		err(1, "userfaultfd");
	watch(src);
	watch(dst);

	/* fill node 0 to its limit: stop at the first page that spills over */
	write_file(CG "/memory.max_per_node", "0 %lu", BASE);
	fill = map_pages(2 * BASE);
	for (off = 0; off < 2 * BASE; off += PG) {
		fill[off] = 1;
		if (node_of(fill + off) != 0)
			break;
	}
	if (off == 0 || off == 2 * BASE)
		errx(1, "could not fill node 0 to its limit (spilled at %zu)", off);

	/* room for exactly one more page */
	write_file(CG "/memory.max_per_node", "0 %lu", BASE + PG);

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
	printf("%s: room for 1 page on node 0, %d of %d threads got one there: %s\n",
	       serial ? "serial    " : "concurrent", on_node0, NTHREADS,
	       on_node0 > 1 ? "LIMIT EXCEEDED" : "ok");

	write_file("/sys/fs/cgroup/cgroup.procs", "%d", getpid());
	rmdir(CG);	/* fails harmlessly while our pages are still charged */
	return on_node0 > 1;
}
