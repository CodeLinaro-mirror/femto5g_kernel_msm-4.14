// SPDX-License-Identifier: GPL-2.0
/*
 * Verify the P3S GUP contract:
 *  - Public get_user_pages*() and pin_user_pages*() serve native 16KB windows
 *    (with one reference or pin per 16KB window) when all four 4KB slices map
 *    slices 0..3 of a single 16KB page, prefaulting untouched writable windows
 *    so they pack, and return -EFAULT otherwise.
 *  - p3s_get_user_slice_page[_locked]() serves single slices across both
 *    4KB and native 16KB processes; p3s_get_user_slice_pages() serves 4KB
 *    compatibility ranges across arbitrary slice boundaries.
 *  - In-kernel single-page callers (/proc/self/mem, shared futex, mempolicy)
 *    keep working on isolated or unpacked 4KB slices.
 */
#define _GNU_SOURCE

#include <errno.h>
#include <fcntl.h>
#include <linux/futex.h>
#include <linux/memfd.h>
#include <linux/mempolicy.h>
#include <linux/userfaultfd.h>
#include <stdint.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#define P3S_HARNESS_NATIVE_CONTROL 1
#include "p3s_test.h"
#include "p3s_harness.h"
#include "gup_contract_p3s.h"

#define GUP_PIN_BIAS 1024

static uint32_t fnv_hash(const unsigned char *buf, size_t len)
{
	uint32_t h = 2166136261U;
	size_t i;

	for (i = 0; i < len; i++) {
		h ^= buf[i];
		h *= 16777619U;
	}

	return h;
}

static void fill_pattern(unsigned char *buf, size_t len, unsigned char seed)
{
	size_t i;

	for (i = 0; i < len; i++)
		buf[i] = (unsigned char)((i * 29U + (i >> 12) * 53U + seed) & 0xff);
}

static bool is_pin_api(unsigned int api)
{
	return api >= GUP_CONTRACT_PIN;
}

static int invoke_classic(int fd, const void *addr, uint64_t nr_pages,
			  unsigned int api, unsigned int flags,
			  struct gup_contract_classic_args *out)
{
	*out = (struct gup_contract_classic_args){
		.address = (uintptr_t)addr,
		.nr_pages = nr_pages,
		.api = api,
		.flags = flags,
	};

	return ioctl(fd, GUP_CONTRACT_CLASSIC_IOCTL, out);
}

static int invoke_slice(int fd, const void *addr, size_t maxsize,
			unsigned int maxpages, unsigned int flags,
			struct gup_contract_slice_args *out)
{
	*out = (struct gup_contract_slice_args){
		.address = (uintptr_t)addr,
		.maxsize = maxsize,
		.maxpages = maxpages,
		.flags = flags,
	};

	return ioctl(fd, GUP_CONTRACT_SLICE_IOCTL, out);
}

static int invoke_page(int fd, const void *addr, unsigned int flags,
		       struct gup_contract_page_args *out)
{
	*out = (struct gup_contract_page_args){
		.address = (uintptr_t)addr,
		.flags = flags,
	};

	return ioctl(fd, GUP_CONTRACT_PAGE_IOCTL, out);
}

static void assert_window_packed_pfns(struct __test_metadata *_metadata,
				      const unsigned char *win)
{
	uint64_t pfn[P3S_SLICES];
	unsigned int i;

	for (i = 0; i < P3S_SLICES; i++) {
		ASSERT_TRUE(p3s_pfn(win + i * PROCESS_PAGE_SIZE, &pfn[i]));
		if (i)
			ASSERT_EQ(pfn[0], pfn[i]);
	}
}

/*
 * Force a 16KB anonymous window in a 4KB process to span two distinct folios
 * by faulting slices 2..3 while slices 0..1 sit in a read-only neighbour VMA.
 */
