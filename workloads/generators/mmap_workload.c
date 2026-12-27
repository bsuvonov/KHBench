// SPDX-License-Identifier: GPL-2.0
#define _GNU_SOURCE
#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <limits.h>
#include <linux/kernel-page-flags.h>
#include <linux/perf_event.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>
#include "../../runner/order_fingerprint.h"
#include "run_case.h"

static size_t page_size;
/* Worker-wide output. All lanes read the same file. */
static const char *residency_map;

static uint64_t number(const char *s)
{
	char *end;
	errno = 0;
	unsigned long long n = strtoull(s, &end, 10);
	if (*s < '0' || *s > '9' || *end || errno)
		errx(2, "invalid unsigned integer: %s", s);
	return n;
}

static uint64_t ns(clockid_t clock)
{
	struct timespec ts;
	if (clock_gettime(clock, &ts)) err(1, "clock_gettime");
	return (uint64_t)ts.tv_sec * 1000000000 + ts.tv_nsec;
}

static void *allocate(size_t n, size_t size)
{
	void *p = calloc(n, size);
	if (!p) err(1, "calloc");
	return p;
}

struct smaps_usage { int64_t rss, file_pmd, shmem_pmd; };

struct view {
	unsigned char *map;
	size_t bytes, pages;
	ino_t inode;
	dev_t device;
	unsigned char *demand, *windows;
};

