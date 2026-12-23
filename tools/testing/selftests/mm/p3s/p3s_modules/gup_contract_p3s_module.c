// SPDX-License-Identifier: GPL-2.0

#include <linux/fs.h>
#include <linux/highmem.h>
#include <linux/mm.h>
#include <linux/mmap_lock.h>
#include <linux/module.h>
#include <linux/p3s.h>
#include <linux/p3s/gup.h>
#include <linux/p3s/iov_iter.h>
#include <linux/uaccess.h>

#include "../gup_contract_p3s.h"
#include "../p3s_misc_module.h"

#define GUP_CONTRACT_MAX_PAGES 16

static unsigned int to_gup_flags(__u32 req_flags)
{
	unsigned int flags = 0;

	if (req_flags & GUP_CONTRACT_F_WRITE)
		flags |= FOLL_WRITE;
	if (req_flags & GUP_CONTRACT_F_LONGTERM)
		flags |= FOLL_LONGTERM;
	if (req_flags & GUP_CONTRACT_F_NOFAULT)
		flags |= FOLL_NOFAULT;
	if (req_flags & GUP_CONTRACT_F_NOWAIT)
		flags |= FOLL_NOWAIT;

	return flags;
}

static u32 hash_pages(struct page **pages, unsigned long nr, size_t offset0,
		      size_t total_bytes)
{
	u32 hash = 2166136261U;
	size_t rem = total_bytes;
	size_t off = offset0;
	unsigned long i;

	for (i = 0; i < nr && rem; i++) {
		const u8 *base = kmap_local_page(pages[i]);
		size_t chunk = min(rem, (size_t)PAGE_SIZE - off);
		size_t j;

		for (j = 0; j < chunk; j++) {
			hash ^= base[off + j];
			hash *= 16777619U;
		}
		kunmap_local(base);
		rem -= chunk;
		off = 0;
	}

	return hash;
}