static unsigned char *map_split_anon_window(struct __test_metadata *_metadata,
					    unsigned char **reservation)
{
	unsigned char *win = map_aligned(NATIVE_PAGE_SIZE, reservation);
	const size_t half = NATIVE_PAGE_SIZE / 2;
	uint64_t pfn[P3S_SLICES];
	unsigned int i;

	if (win == MAP_FAILED)
		return MAP_FAILED;

	madvise(win, NATIVE_PAGE_SIZE, MADV_NOHUGEPAGE);
	fill_pattern(win, half, 0x10);
	if (mprotect(win, half, PROT_READ))
		goto err;
	fill_pattern(win + half, half, 0x80);
	if (mprotect(win, half, PROT_READ | PROT_WRITE))
		goto err;

	for (i = 0; i < P3S_SLICES; i++) {
		if (!p3s_pfn(win + i * PROCESS_PAGE_SIZE, &pfn[i]))
			goto err;
	}
	EXPECT_EQ(pfn[0], pfn[1]);
	EXPECT_EQ(pfn[2], pfn[3]);
	EXPECT_NE(pfn[0], pfn[2]);
	if (pfn[0] != pfn[1] || pfn[2] != pfn[3] || pfn[0] == pfn[2])
		goto err;

	return win;

err:
	munmap(*reservation, 2 * NATIVE_PAGE_SIZE);
	return MAP_FAILED;
}

TEST(classic_packed_apis)
{
	struct gup_contract_classic_args r;
	unsigned char *res = NULL, *win;
	unsigned int api;
	uint32_t expect;
	int fd;

	fd = p3s_open_fixture("/dev/" GUP_CONTRACT_P3S_DEVICE_NAME, O_RDWR);
	if (fd < 0 && p3s_fixture_unavailable(errno))
		SKIP(return, "gup_contract fixture unavailable");
	ASSERT_GE(fd, 0);

	win = map_aligned(NATIVE_PAGE_SIZE, &res);
	ASSERT_NE(win, MAP_FAILED);
	madvise(res, 2 * NATIVE_PAGE_SIZE, MADV_NOHUGEPAGE);
	fill_pattern(win, NATIVE_PAGE_SIZE, 0x37);
	expect = fnv_hash(win, NATIVE_PAGE_SIZE);

	for (api = 0; api < GUP_CONTRACT_API_COUNT; api++) {
		ASSERT_EQ(0, invoke_classic(fd, win, 1, api,
					    GUP_CONTRACT_F_WRITE, &r));
		if (api == GUP_CONTRACT_GET_FAST_ONLY) {
			ASSERT_EQ(p3s_is_4kb_process() ? 0 : 1, r.result);
			continue;
		}
		ASSERT_EQ(1, r.result);
		ASSERT_EQ(expect, r.checksum);
		ASSERT_EQ(is_pin_api(api) ? GUP_PIN_BIAS : 1, r.ref_delta);
	}

	/* Long-term pin succeeds with one pin on the packed 16KB window. */
	ASSERT_EQ(0, invoke_classic(fd, win, 1, GUP_CONTRACT_PIN,
				    GUP_CONTRACT_F_WRITE |
				    GUP_CONTRACT_F_LONGTERM, &r));
	ASSERT_EQ(1, r.result);
	ASSERT_EQ(expect, r.checksum);
	ASSERT_EQ(GUP_PIN_BIAS, r.ref_delta);

	/* Unaligned start rounds down to the containing 16KB window. */
	ASSERT_EQ(0, invoke_classic(fd, win + PROCESS_PAGE_SIZE, 1,
				    GUP_CONTRACT_GET, GUP_CONTRACT_F_WRITE, &r));
	ASSERT_EQ(1, r.result);
	ASSERT_EQ(expect, r.checksum);
	ASSERT_EQ(0, invoke_classic(fd, win + PROCESS_PAGE_SIZE, 1,
				    GUP_CONTRACT_PIN_FAST, GUP_CONTRACT_F_WRITE,
				    &r));
	ASSERT_EQ(1, r.result);
	ASSERT_EQ(expect, r.checksum);
	munmap(res, 2 * NATIVE_PAGE_SIZE);

	/* Multi-window nr_pages = 2 succeeds across a packed 32KB range. */
	win = map_aligned(2 * NATIVE_PAGE_SIZE, &res);
	ASSERT_NE(win, MAP_FAILED);
	madvise(res, 3 * NATIVE_PAGE_SIZE, MADV_NOHUGEPAGE);
	fill_pattern(win, 2 * NATIVE_PAGE_SIZE, 0x4b);
	expect = fnv_hash(win, 2 * NATIVE_PAGE_SIZE);
	ASSERT_EQ(0, invoke_classic(fd, win, 2, GUP_CONTRACT_PIN,
				    GUP_CONTRACT_F_WRITE, &r));
	ASSERT_EQ(2, r.result);
	ASSERT_EQ(expect, r.checksum);
	ASSERT_EQ(GUP_PIN_BIAS, r.ref_delta);
	munmap(res, 3 * NATIVE_PAGE_SIZE);

	close(fd);
}

