/* SPDX-License-Identifier: GPL-2.0 */
#ifndef __SELFTEST_MM_GUP_CONTRACT_P3S_H
#define __SELFTEST_MM_GUP_CONTRACT_P3S_H

#include <linux/ioctl.h>
#include <linux/types.h>

#define GUP_CONTRACT_P3S_DEVICE_NAME "gup_contract_p3s"

enum gup_contract_api {
	GUP_CONTRACT_GET = 0,
	GUP_CONTRACT_GET_REMOTE,
	GUP_CONTRACT_GET_UNLOCKED,
	GUP_CONTRACT_GET_FAST,
	GUP_CONTRACT_GET_FAST_ONLY,
	GUP_CONTRACT_PIN,
	GUP_CONTRACT_PIN_REMOTE,
	GUP_CONTRACT_PIN_UNLOCKED,
	GUP_CONTRACT_PIN_FAST,
	GUP_CONTRACT_API_COUNT,
};

#define GUP_CONTRACT_F_WRITE	(1U << 0)
#define GUP_CONTRACT_F_LONGTERM	(1U << 1)
#define GUP_CONTRACT_F_NOFAULT	(1U << 2)
#define GUP_CONTRACT_F_NOWAIT	(1U << 3)
#define GUP_CONTRACT_F_NOPAGES	(1U << 4)
#define GUP_CONTRACT_F_PIN	(1U << 5)
#define GUP_CONTRACT_F_LOCKED	(1U << 6)

struct gup_contract_classic_args {
	__u64 address;
	__u64 nr_pages;
	__u32 api;
	__u32 flags;
	__s64 result;
	__s64 ref_delta;
	__u32 checksum;
	__u32 reserved;
};

struct gup_contract_slice_args {
	__u64 address;
	__u64 maxsize;
	__u32 maxpages;
	__u32 flags;
	__s64 result;
	__u64 offset0;
	__u32 nr_host_pages;
	__u32 checksum;
};

struct gup_contract_page_args {
	__u64 address;
	__u32 flags;
	__u32 slice_off;
	__s64 result;
	__u32 checksum;
	__u32 reserved;
};

#define GUP_CONTRACT_CLASSIC_IOCTL \
	_IOWR('g', 0x20, struct gup_contract_classic_args)
#define GUP_CONTRACT_SLICE_IOCTL \
	_IOWR('g', 0x21, struct gup_contract_slice_args)
#define GUP_CONTRACT_PAGE_IOCTL \
	_IOWR('g', 0x22, struct gup_contract_page_args)

#endif /* __SELFTEST_MM_GUP_CONTRACT_P3S_H */