static long run_classic_ioctl(unsigned long arg)
{
	struct gup_contract_classic_args req;
	struct page *pages[GUP_CONTRACT_MAX_PAGES];
	struct page **out_pages;
	struct mm_struct *mm = current->mm;
	unsigned int gup_flags;
	bool is_pin = false;
	int locked = 1;
	long ret;

	if (copy_from_user(&req, (void __user *)arg, sizeof(req)))
		return -EFAULT;
	if (req.nr_pages > GUP_CONTRACT_MAX_PAGES ||
	    req.api >= GUP_CONTRACT_API_COUNT ||
	    (req.flags & ~(GUP_CONTRACT_F_WRITE | GUP_CONTRACT_F_LONGTERM |
			   GUP_CONTRACT_F_NOFAULT | GUP_CONTRACT_F_NOWAIT |
			   GUP_CONTRACT_F_NOPAGES)))
		return -EINVAL;

	out_pages = (req.flags & GUP_CONTRACT_F_NOPAGES) ? NULL : pages;
	if (!out_pages &&
	    req.api != GUP_CONTRACT_GET &&
	    req.api != GUP_CONTRACT_GET_REMOTE &&
	    req.api != GUP_CONTRACT_GET_UNLOCKED)
		return -EINVAL;
	if ((req.flags & GUP_CONTRACT_F_NOWAIT) &&
	    (req.api == GUP_CONTRACT_GET_FAST ||
	     req.api == GUP_CONTRACT_GET_FAST_ONLY ||
	     req.api == GUP_CONTRACT_PIN_FAST))
		return -EINVAL;

	gup_flags = to_gup_flags(req.flags);
	is_pin = req.api >= GUP_CONTRACT_PIN;
	if ((req.flags & GUP_CONTRACT_F_LONGTERM) && !is_pin)
		return -EINVAL;
	switch (req.api) {
	case GUP_CONTRACT_GET:
		if (mmap_read_lock_killable(mm))
			return -EINTR;
		ret = get_user_pages(req.address, req.nr_pages, gup_flags,
				     out_pages);
		mmap_read_unlock(mm);
		break;
	case GUP_CONTRACT_GET_REMOTE:
		if (mmap_read_lock_killable(mm))
			return -EINTR;
		ret = get_user_pages_remote(mm, req.address, req.nr_pages,
					    gup_flags, out_pages, &locked);
		if (locked)
			mmap_read_unlock(mm);
		break;
	case GUP_CONTRACT_GET_UNLOCKED:
		ret = get_user_pages_unlocked(req.address, req.nr_pages,
					      out_pages, gup_flags);
		break;
	case GUP_CONTRACT_GET_FAST:
		ret = get_user_pages_fast(req.address, req.nr_pages, gup_flags,
					  pages);
		break;
	case GUP_CONTRACT_GET_FAST_ONLY:
		ret = get_user_pages_fast_only(req.address, req.nr_pages,
					       gup_flags, pages);
		break;
	case GUP_CONTRACT_PIN:
		is_pin = true;
		if (mmap_read_lock_killable(mm))
			return -EINTR;
		ret = pin_user_pages(req.address, req.nr_pages, gup_flags,
				     pages);
		mmap_read_unlock(mm);
		break;
	case GUP_CONTRACT_PIN_REMOTE:
		is_pin = true;
		if (mmap_read_lock_killable(mm))
			return -EINTR;
		ret = pin_user_pages_remote(mm, req.address, req.nr_pages,
					    gup_flags, pages, &locked);
		if (locked)
			mmap_read_unlock(mm);
		break;
	case GUP_CONTRACT_PIN_UNLOCKED:
		is_pin = true;
		ret = pin_user_pages_unlocked(req.address, req.nr_pages, pages,
					      gup_flags);
		break;
	case GUP_CONTRACT_PIN_FAST:
		is_pin = true;
		ret = pin_user_pages_fast(req.address, req.nr_pages, gup_flags,
					  pages);
		break;
	default:
		return -EINVAL;
	}

	req.result = ret;
	req.ref_delta = 0;
	req.checksum = 0;
	req.reserved = 0;
	if (ret > 0 && out_pages) {
		struct folio *folio0 = page_folio(pages[0]);
		long held_refs = folio_ref_count(folio0);
		long after_refs;
		long i;

		folio_get(folio0);
		req.checksum = hash_pages(pages, ret, 0,
					  (size_t)ret * PAGE_SIZE);
		if (is_pin) {
			unpin_user_pages_dirty_lock(pages, ret,
						    gup_flags & FOLL_WRITE);
		} else {
			for (i = 0; i < ret; i++) {
				if (gup_flags & FOLL_WRITE)
					set_page_dirty_lock(pages[i]);
				put_page(pages[i]);
			}
		}
		after_refs = folio_ref_count(folio0) - 1;
		folio_put(folio0);
		req.ref_delta = held_refs - after_refs;
	}

	if (copy_to_user((void __user *)arg, &req, sizeof(req)))
		return -EFAULT;

	return 0;
}

static long run_slice_ioctl(unsigned long arg)
{
	struct gup_contract_slice_args req;
	struct page *pages[GUP_CONTRACT_MAX_PAGES];
	struct mm_struct *mm = current->mm;
	unsigned int gup_flags;
	bool pin;
	size_t offset0 = 0;
	ssize_t bytes;

	if (!mm_is_p3s_4k(mm))
		return -EOPNOTSUPP;
	if (copy_from_user(&req, (void __user *)arg, sizeof(req)))
		return -EFAULT;
	if (!req.maxsize || !req.maxpages ||
	    req.maxpages > GUP_CONTRACT_MAX_PAGES ||
	    (req.flags & ~(GUP_CONTRACT_F_WRITE | GUP_CONTRACT_F_LONGTERM |
			   GUP_CONTRACT_F_NOFAULT | GUP_CONTRACT_F_PIN)) ||
	    ((req.flags & GUP_CONTRACT_F_LONGTERM) &&
	     !(req.flags & GUP_CONTRACT_F_PIN)))
		return -EINVAL;

	gup_flags = to_gup_flags(req.flags);
	pin = req.flags & GUP_CONTRACT_F_PIN;
	bytes = p3s_get_user_slice_pages(mm, req.address, req.maxsize,
					 req.maxpages, gup_flags, pin,
					 pages, &offset0);

	req.result = bytes;
	req.offset0 = offset0;
	req.nr_host_pages = 0;
	req.checksum = 0;
	if (bytes > 0) {
		unsigned int nr = DIV_ROUND_UP(offset0 + bytes, PAGE_SIZE);
		unsigned int i;

		req.nr_host_pages = nr;
		req.checksum = hash_pages(pages, nr, offset0, bytes);
		if (pin) {
			unpin_user_pages_dirty_lock(pages, nr,
						    gup_flags & FOLL_WRITE);
		} else {
			for (i = 0; i < nr; i++) {
				if (gup_flags & FOLL_WRITE)
					set_page_dirty_lock(pages[i]);
				put_page(pages[i]);
			}
		}
	}

	if (copy_to_user((void __user *)arg, &req, sizeof(req)))
		return -EFAULT;

	return 0;
}