TEST(classic_nowait_uffd)
{
	struct uffdio_api uapi = { .api = UFFD_API };
	struct gup_contract_classic_args r;
	unsigned char *res = NULL, *win, *missing;
	int fd, uffd;

	fd = p3s_open_fixture("/dev/" GUP_CONTRACT_P3S_DEVICE_NAME, O_RDWR);
	if (fd < 0 && p3s_fixture_unavailable(errno))
		SKIP(return, "gup_contract fixture unavailable");
	ASSERT_GE(fd, 0);

	uffd = syscall(__NR_userfaultfd, O_CLOEXEC | O_NONBLOCK);
	if (uffd < 0 && (errno == EPERM || errno == ENOSYS)) {
		close(fd);
		SKIP(return, "kernel-fault userfaultfd unavailable");
	}
	ASSERT_GE(uffd, 0);
	ASSERT_EQ(0, ioctl(uffd, UFFDIO_API, &uapi));

	win = map_aligned(2 * NATIVE_PAGE_SIZE, &res);
	ASSERT_NE(win, MAP_FAILED);
	ASSERT_EQ(0, invoke_classic(fd, win, 1, GUP_CONTRACT_PIN,
				    GUP_CONTRACT_F_WRITE |
				    GUP_CONTRACT_F_NOWAIT, &r));
	ASSERT_EQ(1, r.result);

	missing = win + NATIVE_PAGE_SIZE;
	ASSERT_EQ(0, uffd_register(uffd, missing, NATIVE_PAGE_SIZE,
				   true, false, false));

	ASSERT_EQ(0, invoke_classic(fd, missing, 1, GUP_CONTRACT_GET,
				    GUP_CONTRACT_F_NOWAIT, &r));
	ASSERT_EQ(0, r.result);
	ASSERT_EQ(0, invoke_classic(fd, missing, 1, GUP_CONTRACT_PIN_UNLOCKED,
				    GUP_CONTRACT_F_WRITE |
				    GUP_CONTRACT_F_NOWAIT, &r));
	ASSERT_EQ(0, r.result);

	fill_pattern(win, NATIVE_PAGE_SIZE, 0x61);
	ASSERT_EQ(0, invoke_classic(fd, win, 2, GUP_CONTRACT_PIN,
				    GUP_CONTRACT_F_WRITE |
				    GUP_CONTRACT_F_NOWAIT, &r));
	ASSERT_EQ(1, r.result);
	ASSERT_EQ(fnv_hash(win, NATIVE_PAGE_SIZE), r.checksum);
	ASSERT_EQ(0, uffd_unregister(uffd, missing, NATIVE_PAGE_SIZE));

	if (p3s_is_4kb_process()) {
		unsigned char *last = missing + 3 * PROCESS_PAGE_SIZE;

		fill_pattern(missing, 3 * PROCESS_PAGE_SIZE, 0x71);
		ASSERT_EQ(0, uffd_register(uffd, last, PROCESS_PAGE_SIZE,
					   true, false, false));
		ASSERT_EQ(0, invoke_classic(fd, missing, 1, GUP_CONTRACT_GET,
					    GUP_CONTRACT_F_NOWAIT, &r));
		ASSERT_EQ(0, r.result);
		ASSERT_EQ(0, invoke_classic(fd, missing, 1,
					    GUP_CONTRACT_PIN_UNLOCKED,
					    GUP_CONTRACT_F_WRITE |
					    GUP_CONTRACT_F_NOWAIT, &r));
		ASSERT_EQ(0, r.result);
		ASSERT_EQ(0, uffd_unregister(uffd, last, PROCESS_PAGE_SIZE));

		/* Unmapped slice 3 must return -EFAULT, not 0, under NOWAIT. */
		ASSERT_EQ(0, munmap(last, PROCESS_PAGE_SIZE));
		ASSERT_EQ(0, invoke_classic(fd, missing, 1, GUP_CONTRACT_GET,
					    GUP_CONTRACT_F_NOWAIT, &r));
		ASSERT_EQ(-EFAULT, r.result);
		ASSERT_EQ(0, invoke_classic(fd, missing, 1, GUP_CONTRACT_PIN,
					    GUP_CONTRACT_F_WRITE |
					    GUP_CONTRACT_F_NOWAIT, &r));
		ASSERT_EQ(-EFAULT, r.result);
	}

	close(uffd);
	munmap(res, 3 * NATIVE_PAGE_SIZE);
	close(fd);
}