static struct view open_view_prefix(const char *path, size_t align_pages, int advice, size_t prefix_bytes)
{
	int fd = open(path, O_RDONLY | O_CLOEXEC);
	struct stat st;
	if (fd < 0 || fstat(fd, &st)) err(1, "%s", path);
	if (!S_ISREG(st.st_mode) || st.st_size <= 0 ||
	    (!prefix_bytes && (st.st_size % page_size || (uintmax_t)st.st_size > SIZE_MAX)))
		errx(2, "expected a nonempty, page-aligned regular file");
	if (prefix_bytes && (prefix_bytes % page_size || prefix_bytes > (uintmax_t)st.st_size))
		errx(2, "mapping helper prefix exceeds file or is not page-aligned");
	size_t bytes = prefix_bytes ? prefix_bytes : (size_t)st.st_size, align = align_pages * page_size;
	if (bytes > SIZE_MAX - align) errx(2, "mapping too large");
	// Reserve our own address range so native windows align with file offsets.
	char *space = mmap(NULL, bytes + align, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (space == MAP_FAILED) err(1, "reserve mapping");
	size_t prefix = (align - (uintptr_t)space % align) % align;
	unsigned char *map = mmap(space + prefix, bytes, PROT_READ, MAP_SHARED | MAP_FIXED, fd, 0);
	if (map == MAP_FAILED) err(1, "mmap file");
	if ((prefix && munmap(space, prefix)) ||
	    munmap(map + bytes, align - prefix) || close(fd)) err(1, "finish mapping");
	if (madvise(map, bytes, advice)) err(1, "madvise file mapping");
	return (struct view){ .map=map, .bytes=bytes, .pages=bytes/page_size, .inode=st.st_ino, .device=st.st_dev };
}

static struct view open_view(const char *path, size_t align_pages, int advice)
{
	return open_view_prefix(path, align_pages, advice, 0);
}

static size_t resident(const struct view *v, bool *saved)
{
	unsigned char *vec = allocate(v->pages, 1);
	if (mincore(v->map, v->bytes, vec)) err(1, "mincore");
	size_t count = 0;
	for (size_t i = 0; i < v->pages; i++) count += vec[i] & 1;
	/* Preserve the failed sample itself. Another mincore() could see
	 * different pages, even without any further reads by this worker. */
	if (saved && count != v->pages && residency_map) {
		FILE *out = fopen(residency_map, "wbx");
		*saved = out && fwrite(vec, 1, v->pages, out) == v->pages && !ferror(out);
		if (out && fclose(out)) *saved = false;
		if (!*saved) warn("save residency map");
	}
	free(vec);
	return count;
}

static void print_residency(const char *field, const struct view *v)
{
	bool saved = false;
	size_t count = resident(v, &saved);
	printf(",\"%s\":%zu", field, count);
	if (count != v->pages && residency_map)
		printf(",\"residency_map_saved\":%s", saved ? "true" : "false");
}

static int64_t kib_field(const char *path, const char *field, const void *map, bool optional)
{
	FILE *f = fopen(path, "r");
	if (!f && optional) return -1;
	if (!f) err(1, "%s", path);
	char line[512];
	bool selected = map == NULL;
	while (fgets(line, sizeof(line), f)) {
		unsigned long lo, hi, value;
		if (map && sscanf(line, "%lx-%lx", &lo, &hi) == 2)
			selected = lo == (uintptr_t)map;
		size_t len = strlen(field);
		if (selected && strncmp(line, field, len) == 0 && sscanf(line + len, "%lu kB", &value) == 1) {
			fclose(f);
			return value;
		}
	}
	fclose(f);
	if (optional) return -1;
	errx(1, "%s missing in %s", field, path);
}

static void print_kib(const char *name, int64_t value)
{
	printf(",\"%s\":", name);
	if (value < 0) fputs("null", stdout);
	else printf("%" PRId64, value);
}

static void control_cycles(int *fd, unsigned long operation, bool optional, int *perf_errno)
{
	if (*fd < 0 || !ioctl(*fd, operation, 0)) return;
	if (!optional) err(1, "control CPU cycle counter");
	*perf_errno = errno;
	close(*fd);
	*fd = -1;
}

static bool read_at(int fd, void *buf, size_t n, uint64_t offset)
{
	ssize_t got;
	do { got = pread(fd, buf, n, offset); } while (got < 0 && errno == EINTR);
	if (got == (ssize_t)n) return true;
	if (got >= 0) errno = EIO;
	return false;
}

struct mapped_pages { size_t present, compound, demand, reference; int error; };

/* The file and the virtual mapping both start at a page-table boundary.
 * Check complete folios, including the PFN sequence and the next head.
 * A compound bit alone cannot distinguish orders or a clipped folio. */
static void verify_folio_order(const struct view *v, unsigned order)
{
	const size_t span = 1UL << order;
	const uint64_t mask = (1ULL << 55) - 1;
	const uint64_t compound = (1ULL << KPF_COMPOUND_HEAD) | (1ULL << KPF_COMPOUND_TAIL);
	int pm = open("/proc/self/pagemap", O_RDONLY);
	int flags = open("/proc/kpageflags", O_RDONLY);
	if (pm < 0 || flags < 0) err(1, "folio order requires pagemap and kpageflags");
	if (v->pages % span) errx(1, "mapping ends inside a requested folio");
	for (size_t start = 0; start < v->pages; start += 512) {
		uint64_t entries[512], bits[512];
		size_t count = v->pages - start < 512 ? v->pages - start : 512;
		if (!read_at(pm, entries, count * 8, ((uintptr_t)v->map / page_size + start) * 8))
			err(1, "read folio PFNs");
		for (size_t i = 0; i < count; i += span) {
			uint64_t head = entries[i] & mask;
			if (!head) errx(1, "folio order requires visible page frame numbers");
			if (!read_at(flags, bits, span * 8, head * 8)) err(1, "read folio flags");
			for (size_t j = 0; j < span; j++) {
				uint64_t expected = !order ? 0 : 1ULL << (j ? KPF_COMPOUND_TAIL : KPF_COMPOUND_HEAD);
				if ((entries[i+j] >> 61) != 5 || (entries[i+j] & mask) != head+j ||
				    (bits[j] & compound) != expected || !(bits[j] & (1ULL << KPF_MMAP)))
					errx(1, "expected order-%u file folios at page %zu", order, start+i+j);
			}
			if (order) {
				uint64_t next;
				if (!read_at(flags, &next, 8, (head+span)*8)) err(1, "read folio boundary");
				if (next & (1ULL << KPF_COMPOUND_TAIL))
					errx(1, "folio at page %zu exceeds requested order-%u", start+i, order);
			}
		}
	}
	close(flags);
	close(pm);
}

static struct mapped_pages page_counts(const struct view *v, size_t stride, size_t offset, size_t density,
				       bool optional, size_t width)
{
	uint64_t entry[512], cache[512];
	const uint64_t pfn_mask = (1ULL << 55) - 1;
	struct mapped_pages totals = {0};
	int pm = open("/proc/self/pagemap", O_RDONLY), flags = -1;
	if (pm < 0 || (flags = open("/proc/kpageflags", O_RDONLY)) < 0) goto unavailable;
	for (size_t start = 0; start < v->pages; start += 512) {
		size_t count = v->pages - start < 512 ? v->pages - start : 512;
		if (!read_at(pm, entry, count * 8, ((uintptr_t)v->map / page_size + start) * 8))
			goto unavailable;
		size_t start_run = 0, end_run = 0;
		for (size_t j = 0; j < count; j++) {
			if (!(entry[j] >> 63)) continue;
			uint64_t pfn = entry[j] & pfn_mask;
			if (!pfn) { errno = EACCES; goto unavailable; }
			/* Query each mapped PFN on every pass. Reading a 512-entry
			 * block per isolated mapping can dwarf the work being checked. */
			if (j >= end_run) {
				start_run = j;
				end_run = j + 1;
				while (end_run < count && (entry[end_run] >> 63) &&
				       (entry[end_run] & pfn_mask) == pfn + (end_run - j))
					end_run++;
				if (!read_at(flags, cache, (end_run - j) * 8, pfn * 8)) goto unavailable;
			}
			uint64_t page_flags = cache[j - start_run];
			/* A missing or stale file page cannot establish an order-0 mapping. */
			if (optional && (!(entry[j] & (1ULL << 61)) || !(page_flags & (1ULL << KPF_MMAP)))) {
				errno = ESTALE;
				goto unavailable;
			}
			totals.present++;
			if (v->demand) {
				totals.demand += v->demand[start+j];
				totals.reference += v->windows[(start+j)/width];
			} else {
				size_t slot = (start + j) % stride;
				totals.demand += slot >= offset && slot - offset < density;
				if (width && slot/width >= offset/width && slot/width <= (offset+density-1)/width)
					totals.reference++;
			}
			totals.compound += !!(page_flags &
				((1ULL << KPF_COMPOUND_HEAD) | (1ULL << KPF_COMPOUND_TAIL)));
		}
	}
	goto done;
unavailable:
	if (!optional) err(1, "inspect mapped pages (requires readable PFNs and kpageflags)");
	totals.error = errno;
done:
	if (pm >= 0) close(pm);
	if (flags >= 0) close(flags);
	return totals;
}

static void print_folio_fields(const struct view *v, size_t stride, size_t offset, size_t density,
                               size_t width, const struct smaps_usage *usage)
{
	struct mapped_pages m = page_counts(v, stride, offset, density, true, width);
	printf("\"page_flags_errno\":%d", m.error);
	if (!m.error) {
		printf(",\"present\":%zu,\"demand_present\":%zu,\"compound_pages\":%zu",
		       m.present, m.demand, m.compound);
		if (width) printf(",\"reference_present\":%zu", m.reference);
	} else {
		print_kib("file_pmd_mapped_kib", usage ? usage->file_pmd :
			  kib_field("/proc/self/smaps", "FilePmdMapped:", v->map, true));
		print_kib("shmem_pmd_mapped_kib", usage ? usage->shmem_pmd :
			  kib_field("/proc/self/smaps", "ShmemPmdMapped:", v->map, true));
	}
}

static uint64_t random64(uint64_t *seed)
{
	uint64_t x = (*seed += UINT64_C(0x9e3779b97f4a7c15));
	x = (x ^ (x >> 30)) * UINT64_C(0xbf58476d1ce4e5b9);
	x = (x ^ (x >> 27)) * UINT64_C(0x94d049bb133111eb);
	return x ^ (x >> 31);
}

static void action(char *buf, size_t n)
{
	if (!fgets(buf, n, stdin)) exit(feof(stdin) ? 0 : 1);
	buf[strcspn(buf, "\n")] = 0;
}

/* Replay the same page indices after timing. Each index occurs once per scan. */
static void report_coverage(const size_t *order, size_t pages, size_t stride, size_t offset,
			    size_t density, size_t width)
{
	if (!width) errx(2, "coverage window must contain at least one page");
	size_t complete = pages / width;
	size_t current = SIZE_MAX, previous = SIZE_MAX, touches = 0, previous_touches = 0;
	size_t dense = 0, pairs = 0;
	for (size_t i = 0; i < pages / stride; i++) {
		size_t first = order[i] * stride + offset;
		for (size_t j = 0; j < density; j++) {
			size_t window = (first + j) / width;
			if (window != current) {
				previous = current;
				previous_touches = touches;
				current = window;
				touches = 0;
			}
			if (++touches != width || current >= complete) continue;
			dense++;
			if (previous < complete && previous_touches == width &&
			    (previous + 1 == current || current + 1 == previous)) pairs++;
		}
	}
	printf("{\"event\":\"coverage\",\"window_pages\":%zu,\"minimum_touches\":%zu,"
	       "\"complete_windows\":%zu,\"dense_windows\":%zu,\"adjacent_pairs\":%zu}\n",
	       width, width, complete, dense, pairs);
}

static int file_event(const char *name, ino_t inode)
{
	const char *roots[] = {"/sys/kernel/tracing", "/sys/kernel/debug/tracing"};
	FILE *file = NULL;
	char path[PATH_MAX], filter[80];
	for (size_t i = 0; i < sizeof(roots)/sizeof(roots[0]) && !file; i++) {
		snprintf(path, sizeof(path), "%s/events/filemap/%s/id", roots[i], name);
		file = fopen(path, "r");
	}
	unsigned long long id;
	if (!file || fscanf(file, "%llu", &id) != 1) errx(1, "no tracepoint ID for %s", name);
	fclose(file);
	struct perf_event_attr attr = { .type = PERF_TYPE_TRACEPOINT, .size = sizeof(attr), .config = id };
	int fd = syscall(SYS_perf_event_open, &attr, 0, -1, -1, PERF_FLAG_FD_CLOEXEC);
	if (fd < 0) err(1, "%s", name);
	snprintf(filter, sizeof(filter), "i_ino == %ju", (uintmax_t)inode);
	if (ioctl(fd, PERF_EVENT_IOC_SET_FILTER, filter)) err(1, "filter %s", name);
	return fd;
}

/* Populate all pages and remove just the runs specified by the mask. */
static void prepare_partial(const struct view *v, const char *path, int folio_order)
{
	unsigned char *mask = allocate(v->pages, 1);
	FILE *input = fopen(path, "rb");
	if (!input || fread(mask, 1, v->pages, input) != v->pages || fgetc(input) != EOF ||
	    ferror(input) || fclose(input)) errx(1, "invalid PTE mask");
	for (size_t i = 0; i < v->pages; i++) {
		if (mask[i] > 1 || *(volatile unsigned char *)(v->map + i*page_size) != 1+i%251)
			errx(1, "invalid PTE mask or fixture");
	}
	if (folio_order >= 0) verify_folio_order(v, folio_order);
	for (size_t i = 0; i < v->pages; ) {
		if (mask[i]) { i++; continue; }
		size_t start = i;
		while (i < v->pages && !mask[i]) i++;
		if (madvise(v->map + start*page_size, (i-start)*page_size, MADV_DONTNEED))
			err(1, "drop PTEs");
	}
	int fd = open("/proc/self/pagemap", O_RDONLY);
	uint64_t entries[512];
	for (size_t i = 0; i < v->pages; i += 512) {
		size_t n = v->pages-i < 512 ? v->pages-i : 512;
		if (fd < 0 || !read_at(fd, entries, n*8, ((uintptr_t)v->map/page_size+i)*8))
			err(1, "read initial PTEs");
		for (size_t j = 0; j < n; j++)
			if ((entries[j] >> 61) != (mask[i+j] ? 5U : 0U))
				errx(1, "unexpected initial PTE at page %zu", i+j);
	}
	close(fd);
	free(mask);
	printf("{\"event\":\"prepared\",\"verified_pte_pages\":%zu", v->pages);
	print_residency("resident", v);
	puts("}");
}

#include "mmap_parallel.h"

/* Only the separate diagnostic worker reads a timer per region. Derive the
 * boundaries from the actual page list, independently of the schedule. */
enum { LOCALITY_PAGES = 512 };
struct region_sample {
	size_t id, first, first_offset, reads, mapped;
	uint64_t cpu;
	long minor;
};

static struct region_sample *prepare_regions(const struct view *v, const struct scan_input *input)
{
	size_t n = v->pages / LOCALITY_PAGES, pos = 0;
	struct region_sample *rows = allocate(n, sizeof(*rows));
	for (size_t i = 0; i < n; i++) {
		if (pos == input->items) errx(2, "incomplete locality profile");
		size_t start = pos, id = input->order[pos] / LOCALITY_PAGES;
		while (pos < input->items && input->order[pos] / LOCALITY_PAGES == id) pos++;
		rows[i] = (struct region_sample){ .id=id, .first=start, .reads=pos-start,
			.first_offset=input->order[start] % LOCALITY_PAGES };
	}
	if (pos != input->items) errx(2, "nonconsecutive locality visits");
	return rows;
}

static uint64_t profile_regions(const struct view *v, const struct scan_input *input,
				struct region_sample *rows)
{
	uint64_t sum = 0;
	for (size_t i = 0; i < v->pages / LOCALITY_PAGES; i++) {
		struct region_sample *r = &rows[i];
		struct scan_input sub = *input;
		sub.order += r->first;
		sub.items = r->reads;
		struct rusage before, after;
		if (getrusage(RUSAGE_THREAD, &before)) err(1, "start region");
		uint64_t start = ns(CLOCK_THREAD_CPUTIME_ID);
		sum += read_sequence(v, &sub);
		r->cpu = ns(CLOCK_THREAD_CPUTIME_ID) - start;
		if (getrusage(RUSAGE_THREAD, &after)) err(1, "finish region");
		r->minor = after.ru_minflt - before.ru_minflt;
	}
	return sum;
}

static void print_regions(const struct view *v, struct region_sample *rows)
{
	/* Present bits need no PFNs. Preserve timing if pagemap is unavailable. */
	int fd = open("/proc/self/pagemap", O_RDONLY);
	bool available = fd >= 0;
	for (size_t i = 0; available && i < v->pages / LOCALITY_PAGES; i++) {
		uint64_t ptes[LOCALITY_PAGES];
		uint64_t page = (uintptr_t)v->map / page_size + rows[i].id * LOCALITY_PAGES;
		available = read_at(fd, ptes, sizeof(ptes), page * sizeof(*ptes));
		if (available)
			for (size_t j = 0; j < LOCALITY_PAGES; j++) rows[i].mapped += ptes[j] >> 63;
	}
	if (fd >= 0) close(fd);
	printf(",\"region_profile\":[");
	for (size_t i = 0; i < v->pages / LOCALITY_PAGES; i++) {
		struct region_sample *r = &rows[i];
		printf("%s{\"region\":%zu,\"first_offset\":%zu,\"reads\":%zu,\"cpu_ns\":%" PRIu64
		       ",\"minor_faults\":%ld,\"mapped_pages\":", i ? "," : "", r->id, r->first_offset,
		       r->reads, r->cpu, r->minor);
		if (available) printf("%zu}", r->mapped);
		else printf("null}");
	}
	putchar(']');
}

static int sparse(int argc, char **argv, int advice)
{
	int folio_order = -1;
	if (argc >= 5 && !strcmp(argv[argc-2], "--folio-order")) {
		uint64_t requested = number(argv[argc-1]);
		if (requested > 6) errx(2, "folio order must be between 0 and 6");
		folio_order = (int)requested;
		argc -= 2;
	}
	uint64_t threads = 1;
	char *cpu_order = NULL;
	if (argc >= 6 && !strcmp(argv[argc-2], "--residency-map")) {
		residency_map = argv[argc-1];
		argc -= 2;
	}
	if (argc >= 7 && !strcmp(argv[argc-3], "--parallel")) {
		threads = number(argv[argc-2]);
		cpu_order = argv[argc-1];
		if (threads < 2 || threads >= INT_MAX) errx(2, "invalid parallel reader count");
		argc -= 3;
	}
	const char *mask = NULL;

	if (argc >= 5 && !strcmp(argv[argc-2], "--pte-mask")) {
		mask = argv[argc-1];
		argc -= 2;
	}
	const char *list = NULL;
	size_t width = 0;
	if (argc >= 7 && !strcmp(argv[argc-3], "--page-list")) {
		list = argv[argc-2];
		width = number(argv[argc-1]);
		argc -= 3;
	}
	bool sequential = argc > 7 && !strcmp(argv[argc-1], "--sequential");
	if (sequential) argc--;
	bool reclaim = argc == 8 && !strcmp(argv[7], "--reclaim");
	bool dispatch = argc == 8 && !strcmp(argv[7], "--dispatch");
	bool sparse_list = list && argc == 4 && !strcmp(argv[3], "--native");
	bool native = sparse_list || (argc == 8 && !strcmp(argv[7], "--native"));
	if (list && (!native || (!sparse_list && !sequential) || !width)) errx(2, "page list requires a native scan and a reference width");
	if (argc != 7 && !reclaim && !dispatch && !native)
		errx(2, "sparse FILE STRIDE_PAGES OFFSET_PAGES PAGES_PER_REGION SEED [--reclaim|--dispatch|--native] [--sequential]");
	size_t stride = sparse_list ? width : number(argv[3]);
	size_t offset = sparse_list ? 0 : number(argv[4]), density = sparse_list ? 1 : number(argv[5]);
	uint64_t seed = sparse_list ? 0 : number(argv[6]);
	if (threads > 1) {
		if (!native || mask) errx(2, "parallel mode requires fresh native mappings");
		start_pool(threads, cpu_order);
	}
next_pass: ;
	bool prepared = false, next = false;
	if (mask && (list || !native || !sequential || density != stride || stride != 16 || offset))
		errx(2, "PTE mask requires a full sequential scan");
	if (folio_order >= 0 && !mask) errx(2, "folio order requires a PTE mask");
	if (!stride || !density || offset >= stride || density > stride - offset)
		errx(2, "demand pages must fit inside a stride");
	struct view v = open_view(argv[2], page_size / sizeof(uint64_t), advice);
	if (!sparse_list && v.pages % stride) errx(2, "file pages must be divisible by stride");
	size_t regions = v.pages / stride;
	size_t items = list ? regions*density : regions;
	if (sparse_list) {
		struct stat st;
		if (stat(list, &st) || !S_ISREG(st.st_mode) || st.st_size <= 0 ||
		    st.st_size % sizeof(uint64_t) || st.st_size / sizeof(uint64_t) > v.pages)
			errx(2, "invalid sparse page list length");
		items = st.st_size / sizeof(uint64_t);
		v.demand = allocate(v.pages, 1);
		/* A reporting width can leave a partial final window. */
		v.windows = allocate(regions + !!(v.pages % width), 1);
	}
	uint64_t *order = allocate(items, sizeof(*order));
	if (list) {
		FILE *f = fopen(list, "rb");
		if (!f || fread(order, sizeof(*order), items, f) != items || fgetc(f) != EOF || ferror(f) || fclose(f))
			errx(2, "invalid page list length");
		for (size_t i = 0; i < items; i++) {
			if (sparse_list) {
				if (order[i] >= v.pages || v.demand[order[i]]) errx(2, "invalid sparse page index");
				v.demand[order[i]] = 1;
				v.windows[order[i]/width] = 1;
			} else if (order[i] / stride != i / density || order[i] % stride < offset || order[i] % stride >= offset+density)
				errx(2, "page list leaves requested row");
		}
	} else {
		for (size_t i = 0; i < regions; i++) order[i] = i;
	}
	for (size_t n = sequential || list ? 0 : regions; n > 1; n--) {
		size_t j = random64(&seed) % n, tmp = order[j];
		order[j] = order[n-1]; order[n-1] = tmp;
	}
	struct scan_input input = {order, items, stride, offset, density, list != NULL};
	for (unsigned i = 0; i < pool.count; i++) {
		struct view other = i ? open_view(argv[2], page_size / sizeof(uint64_t), advice) : v;
		if (other.inode != v.inode || other.pages != v.pages) errx(1, "parallel file changed");
		other.demand = v.demand;
		other.windows = v.windows;
		pool.lane[i].view = other;
	}
	uint64_t order_hash = ORDER_FINGERPRINT_INITIAL;
	for (size_t i = 0; i < items; i++)
		order_hash = order_fingerprint_add(order_hash, order[i]);
	struct perf_event_attr attr = { .size = sizeof(attr), .type = PERF_TYPE_HARDWARE,
		.config = PERF_COUNT_HW_CPU_CYCLES, .disabled = 1, .exclude_hv = 1,
		.pinned = 1, .read_format = PERF_FORMAT_TOTAL_TIME_ENABLED | PERF_FORMAT_TOTAL_TIME_RUNNING };
	int perf = reclaim || dispatch || pool.count ? -1 : (int)syscall(SYS_perf_event_open, &attr, 0, -1, -1, PERF_FLAG_FD_CLOEXEC);
	int perf_errno = perf < 0 && native ? errno : 0;
	if (!reclaim && !dispatch && !native && perf < 0) err(1, "CPU cycles (user and kernel)");
	int walk = -1, ordinary = -1;
	if (dispatch) {
		walk = file_event("mm_filemap_map_pages", v.inode);
		ordinary = file_event("mm_filemap_fault", v.inode);
	}
	printf("{\"event\":\"ready\",\"pid\":%d,\"reader_cpu\":%d,\"inode\":%ju,\"pages\":%zu",
	       getpid(), sched_getcpu(), (uintmax_t)v.inode, v.pages);
	print_residency("resident", &v);
	printf(",\"order_fingerprint\":\"%016jx\",\"base_page_phase\":%zu%s}\n",
	       (uintmax_t)order_hash, ((uintptr_t)v.map / page_size) % (page_size / sizeof(uint64_t)),
	       native ? ",\"can_inspect_folios\":true" : "");
	for (;;) {
		char cmd[64];
		action(cmd, sizeof(cmd));
		if (!strcmp(cmd, "quit")) break;
		if (native && !strncmp(cmd, "next ", 5)) {
			if (sscanf(cmd + 5, "%zu %" SCNu64, &offset, &seed) != 2)
				errx(2, "expected next OFFSET SEED");
			next = true;
			break;
		}
		if (mask && !strcmp(cmd, "prepare")) {
			prepare_partial(&v, mask, folio_order);
			prepared = true;
			continue;
		}
		if (native && !list && !strncmp(cmd, "coverage ", 9)) {
			report_coverage(order, v.pages, stride, offset, density, number(cmd + 9));
			continue;
		}
		if (native && !strcmp(cmd, "folios")) {
			printf("{\"event\":\"folios\",");
			if (!pool.count) {
				if (folio_order >= 0) {
					verify_folio_order(&v, folio_order);
					printf("\"verified_order\":%d,\"verified_pages\":%zu,", folio_order, v.pages);
				}
				print_folio_fields(&v, stride, offset, density, width, NULL);
			}
			else {
				fputs("\"readers\":[", stdout);
				for (unsigned i = 0; i < pool.count; i++) {
					fputs(i ? ",{" : "{", stdout);
					print_folio_fields(&pool.lane[i].view, stride, offset, density,
							   width, &pool.lane[i].usage);
					putchar('}');
				}
				putchar(']');
			}
			puts("}");
			continue;
		}
		if (!strcmp(cmd, "reset")) {
			for (unsigned i = 1; i < pool.count; i++)
				if (madvise(pool.lane[i].view.map, v.bytes, MADV_DONTNEED)) err(1, "parallel reset");
			if (madvise(v.map, v.bytes, MADV_DONTNEED)) err(1, "MADV_DONTNEED");
			puts("{\"event\":\"reset\"}");
			continue;
		}
		bool profile = !strcmp(cmd, "profile-regions");
		if (profile && (!sparse_list || pool.count || v.pages % LOCALITY_PAGES))
			errx(2, "region diagnostics require one indexed reader and complete regions");
		if (!profile && strcmp(cmd, "scan")) errx(2, "unknown sparse command: %s", cmd);
		if (mask && !prepared) errx(1, "scan requires PTE preparation");
		prepared = false;
		if (pool.count) {
			parallel_scan(&input);
			continue;
		}
		struct region_sample *samples = profile ? prepare_regions(&v, &input) : NULL;
		int64_t pte = kib_field("/proc/self/status", "VmPTE:", NULL, native);
		int64_t rss0 = kib_field("/proc/self/smaps", "Rss:", v.map, native);
		struct rusage before, after;
		uint64_t sum = 0, pc[3] = {0};
		if (dispatch && (ioctl(walk, PERF_EVENT_IOC_RESET, 0) || ioctl(ordinary, PERF_EVENT_IOC_RESET, 0)))
			err(1, "reset dispatch counters");
		ns(CLOCK_THREAD_CPUTIME_ID);
		if (native) ns(CLOCK_MONOTONIC_RAW); /* Fault in the wall clock before counting file faults. */
		if (getrusage(RUSAGE_THREAD, &before)) err(1, "start counters");
		control_cycles(&perf, PERF_EVENT_IOC_RESET, native, &perf_errno);
		control_cycles(&perf, PERF_EVENT_IOC_ENABLE, native, &perf_errno);
		uint64_t t = ns(CLOCK_THREAD_CPUTIME_ID);
		uint64_t wall = ns(CLOCK_MONOTONIC_RAW);
		sum = samples ? profile_regions(&v, &input, samples) : read_sequence(&v, &input);
		wall = ns(CLOCK_MONOTONIC_RAW) - wall;
		t = ns(CLOCK_THREAD_CPUTIME_ID) - t;
		control_cycles(&perf, PERF_EVENT_IOC_DISABLE, native, &perf_errno);
		if (getrusage(RUSAGE_THREAD, &after)) err(1, "stop counters");
		bool counted = perf >= 0 && read(perf, pc, sizeof(pc)) == sizeof(pc)
			&& pc[0] && pc[2] && pc[1] == pc[2];
		if (perf >= 0 && !counted && !native) errx(1, "incomplete hardware cycle count");
		char cycles[32];
		if (native && !counted) strcpy(cycles, "null");
		else snprintf(cycles, sizeof(cycles), "%" PRIu64, pc[0]);
		printf("{\"event\":\"scan\",\"reads\":%zu,\"checksum\":%" PRIu64
		       ",\"elapsed_ns\":%" PRIu64 ",\"cpu_ns\":%" PRIu64 ",\"cycles\":%s,\"perf_open_errno\":%d,"
		       "\"minor_faults\":%ld,\"major_faults\":%ld",
		       list ? items : regions*density, sum, wall, t, cycles, perf_errno,
		       after.ru_minflt-before.ru_minflt, after.ru_majflt-before.ru_majflt);
		if (mask) printf(",\"verified_pte_pages\":%zu", v.pages);
		if (samples) {
			print_regions(&v, samples);
			free(samples);
		}
		print_kib("rss_before_kib", rss0);
		print_kib("rss_kib", kib_field("/proc/self/smaps", "Rss:", v.map, native));
		print_kib("vmpte_before_kib", pte);
		print_kib("vmpte_after_kib", kib_field("/proc/self/status", "VmPTE:", NULL, native));
		if (native) {
			printf(",\"input_blocks\":%ld", after.ru_inblock-before.ru_inblock);
			print_residency("resident_after", &v);
			puts("}");
			continue;
		}
		struct mapped_pages m = page_counts(&v, stride, offset, density, false, 0);
		uint64_t walks = 0, fallbacks = 0;
		if (dispatch && (read(walk, &walks, sizeof(walks)) != sizeof(walks) ||
		    read(ordinary, &fallbacks, sizeof(fallbacks)) != sizeof(fallbacks)))
			err(1, "filemap dispatch counts");
		printf(",\"present\":%zu,\"demand_present\":%zu,"
		       "\"compound_pages\":%zu,\"resident_after\":%zu,\"map_pages\":%" PRIu64
		       ",\"ordinary_file_fault\":%" PRIu64 "}\n",
		       m.present, m.demand, m.compound, resident(&v, NULL), walks, fallbacks);
	}
	free(order);
	for (unsigned i = 1; i < pool.count; i++)
		if (munmap(pool.lane[i].view.map, v.bytes)) err(1, "unmap reader");
	free(v.windows);
	free(v.demand);
	if (perf >= 0) close(perf);
	if (dispatch) { close(walk); close(ordinary); }
	if (munmap(v.map, v.bytes)) err(1, "unmap sparse file");
	if (next) goto next_pass;
	stop_pool();
	return 0;
}

/* Read the helper's VMA without faulting the fixture back in. A mincore
 * sample alone would say nothing about the helper's own page tables. */
static void report_held_mapping(const struct view *v)
{
	FILE *f = fopen("/proc/self/smaps", "r");
	if (!f) err(1, "helper smaps");
	char line[512];
	long rss = -1, clean = -1, dirty = -1;
	bool selected = false;
	while (fgets(line, sizeof(line), f)) {
		unsigned long lo, hi;
		if (sscanf(line, "%lx-%lx", &lo, &hi) == 2) {
			if (selected) break;
			selected = lo == (uintptr_t)v->map && hi - lo == v->bytes;
		} else if (selected) {
			if (sscanf(line, "Rss: %ld kB", &rss) == 1) continue;
			if (sscanf(line, "Shared_Clean: %ld kB", &clean) == 1) continue;
			if (sscanf(line, "Shared_Dirty: %ld kB", &dirty) == 1) break;
		}
	}
	fclose(f);
	if (rss < 0 || clean < 0 || dirty < 0) errx(1, "incomplete helper smaps");
	printf("{\"event\":\"held\",\"pid\":%d,\"rss_kib\":%ld,\"shared_kib\":%ld}\n",
	       getpid(), rss, clean + dirty);
}

static int hotset(const char *path, int advice, bool native, bool hold, size_t prefix_bytes)
{
	struct view v = open_view_prefix(path, page_size / sizeof(uint64_t), advice, prefix_bytes);
	size_t cached = resident(&v, NULL);
	if (hold && cached != v.pages) errx(1, "mapping helper requires an already warm file");
	uint64_t sum = 0;
	for (size_t i = 0; i < v.pages; i++) sum += *(volatile unsigned char *)(v.map+i*page_size);
	printf("{\"event\":\"ready\",\"inode\":%ju,\"pages\":%zu,\"resident\":%zu,\"checksum\":%" PRIu64,
	       (uintmax_t)v.inode, v.pages, cached, sum);
	if (hold) {
		if (prefix_bytes)
			printf(",\"device\":%ju", (uintmax_t)v.device);
		printf(",\"pid\":%d}\n", getpid());
		for (;;) {
			char cmd[32];
			action(cmd, sizeof(cmd));
			if (!strcmp(cmd, "quit")) break;
			if (strcmp(cmd, "snapshot")) errx(2, "expected snapshot or quit");
			report_held_mapping(&v);
		}
		return munmap(v.map, v.bytes) ? 1 : 0;
	}
	if (native) {
		printf(",\"folio_observation\":{");
		print_folio_fields(&v, 1, 0, 1, 0, NULL);
		putchar('}');
	} else {
		struct mapped_pages info = page_counts(&v, 1, 0, 1, false, 0);
		printf(",\"present\":%zu,\"compound_pages\":%zu", info.present, info.compound);
	}
	puts("}");
	size_t pos = 0, first = 0;
	uint64_t reads = 0, bins[64] = {0}, sample_ns = 0, samples = 0, sweep = 0, start = 0;
	struct rusage before = {0};
	struct pollfd input = { .fd = STDIN_FILENO, .events = POLLIN };
	bool started = false;
	for (;;) {
		int pending = poll(&input, 1, started ? 0 : -1);
		if (pending < 0) err(1, "poll");
		if (pending) {
			char cmd[32];
			action(cmd, sizeof(cmd));
			if (!strcmp(cmd, "quit")) break;
			if (!strcmp(cmd, "mark")) {
				started = true;
				reads = sum = sample_ns = samples = 0;
				memset(bins, 0, sizeof(bins));
				first = pos;
				if (getrusage(RUSAGE_THREAD, &before)) err(1, "getrusage");
				start = ns(CLOCK_MONOTONIC_RAW);
				puts("{\"event\":\"marked\"}");
			} else if (!strcmp(cmd, "report") && started) {
				struct rusage after;
				uint64_t elapsed = ns(CLOCK_MONOTONIC_RAW) - start;
				if (getrusage(RUSAGE_THREAD, &after)) err(1, "getrusage");
				printf("{\"event\":\"hot\",\"elapsed_ns\":%" PRIu64 ",\"reads\":%" PRIu64
				       ",\"checksum\":%" PRIu64 ",\"first_page\":%zu,\"samples\":%" PRIu64
				       ",\"sample_latency_ns_sum\":%" PRIu64 ",\"minor_faults\":%ld,\"major_faults\":%ld,"
				       "\"latency_log2_ns\":[", elapsed, reads, sum, first, samples, sample_ns,
				       after.ru_minflt-before.ru_minflt, after.ru_majflt-before.ru_majflt);
				for (int i = 0; i < 64; i++) printf("%s%" PRIu64, i ? "," : "", bins[i]);
				puts("]}");
			} else errx(2, "unknown hotset command: %s", cmd);
		}
		for (unsigned i = 0; i < 1024; i++) {
			volatile unsigned char *address = v.map + pos * page_size;
			// Shift the timed position each sweep so every page can enter the sample.
			if ((pos & 255) == (sweep & 255)) {
				uint64_t begin = ns(CLOCK_MONOTONIC_RAW);
				sum += *address;
				uint64_t elapsed = ns(CLOCK_MONOTONIC_RAW) - begin;
				bins[elapsed ? 63 - __builtin_clzll(elapsed) : 0]++;
				sample_ns += elapsed;
				samples++;
			} else sum += *address;
			if (++pos == v.pages) { pos = 0; sweep++; }
		}
		reads += 1024;
	}
	return munmap(v.map, v.bytes) ? 1 : 0;
}

static int pressure(const char *arg)
{
	size_t bytes = number(arg);
	if (!bytes || bytes % page_size) errx(2, "pressure bytes must be page-aligned");
	unsigned char *map = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (map == MAP_FAILED || madvise(map, bytes, MADV_NOHUGEPAGE)) err(1, "anonymous mapping");
	size_t touched = 0;
	puts("{\"event\":\"ready\"}");
	for (;;) {
		char cmd[64];
		action(cmd, sizeof(cmd));
		if (!strcmp(cmd, "quit")) break;
		if (strncmp(cmd, "touch ", 6)) errx(2, "expected touch BYTES");
		size_t target = number(cmd + 6);
		if (!target || target < touched || target > bytes || target % page_size) errx(2, "invalid pressure target");
		for (; touched < target; touched += page_size) *(volatile unsigned char *)(map + touched) = 1;
		struct view v = { .map = map, .pages = touched/page_size, .bytes = touched };
		printf("{\"event\":\"pressure\",\"bytes\":%zu,\"resident\":%zu}\n", touched, resident(&v, NULL));
	}
	return munmap(map, bytes) ? 1 : 0;
}

int main(int argc, char **argv)
{
	setvbuf(stdout, NULL, _IOLBF, 0);
	if (argc > 1 && (!strcmp(argv[1], "run") || !strncmp(argv[1], "--", 2))) {
		int first = !strcmp(argv[1], "run") ? 2 : 1;
		const char *anomaly = "sparse_access";
		const char *name = "fixed_stride";
		if (first < argc && (!strcmp(argv[first], "tile_column") || !strcmp(argv[first], "normal") || !strcmp(argv[first], "normal_tile_column"))) {
			anomaly = "normal";
			name = "tile_column";
			first++;
		} else if (first < argc && !strcmp(argv[first], "redundant_scanning")) {
			anomaly = argv[first++];
			name = "single_hole";
		} else if (first < argc && !strcmp(argv[first], "interactions")) {
			anomaly = argv[first++];
			name = "clustered_mixed_alignment";
		} else if (first < argc && !strcmp(argv[first], "misaligned_window")) {
			anomaly = argv[first++];
			name = "forward";
		} else if (first < argc && (!strcmp(argv[first], "dense_access") || !strcmp(argv[first], "sparse_access"))) {
			anomaly = argv[first++];
			name = !strcmp(anomaly, "dense_access") ? "forward" : "fixed_stride";
		}
		if (first < argc && argv[first][0] != '-') name = argv[first++];
		if (argc > first && !strcmp(argv[first], "--help"))
			puts("Usage: mmap_workload run [sparse_access|dense_access|interactions|misaligned_window|redundant_scanning|normal] [CASE] [OPTIONS]");
		run_catalog_case(argc, argv, first, "do_fault_around", anomaly, name);
	}
	long page = sysconf(_SC_PAGESIZE);
	if (page <= 0) errx(1, "cannot determine base page size");
	page_size = (size_t)page;
	if (prctl(PR_SET_PDEATHSIG, SIGTERM)) err(1, "parent death signal");
	int advice = MADV_RANDOM;
	if (argc >= 4 && !strcmp(argv[argc-2], "--advice")) {
		const char *value = argv[argc-1];
		if (!strcmp(value, "normal")) advice = MADV_NORMAL;
		else if (strcmp(value, "random")) errx(2, "unknown mapping advice: %s", value);
		argc -= 2;
	}
	if (argc > 1 && !strcmp(argv[1], "sparse")) return sparse(argc, argv, advice);
	if (argc == 4 && !strcmp(argv[1], "hotset") && !strcmp(argv[3], "--hold"))
		return hotset(argv[2], advice, false, true, 0);
	if (argc == 5 && !strcmp(argv[1], "hotset") && !strcmp(argv[3], "--hold-prefix")) {
		uint64_t bytes = number(argv[4]);
		if (!bytes || bytes > SIZE_MAX || bytes % page_size)
			errx(2, "expected positive page-aligned helper prefix bytes");
		return hotset(argv[2], advice, false, true, (size_t)bytes);
	}
	if ((argc == 3 || (argc == 4 && !strcmp(argv[3], "--native"))) && !strcmp(argv[1], "hotset"))
		return hotset(argv[2], advice, argc == 4, false, 0);
	if (argc == 3 && !strcmp(argv[1], "pressure")) return pressure(argv[2]);
	errx(2, "expected run [--config FILE] [OPTIONS], sparse FILE ..., hotset FILE or pressure BYTES");
}