static long run_page_ioctl(unsigned long arg)
{
	struct gup_contract_page_args req;
	struct vm_area_struct *vma;
	struct mm_struct *mm = current->mm;
	struct page *page = NULL;
	unsigned int gup_flags;
	long ret;

	if (copy_from_user(&req, (void __user *)arg, sizeof(req)))
		return -EFAULT;
	if (req.flags & ~(GUP_CONTRACT_F_WRITE | GUP_CONTRACT_F_NOFAULT |
			  GUP_CONTRACT_F_LOCKED))
		return -EINVAL;

	gup_flags = to_gup_flags(req.flags);
	if (req.flags & GUP_CONTRACT_F_LOCKED) {
		if (mmap_read_lock_killable(mm))
			return -EINTR;
		ret = p3s_get_user_slice_page_locked(mm, req.address, gup_flags,
						     &page);
	} else {
		ret = p3s_get_user_slice_page(req.address, gup_flags, &page);
	}

	req.result = ret;
	req.slice_off = 0;
	req.checksum = 0;
	req.reserved = 0;
	if (ret > 0) {
		if (!(req.flags & GUP_CONTRACT_F_LOCKED) &&
		    mmap_read_lock_killable(mm)) {
			put_page(page);
			return -EINTR;
		}
		vma = vma_lookup(mm, req.address);
		if (vma) {
			req.slice_off = vma_folio_offset(vma, req.address);
			req.checksum = hash_pages(&page, 1, req.slice_off,
						  mm_pte_size(mm));
		} else {
			req.result = -EFAULT;
		}
		mmap_read_unlock(mm);
		if (gup_flags & FOLL_WRITE)
			set_page_dirty_lock(page);
		put_page(page);
	} else if (req.flags & GUP_CONTRACT_F_LOCKED) {
		mmap_read_unlock(mm);
	}

	if (copy_to_user((void __user *)arg, &req, sizeof(req)))
		return -EFAULT;

	return 0;
}

static long gup_contract_p3s_ioctl(struct file *file, unsigned int cmd,
				   unsigned long arg)
{
	switch (cmd) {
	case GUP_CONTRACT_CLASSIC_IOCTL:
		return run_classic_ioctl(arg);
	case GUP_CONTRACT_SLICE_IOCTL:
		return run_slice_ioctl(arg);
	case GUP_CONTRACT_PAGE_IOCTL:
		return run_page_ioctl(arg);
	default:
		return -EINVAL;
	}
}

static const struct file_operations gup_contract_p3s_fops = {
	.owner = THIS_MODULE,
	.unlocked_ioctl = gup_contract_p3s_ioctl,
	.compat_ioctl = gup_contract_p3s_ioctl,
};

P3S_MISC_MODULE(GUP_CONTRACT_P3S_DEVICE_NAME, &gup_contract_p3s_fops, 0,
		p3s_misc_no_setup, p3s_misc_no_teardown,
		"P3S GUP native shape and slice API contract helper");