TEST(classic_nopages)
{
	struct gup_contract_classic_args r;
	unsigned char *res = NULL, *win;
	int fd;

	fd = p3s_open_fixture("/dev/" GUP_CONTRACT_P3S_DEVICE_NAME, O_RDWR);
	if (fd < 0 && p3s_fixture_unavailable(errno))
		SKIP(return, "gup_contract fixture unavailable");
	ASSERT_GE(fd, 0);

	/* pages == NULL faults and packs an untouched writable window. */
	win = map_aligned(NATIVE_PAGE_SIZE, &res);
	ASSERT_NE(win, MAP_FAILED);
	madvise(res, 2 * NATIVE_PAGE_SIZE, MADV_NOHUGEPAGE);
	ASSERT_EQ(0, invoke_classic(fd, win, 1, GUP_CONTRACT_GET_UNLOCKED,
				    GUP_CONTRACT_F_WRITE |
				    GUP_CONTRACT_F_NOPAGES, &r));
	ASSERT_EQ(1, r.result);
	assert_window_packed_pfns(_metadata, win);
	ASSERT_EQ(0, invoke_classic(fd, win, 1, GUP_CONTRACT_PIN,
				    GUP_CONTRACT_F_WRITE |
				    GUP_CONTRACT_F_NOFAULT, &r));
	ASSERT_EQ(1, r.result);
	ASSERT_EQ(GUP_PIN_BIAS, r.ref_delta);
	munmap(res, 2 * NATIVE_PAGE_SIZE);

	if (p3s_is_4kb_process()) {
		win = map_split_anon_window(_metadata, &res);
		ASSERT_NE(win, MAP_FAILED);
		ASSERT_EQ(0, invoke_classic(fd, win, 1, GUP_CONTRACT_GET,
					    GUP_CONTRACT_F_WRITE |
					    GUP_CONTRACT_F_NOPAGES, &r));
		ASSERT_EQ(-EFAULT, r.result);
		ASSERT_EQ(0, invoke_classic(fd, win, 1,
					    GUP_CONTRACT_GET_UNLOCKED,
					    GUP_CONTRACT_F_NOPAGES, &r));
		ASSERT_EQ(-EFAULT, r.result);
		munmap(res, 2 * NATIVE_PAGE_SIZE);
	}

	close(fd);
}

