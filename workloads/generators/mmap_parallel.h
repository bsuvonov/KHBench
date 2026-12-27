// SPDX-License-Identifier: GPL-2.0
/* Private implementation for mmap_workload.c. Workers survive all passes in
 * a repetition. Only the immutable access order and the cached file are shared. */
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>

struct scan_input {
	const size_t *order;
	size_t items, stride, offset, density;
	bool indexed;
};

static uint64_t read_sequence(const struct view *v, const struct scan_input *in)
{
	uint64_t sum = 0;
	volatile const unsigned char *map = v->map;
	if (in->indexed) {
		for (size_t i = 0; i < in->items; i++)
			sum += map[in->order[i] * page_size];
	} else {
		for (size_t i = 0; i < in->items; i++) {
			size_t first = in->order[i] * in->stride + in->offset;
			for (size_t j = 0; j < in->density; j++)
				sum += map[(first+j) * page_size];
		}
	}
	return sum;
}

struct scan_lane {
	pthread_t thread;
	pid_t tid;
	int cpu, observed_cpu;
	struct view view;
	int64_t initial_rss;
	struct smaps_usage usage;
	uint64_t start, end, cpu_ns, sum;
	long minor, major, input;
};

static struct {
	unsigned count;
	struct scan_lane *lane, **by_address;
	pthread_barrier_t begin, done;
	_Atomic unsigned ready;
	struct scan_input input;
	bool quit, oversubscribed;
} pool;

static void pthread_check(int error)
{
	if (error) errx(1, "reader thread: %s", strerror(error));
}

static void rendezvous(pthread_barrier_t *barrier)
{
	int status = pthread_barrier_wait(barrier);
	if (status != PTHREAD_BARRIER_SERIAL_THREAD) pthread_check(status);
}

static void *scan_thread(void *arg)
{
	struct scan_lane *w = arg;
	size_t bytes = CPU_ALLOC_SIZE(w->cpu + 1);
	cpu_set_t *set = CPU_ALLOC(w->cpu + 1);
	if (!set) err(1, "allocate reader CPU mask");
	CPU_ZERO_S(bytes, set);
	CPU_SET_S(w->cpu, bytes, set);
	pthread_check(pthread_setaffinity_np(pthread_self(), bytes, set));
	CPU_FREE(set);
	w->tid = gettid();
	struct rusage a = {0}, b = {0};
	(void)ns(CLOCK_THREAD_CPUTIME_ID);
	(void)ns(CLOCK_MONOTONIC_RAW);
	if (getrusage(RUSAGE_THREAD, &a) || getrusage(RUSAGE_THREAD, &b)) err(1, "warm counters");
	for (;;) {
		rendezvous(&pool.begin);
		if (pool.quit) return NULL;
		if (getrusage(RUSAGE_THREAD, &a)) err(1, "start counters");
		/* Sharing a logical CPU requires a blocking start. Spinning on a
		 * descheduled sibling would delay its arrival at the gate. */
		if (!pool.oversubscribed) {
			atomic_fetch_add_explicit(&pool.ready, 1, memory_order_acq_rel);
			while (atomic_load_explicit(&pool.ready, memory_order_acquire) != pool.count) {
#ifdef __x86_64__
				__builtin_ia32_pause();
#elif defined(__aarch64__)
				__asm__ volatile("yield");
#endif
			}
		}
		uint64_t cpu = ns(CLOCK_THREAD_CPUTIME_ID);
		uint64_t start = ns(CLOCK_MONOTONIC_RAW);
		uint64_t sum = read_sequence(&w->view, &pool.input);
		w->end = ns(CLOCK_MONOTONIC_RAW);
		w->cpu_ns = ns(CLOCK_THREAD_CPUTIME_ID) - cpu;
		w->start = start;
		w->sum = sum;
		if (getrusage(RUSAGE_THREAD, &b)) err(1, "end counters");
		w->observed_cpu = sched_getcpu();
		w->minor = b.ru_minflt - a.ru_minflt;
		w->major = b.ru_majflt - a.ru_majflt;
		w->input = b.ru_inblock - a.ru_inblock;
		rendezvous(&pool.done);
	}
}

static void start_pool(unsigned threads, char *cpu_order)
{
	pool.count = threads;
	pool.lane = allocate(pool.count, sizeof(*pool.lane));
	pool.by_address = allocate(pool.count, sizeof(*pool.by_address));
	unsigned unique = 0;
	char *token;
	while ((token = strsep(&cpu_order, ","))) {
		uint64_t cpu = number(token);
		if (cpu >= INT_MAX || unique >= threads) errx(2, "invalid reader CPU list");
		pool.lane[unique++].cpu = cpu;
	}
	if (!unique) errx(2, "empty reader CPU list");
	pool.oversubscribed = threads > unique;
	pthread_check(pthread_barrier_init(&pool.begin, NULL, pool.count+1));
	pthread_check(pthread_barrier_init(&pool.done, NULL, pool.count+1));
	for (unsigned i = 0; i < pool.count; i++) {
		struct scan_lane *w = &pool.lane[i];
		pool.by_address[i] = w;
		if (i >= unique) w->cpu = pool.lane[i % unique].cpu;
		pthread_check(pthread_create(&w->thread, NULL, scan_thread, w));
	}
}