TEST(classic_untouched_and_file_congruent_pass)
{
	struct gup_contract_classic_args r;
	unsigned char *res = NULL, *win;
	uint32_t expect;
	int fd, memfd;

	fd = p3s_open_fixture("/dev/" GUP_CONTRACT_P3S_DEVICE_NAME, O_RDWR);
	if (fd < 0 && p3s_fixture_unavailable(errno))
		SKIP(return, "gup_contract fixture unavailable");
	ASSERT_GE(fd, 0);

	/* Untouched window fails FOLL_NOFAULT, but packs under write GUP. */
	win = map_aligned(NATIVE_PAGE_SIZE, &res);
	ASSERT_NE(win, MAP_FAILED);
	ASSERT_EQ(0, invoke_classic(fd, win, 1, GUP_CONTRACT_GET,
				    GUP_CONTRACT_F_WRITE |
				    GUP_CONTRACT_F_NOFAULT, &r));
	ASSERT_EQ(-EFAULT, r.result);
	ASSERT_EQ(0, invoke_classic(fd, win, 1, GUP_CONTRACT_PIN_FAST,
				    GUP_CONTRACT_F_WRITE |
				    GUP_CONTRACT_F_LONGTERM, &r));
	ASSERT_EQ(1, r.result);
	assert_window_packed_pfns(_metadata, win);
	munmap(res, 2 * NATIVE_PAGE_SIZE);

	/* Zero-page-populated anonymous window also packs on write GUP. */
	win = map_aligned(NATIVE_PAGE_SIZE, &res);
	ASSERT_NE(win, MAP_FAILED);
	ASSERT_EQ(0, win[0] + win[PROCESS_PAGE_SIZE]);
	ASSERT_EQ(0, invoke_classic(fd, win, 1, GUP_CONTRACT_GET_FAST,
				    GUP_CONTRACT_F_WRITE, &r));
	ASSERT_EQ(1, r.result);
	assert_window_packed_pfns(_metadata, win);
	munmap(res, 2 * NATIVE_PAGE_SIZE);

	/* Congruent shared and private file mappings at offset 0 pass. */
	memfd = memfd_create("gup-congruent", MFD_CLOEXEC);
	ASSERT_GE(memfd, 0);
	ASSERT_EQ(0, ftruncate(memfd, 2 * NATIVE_PAGE_SIZE));

	win = map_aligned_prot(NATIVE_PAGE_SIZE, PROT_NONE, &res);
	ASSERT_NE(win, MAP_FAILED);
	ASSERT_EQ(win, mmap(win, NATIVE_PAGE_SIZE, PROT_READ | PROT_WRITE,
			    MAP_SHARED | MAP_FIXED, memfd, 0));
	fill_pattern(win, NATIVE_PAGE_SIZE, 0x55);
	expect = fnv_hash(win, NATIVE_PAGE_SIZE);
	ASSERT_EQ(0, invoke_classic(fd, win, 1, GUP_CONTRACT_PIN,
				    GUP_CONTRACT_F_WRITE, &r));
	ASSERT_EQ(1, r.result);
	ASSERT_EQ(expect, r.checksum);
	assert_window_packed_pfns(_metadata, win);

	ASSERT_EQ(win, mmap(win, NATIVE_PAGE_SIZE, PROT_READ | PROT_WRITE,
			    MAP_PRIVATE | MAP_FIXED, memfd, 0));
	ASSERT_EQ(0, invoke_classic(fd, win, 1, GUP_CONTRACT_PIN,
				    GUP_CONTRACT_F_WRITE, &r));
	ASSERT_EQ(1, r.result);
	ASSERT_EQ(expect, r.checksum);
	assert_window_packed_pfns(_metadata, win);

	munmap(res, 2 * NATIVE_PAGE_SIZE);
	close(memfd);
	close(fd);
}