static void stop_pool(void)
{
	if (!pool.count) return;
	pool.quit = true;
	rendezvous(&pool.begin);
	for (unsigned i = 0; i < pool.count; i++)
		pthread_check(pthread_join(pool.lane[i].thread, NULL));
	pthread_check(pthread_barrier_destroy(&pool.begin));
	pthread_check(pthread_barrier_destroy(&pool.done));
	free(pool.by_address);
	free(pool.lane);
}

/* The remapped views must follow /proc/self/smaps order for the snapshot. */
static void order_views_by_address(void)
{
	for (unsigned i = 1; i < pool.count; i++) {
		struct scan_lane *lane = pool.by_address[i];
		unsigned j = i;
		while (j && (uintptr_t)pool.by_address[j - 1]->view.map > (uintptr_t)lane->view.map) {
			pool.by_address[j] = pool.by_address[j - 1];
			j--;
		}
		pool.by_address[j] = lane;
	}
}

/* Match the current views in smaps address order without
 * reordering readers. Reuse the final PMD fields if PFNs are unavailable. */
static void snapshot_views(void)
{
	FILE *f = fopen("/proc/self/smaps", "r");
	if (!f) err(1, "/proc/self/smaps");
	char *line = NULL;
	size_t capacity = 0;
	unsigned found = 0;
	struct smaps_usage *usage = NULL;
	while (getline(&line, &capacity, f) != -1) {
		uintptr_t lo, hi;
		if (sscanf(line, "%" SCNxPTR "-%" SCNxPTR, &lo, &hi) == 2) {
			if (found == pool.count) break;
			usage = NULL;
			struct scan_lane *w = pool.by_address[found];
			if (lo != (uintptr_t)w->view.map) continue;
			if (hi - lo != w->view.bytes) errx(1, "unexpected reader mapping size in smaps");
			usage = &w->usage;
			*usage = (struct smaps_usage){ -1, -1, -1 };
			found++;
		} else if (usage) {
			if (sscanf(line, "Rss: %" SCNd64 " kB", &usage->rss) == 1) continue;
			if (sscanf(line, "FilePmdMapped: %" SCNd64 " kB", &usage->file_pmd) == 1) continue;
			sscanf(line, "ShmemPmdMapped: %" SCNd64 " kB", &usage->shmem_pmd);
		}
	}
	if (ferror(f)) err(1, "read /proc/self/smaps");
	free(line);
	fclose(f);
	if (found != pool.count) errx(1, "reader mapping missing in smaps");
	for (unsigned i = 0; i < pool.count; i++)
		if (pool.lane[i].usage.rss < 0) errx(1, "reader RSS missing in smaps");
}

static void parallel_scan(const struct scan_input *in)
{
	/* The worker remaps the file for each pass. */
	order_views_by_address();
	snapshot_views();
	for (unsigned i = 0; i < pool.count; i++)
		pool.lane[i].initial_rss = pool.lane[i].usage.rss;
	pool.input = *in;
	atomic_store_explicit(&pool.ready, 0, memory_order_relaxed);
	rendezvous(&pool.begin);
	rendezvous(&pool.done);
	snapshot_views();
	fputs("{\"event\":\"scan\"", stdout);
	print_residency("resident_after", &pool.lane[0].view);
	fputs(",\"parallel_readers\":[", stdout);
	for (unsigned i = 0; i < pool.count; i++) {
		struct scan_lane *w = &pool.lane[i];
		printf("%s{\"cpu\":%d,\"tid\":%d,\"start_ns\":%" PRIu64 ",\"end_ns\":%" PRIu64
		       ",\"cpu_ns\":%" PRIu64 ",\"reads\":%zu,\"checksum\":%" PRIu64
		       ",\"minor_faults\":%ld,\"major_faults\":%ld,\"input_blocks\":%ld",
		       i ? "," : "", w->observed_cpu, w->tid, w->start, w->end, w->cpu_ns,
		       in->items * (in->indexed ? 1 : in->density), w->sum, w->minor, w->major, w->input);
		print_kib("rss_before_kib", w->initial_rss);
		print_kib("rss_kib", w->usage.rss);
		putchar('}');
	}
	puts("]}");
}