TEST(classic_rejects_bad_4kb_shapes)
{
	struct gup_contract_classic_args r;
	unsigned char *res = NULL, *win;
	unsigned int api;
	int fd, memfd;

	if (!p3s_is_4kb_process())
		SKIP(return, "4KB-only negative shape checks");

	fd = p3s_open_fixture("/dev/" GUP_CONTRACT_P3S_DEVICE_NAME, O_RDWR);
	if (fd < 0 && p3s_fixture_unavailable(errno))
		SKIP(return, "gup_contract fixture unavailable");
	ASSERT_GE(fd, 0);

	/* 1. Split-folio 16KB anonymous window is rejected by classic APIs. */
	win = map_split_anon_window(_metadata, &res);
	ASSERT_NE(win, MAP_FAILED);
	for (api = 0; api < GUP_CONTRACT_API_COUNT; api++) {
		if (api == GUP_CONTRACT_GET_FAST_ONLY)
			continue;
		ASSERT_EQ(0, invoke_classic(fd, win, 1, api,
					    GUP_CONTRACT_F_WRITE, &r));
		ASSERT_EQ(-EFAULT, r.result);
	}
	ASSERT_EQ(0, invoke_classic(fd, win + PROCESS_PAGE_SIZE, 1,
				    GUP_CONTRACT_GET, GUP_CONTRACT_F_WRITE, &r));
	ASSERT_EQ(-EFAULT, r.result);
	ASSERT_EQ(0, invoke_classic(fd, win + PROCESS_PAGE_SIZE, 1,
				    GUP_CONTRACT_PIN_FAST, GUP_CONTRACT_F_WRITE,
				    &r));
	ASSERT_EQ(-EFAULT, r.result);
	munmap(res, 2 * NATIVE_PAGE_SIZE);

	/* 2. Partial window fails (with or without pages); 2-window stops at 1. */
	win = map_aligned(2 * NATIVE_PAGE_SIZE, &res);
	ASSERT_NE(win, MAP_FAILED);
	fill_pattern(win, 2 * NATIVE_PAGE_SIZE, 0x21);
	ASSERT_EQ(0, munmap(win + 2 * NATIVE_PAGE_SIZE - PROCESS_PAGE_SIZE,
			    PROCESS_PAGE_SIZE));
	ASSERT_EQ(0, invoke_classic(fd, win + NATIVE_PAGE_SIZE, 1,
				    GUP_CONTRACT_PIN_FAST,
				    GUP_CONTRACT_F_WRITE, &r));
	ASSERT_EQ(-EFAULT, r.result);
	ASSERT_EQ(0, invoke_classic(fd, win + NATIVE_PAGE_SIZE, 1,
				    GUP_CONTRACT_GET, GUP_CONTRACT_F_NOPAGES, &r));
	ASSERT_EQ(-EFAULT, r.result);
	ASSERT_EQ(0, invoke_classic(fd, win, 2, GUP_CONTRACT_PIN_FAST,
				    GUP_CONTRACT_F_WRITE, &r));
	ASSERT_EQ(1, r.result);
	ASSERT_EQ(fnv_hash(win, NATIVE_PAGE_SIZE), r.checksum);
	munmap(res, 3 * NATIVE_PAGE_SIZE);

	/* 3. Non-congruent MAP_FIXED file mapping fails. */
	memfd = memfd_create("gup-noncongruent", MFD_CLOEXEC);
	ASSERT_GE(memfd, 0);
	ASSERT_EQ(0, ftruncate(memfd, 2 * NATIVE_PAGE_SIZE));
	win = map_aligned_prot(NATIVE_PAGE_SIZE, PROT_NONE, &res);
	ASSERT_NE(win, MAP_FAILED);
	ASSERT_EQ(win, mmap(win, NATIVE_PAGE_SIZE, PROT_READ | PROT_WRITE,
			    MAP_SHARED | MAP_FIXED, memfd, PROCESS_PAGE_SIZE));
	fill_pattern(win, NATIVE_PAGE_SIZE, 0x99);
	ASSERT_EQ(0, invoke_classic(fd, win, 1, GUP_CONTRACT_GET, 0, &r));
	ASSERT_EQ(-EFAULT, r.result);
	ASSERT_EQ(0, invoke_classic(fd, win, 1, GUP_CONTRACT_GET,
				    GUP_CONTRACT_F_NOPAGES, &r));
	ASSERT_EQ(-EFAULT, r.result);
	ASSERT_EQ(0, invoke_classic(fd, win, 1, GUP_CONTRACT_PIN_FAST,
				    GUP_CONTRACT_F_WRITE, &r));
	ASSERT_EQ(-EFAULT, r.result);

	munmap(res, 2 * NATIVE_PAGE_SIZE);
	close(memfd);
	close(fd);
}

TEST(slice_page_and_4kb_range_apis)
{
	size_t pg = getpagesize();
	unsigned char *res = NULL, *guard, *slot, *win;
	struct gup_contract_page_args p;
	unsigned int mode;
	int fd, memfd;

	fd = p3s_open_fixture("/dev/" GUP_CONTRACT_P3S_DEVICE_NAME, O_RDWR);
	if (fd < 0 && p3s_fixture_unavailable(errno))
		SKIP(return, "gup_contract fixture unavailable");
	ASSERT_GE(fd, 0);

	/* Single-page slice APIs work on isolated mappings in both geometries. */
	memfd = memfd_create("gup-slice", MFD_CLOEXEC);
	ASSERT_GE(memfd, 0);
	ASSERT_EQ(0, ftruncate(memfd, 2 * NATIVE_PAGE_SIZE));

	guard = map_aligned_prot(2 * NATIVE_PAGE_SIZE, PROT_NONE, &res);
	ASSERT_NE(guard, MAP_FAILED);
	slot = guard + pg;
	ASSERT_EQ(slot, mmap(slot, pg, PROT_READ | PROT_WRITE,
			     MAP_SHARED | MAP_FIXED, memfd,
			     p3s_is_4kb_process() ? 2 * PROCESS_PAGE_SIZE : 0));
	fill_pattern(slot, pg, 0x73);

	ASSERT_EQ(0, invoke_page(fd, slot, GUP_CONTRACT_F_WRITE, &p));
	ASSERT_EQ(1, p.result);
	ASSERT_EQ(p3s_is_4kb_process() ? 2U * PROCESS_PAGE_SIZE : 0U,
		  p.slice_off);
	ASSERT_EQ(fnv_hash(slot, pg), p.checksum);

	ASSERT_EQ(0, invoke_page(fd, slot,
				 GUP_CONTRACT_F_LOCKED | GUP_CONTRACT_F_WRITE,
				 &p));
	ASSERT_EQ(1, p.result);
	ASSERT_EQ(p3s_is_4kb_process() ? 2U * PROCESS_PAGE_SIZE : 0U,
		  p.slice_off);
	ASSERT_EQ(fnv_hash(slot, pg), p.checksum);
	munmap(res, 3 * NATIVE_PAGE_SIZE);

	if (!p3s_is_4kb_process()) {
		close(memfd);
		close(fd);
		return;
	}

	/* 4KB slice-range API covers non-congruent file offsets with get/pin. */
	win = map_aligned_prot(NATIVE_PAGE_SIZE, PROT_NONE, &res);
	ASSERT_NE(win, MAP_FAILED);
	ASSERT_EQ(win, mmap(win, NATIVE_PAGE_SIZE, PROT_READ | PROT_WRITE,
			    MAP_SHARED | MAP_FIXED, memfd, PROCESS_PAGE_SIZE));
	fill_pattern(win, NATIVE_PAGE_SIZE, 0x42);

	for (mode = 0; mode < 2; mode++) {
		unsigned int flags = GUP_CONTRACT_F_WRITE;
		struct gup_contract_slice_args s;
		size_t sub = 37;
		size_t len = NATIVE_PAGE_SIZE - 109;

		if (mode)
			flags |= GUP_CONTRACT_F_PIN | GUP_CONTRACT_F_LONGTERM;

		ASSERT_EQ(0, invoke_slice(fd, win + sub, len, 4, flags, &s));
		ASSERT_EQ((int64_t)len, s.result);
		ASSERT_EQ(PROCESS_PAGE_SIZE + sub, s.offset0);
		ASSERT_EQ(2U, s.nr_host_pages);
		ASSERT_EQ(fnv_hash(win + sub, len), s.checksum);

		ASSERT_EQ(-1, invoke_slice(fd, win + sub, 0, 4, flags, &s));
		ASSERT_EQ(EINVAL, errno);
	}
	munmap(res, 2 * NATIVE_PAGE_SIZE);
	close(memfd);

	/* Split-folio 4KB window: single-page and slice-range APIs handle both halves. */
	{
		struct gup_contract_slice_args s1, s2;
		const size_t half = NATIVE_PAGE_SIZE / 2;

		win = map_split_anon_window(_metadata, &res);
		ASSERT_NE(win, MAP_FAILED);

		ASSERT_EQ(0, invoke_page(fd, win + half, 0, &p));
		ASSERT_EQ(1, p.result);
		ASSERT_EQ(half, p.slice_off);
		ASSERT_EQ(fnv_hash(win + half, pg), p.checksum);

		ASSERT_EQ(0, invoke_slice(fd, win, NATIVE_PAGE_SIZE, 4,
					  GUP_CONTRACT_F_PIN, &s1));
		ASSERT_EQ((int64_t)half, s1.result);
		ASSERT_EQ(1U, s1.nr_host_pages);
		ASSERT_EQ(fnv_hash(win, half), s1.checksum);

		ASSERT_EQ(0, invoke_slice(fd, win + half, half, 4,
					  GUP_CONTRACT_F_PIN, &s2));
		ASSERT_EQ((int64_t)half, s2.result);
		ASSERT_EQ(half, s2.offset0);
		ASSERT_EQ(1U, s2.nr_host_pages);
		ASSERT_EQ(fnv_hash(win + half, half), s2.checksum);
		munmap(res, 2 * NATIVE_PAGE_SIZE);
	}

	close(fd);
}

TEST(in_kernel_single_page_callers)
{
	size_t pg = getpagesize();
	unsigned char *res = NULL, *guard, *slot;
	uint32_t *futex_word;
	int mem_fd, memfd, mode = -1;
	unsigned char buf[16];
	pid_t child;
	int status;

	/* Place a single process-page mapping surrounded by PROT_NONE guards. */
	guard = map_aligned_prot(2 * NATIVE_PAGE_SIZE, PROT_NONE, &res);
	ASSERT_NE(guard, MAP_FAILED);

	memfd = memfd_create("gup-callers", MFD_CLOEXEC);
	ASSERT_GE(memfd, 0);
	ASSERT_EQ(0, ftruncate(memfd, 2 * NATIVE_PAGE_SIZE));

	slot = guard + pg;
	ASSERT_EQ(slot, mmap(slot, pg, PROT_READ | PROT_WRITE,
			     MAP_SHARED | MAP_FIXED, memfd,
			     p3s_is_4kb_process() ? 2 * PROCESS_PAGE_SIZE : 0));
	memset(slot, 0x5a, pg);

	/* 1. /proc/self/mem (__access_remote_vm -> get_user_page_vma_remote) */
	mem_fd = open("/proc/self/mem", O_RDWR | O_CLOEXEC);
	ASSERT_GE(mem_fd, 0);
	ASSERT_EQ((ssize_t)sizeof(buf),
		  pread(mem_fd, buf, sizeof(buf), (off_t)(uintptr_t)(slot + 64)));
	ASSERT_EQ(0x5a, buf[0]);
	memset(buf, 0xa5, sizeof(buf));
	ASSERT_EQ((ssize_t)sizeof(buf),
		  pwrite(mem_fd, buf, sizeof(buf), (off_t)(uintptr_t)(slot + 64)));
	ASSERT_EQ(0xa5, slot[64]);
	close(mem_fd);

	/* 2. get_mempolicy MPOL_F_NODE | MPOL_F_ADDR (lookup_node) */
	if (syscall(__NR_get_mempolicy, &mode, NULL, 0,
		    (unsigned long)slot, MPOL_F_NODE | MPOL_F_ADDR) == 0) {
		ASSERT_GE(mode, 0);
	} else {
		ASSERT_NE(EFAULT, errno);
	}

	/* 3. Shared futex (get_futex_key) on the isolated non-congruent slice */
	futex_word = (uint32_t *)(slot + 128);
	__atomic_store_n(futex_word, 1, __ATOMIC_SEQ_CST);
	child = fork();
	ASSERT_GE(child, 0);
	if (child == 0) {
		struct timespec ts = { .tv_sec = 5 };
		long rc = syscall(__NR_futex, futex_word, FUTEX_WAIT, 1,
				  &ts, NULL, 0);

		_exit((rc == 0 || errno == EAGAIN) ? 0 : 1);
	}
	usleep(20000);
	__atomic_store_n(futex_word, 2, __ATOMIC_SEQ_CST);
	ASSERT_GE(syscall(__NR_futex, futex_word, FUTEX_WAKE, 1, NULL, NULL, 0), 0);
	ASSERT_EQ(child, waitpid(child, &status, 0));
	ASSERT_TRUE(WIFEXITED(status) && WEXITSTATUS(status) == 0);

	close(memfd);
	munmap(res, 3 * NATIVE_PAGE_SIZE);
}

P3S_HARNESS_4KB_MAIN
