/* -*- c-set-style: "K&R"; c-basic-offset: 8 -*-
 *
 * This file is part of PRoot.
 *
 * Copyright (C) 2015 STMicroelectronics
 *
 * This program is free software; you can redistribute it and/or
 * modify it under the terms of the GNU General Public License as
 * published by the Free Software Foundation; either version 2 of the
 * License, or (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful, but
 * WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA
 * 02110-1301 USA.
 */

#include <sys/mman.h>		/* PROT_*, MAP_*, */
#include <assert.h>		/* assert(3),  */
#include <errno.h>		/* errno, EEXIST, */
#include <string.h>		/* strerror(3), */
#include <unistd.h>		/* sysconf(3), */
#include <sys/param.h>		/* MIN(), MAX(), */

#include "tracee/tracee.h"
#include "tracee/reg.h"
#include "tracee/mem.h"
#include "syscall/sysnum.h"
#include "execve/execve.h"
#include "cli/note.h"

#include "compat.h"

/* Linux >= 4.17; older kernels ignore it and treat the address as a
 * hint, see map_fixed_noreplace_works().  */
#ifndef MAP_FIXED_NOREPLACE
#define MAP_FIXED_NOREPLACE 0x100000
#endif

#define DEBUG_BRK(...)		/* fprintf(stderr, __VA_ARGS__) */

/* The size of the heap can be zero, unlike the size of a memory
 * mapping.  As a consequence, the first page of the "heap" memory
 * mapping is discarded in order to emulate an empty heap.  */
static word_t heap_offset = 0;

/* heap_offset is the page size, see translate_brk_enter().  */
#define PAGE_UP(address) (((address) + heap_offset - 1) & ~(heap_offset - 1))

/**
 * Return whether the kernel honours MAP_FIXED_NOREPLACE (Linux >=
 * 4.17), checked once on PRoot itself: older kernels silently treat
 * it as a hint and could map the tracee's new heap pages elsewhere.
 */
static bool map_fixed_noreplace_works(void)
{
    static int works = -1;
    void *page;
    void *probe;

    if (works >= 0)
	return works;

    works = 0;

    page = mmap(NULL, heap_offset, PROT_NONE,
		MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (page == MAP_FAILED)
	return works;

    /* Mapping over an existing mapping must fail with EEXIST.  */
    probe = mmap(page, heap_offset, PROT_NONE,
		 MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    if (probe == MAP_FAILED)
	works = (errno == EEXIST);
    else if (probe != page)
	munmap(probe, heap_offset);

    munmap(page, heap_offset);
    return works;
}

/**
 * Return the mmap(2) flavour to use for @tracee.  I don't understand
 * yet why mmap(2) fails (EFAULT) on architectures that also have
 * mmap2(2).  Maybe this former implies MAP_FIXED in such cases.
 */
static Sysnum mmap_sysnum(const Tracee *tracee)
{
    return detranslate_sysnum(get_abi(tracee), PR_mmap2) != SYSCALL_AVOIDER
	? PR_mmap2 : PR_mmap;
}

/**
 * Put @tracee's heap to a reliable location.  By default the Linux
 * kernel puts it near loader's BSS, but this default location is not
 * reliable since the kernel might put another memory mapping right
 * after it (ie. continuously).  In this case, @tracee's heap can't
 * grow anymore and some programs like Bash will abort.  This issue
 * can be reproduced when using a Ubuntu 12.04 x86_64 rootfs on RHEL 5
 * x86_64.
 */
void translate_brk_enter(Tracee *tracee)
{
    word_t new_brk_address;
    size_t old_heap_size;
    size_t new_heap_size;
    word_t old_top;
    word_t new_top;

    if (tracee->heap->disabled)
	return;

    if (heap_offset == 0) {
	heap_offset = sysconf(_SC_PAGE_SIZE);
	if ((int) heap_offset <= 0)
	    heap_offset = 0x1000;
    }

    new_brk_address = peek_reg(tracee, CURRENT, SYSARG_1);
    DEBUG_BRK("brk(0x%lx)\n", new_brk_address);

    /* Allocate a new mapping for the emulated heap.  */
    if (tracee->heap->base == 0) {
	Sysnum sysnum;
	Mapping *mappings;
	Mapping *bss;

	/* From PRoot's point-of-view this is the first time this
	 * tracee calls brk(2), although an address was specified.
	 * This is not supposed to happen the first time.  It is
	 * likely because this tracee is the very first child of PRoot
	 * but the first execve(2) didn't happen yet (so this is not
	 * its first call to brk(2)).  For instance, the installation
	 * of seccomp filters is made after this very first process is
	 * traced, and might call malloc(3) before the first
	 * execve(2).  */
	if (new_brk_address != 0) {
	    if (tracee->verbose > 0)
		note(tracee, WARNING, INTERNAL,
		     "process %d is doing suspicious brk()", tracee->pid);
	    return;
	}

	/* Put the heap as close to the BSS as possible since
	 * some programs -- like dump-emacs -- assume the gap
	 * between the end of the BSS and the start of the
	 * heap is relatively small (ie. < 1MB) even if ALSR
	 * is enabled.  Note that bss->addr + bss->length is
	 * naturally aligned to a page boundary according to
	 * add_mapping() in execve/enter.c, ie. no need to
	 * align new_brk_address again.  Now, the gap between
	 * the BSS and the heap is only "heap_offset" bytes
	 * long.  To emulate ADDR_NO_RANDOMIZE personality,
	 * this gap should be removed (not yet supported).  */
	mappings = tracee->load_info->mappings;
	bss = &mappings[talloc_array_length(mappings) - 1];
	new_brk_address = bss->addr + bss->length;

	sysnum = mmap_sysnum(tracee);

	set_sysnum(tracee, sysnum);
	poke_reg(tracee, SYSARG_1 /* address */ , new_brk_address);
	poke_reg(tracee, SYSARG_2 /* length  */ , heap_offset);
	poke_reg(tracee, SYSARG_3 /* prot    */ ,
		 PROT_READ | PROT_WRITE);
	poke_reg(tracee, SYSARG_4 /* flags   */ ,
		 MAP_PRIVATE | MAP_ANONYMOUS);
	poke_reg(tracee, SYSARG_5 /* fd      */ , -1);
	poke_reg(tracee, SYSARG_6 /* offset  */ , 0);

	return;
    }

    /* The size of the heap can't be negative.  */
    if (new_brk_address < tracee->heap->base) {
	set_sysnum(tracee, PR_void);
	return;
    }

    new_heap_size = new_brk_address - tracee->heap->base;
    old_heap_size = tracee->heap->size;

    /* Kernels without MAP_FIXED_NOREPLACE: resize the whole heap
     * mapping.  */
    if (!map_fixed_noreplace_works()) {
	set_sysnum(tracee, PR_mremap);
	poke_reg(tracee, SYSARG_1 /* old_address */ ,
		 tracee->heap->base - heap_offset);
	poke_reg(tracee, SYSARG_2 /* old_size    */ ,
		 old_heap_size + heap_offset);
	poke_reg(tracee, SYSARG_3 /* new_size    */ ,
		 new_heap_size + heap_offset);
	poke_reg(tracee, SYSARG_4 /* flags       */ , 0);
	poke_reg(tracee, SYSARG_5 /* new_address */ , 0);
	return;
    }

    /* Actually resizing.  Like the kernel, only touch the pages
     * between the old and the new break instead of resizing the
     * whole heap mapping: the tracee may have mapped over part of
     * the heap, splitting it into several mappings that mremap(2)
     * can't grow.  musl's malloc does this, with a PROT_NONE guard
     * page at the start of the heap.  */
    old_top = PAGE_UP(tracee->heap->base + old_heap_size);
    new_top = PAGE_UP(tracee->heap->base + new_heap_size);

    if (new_top > old_top) {
	set_sysnum(tracee, mmap_sysnum(tracee));
	poke_reg(tracee, SYSARG_1 /* address */ , old_top);
	poke_reg(tracee, SYSARG_2 /* length  */ , new_top - old_top);
	poke_reg(tracee, SYSARG_3 /* prot    */ ,
		 PROT_READ | PROT_WRITE);
	poke_reg(tracee, SYSARG_4 /* flags   */ ,
		 MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE);
	poke_reg(tracee, SYSARG_5 /* fd      */ , -1);
	poke_reg(tracee, SYSARG_6 /* offset  */ , 0);
    } else if (new_top < old_top) {
	set_sysnum(tracee, PR_munmap);
	poke_reg(tracee, SYSARG_1 /* address */ , new_top);
	poke_reg(tracee, SYSARG_2 /* length  */ , old_top - new_top);
    } else {
	/* Same last page: nothing to map or unmap.  */
	set_sysnum(tracee, PR_void);
    }

    return;
}

/**
 * c.f. function above.
 */
void translate_brk_exit(Tracee *tracee)
{
    word_t new_brk_address;
    word_t result;
    word_t sysnum;
    bool failed;

    if (tracee->heap->disabled)
	return;

    assert(heap_offset > 0);

    sysnum = get_sysnum(tracee, MODIFIED);
    result = peek_reg(tracee, CURRENT, SYSARG_RESULT);
    new_brk_address = peek_reg(tracee, ORIGINAL, SYSARG_1);

    /* On error, mmap(2) and munmap(2) return -errno (the last 4k
     * is reserved for this), whereas brk(2) returns the previous
     * value.  The cast to int also catches it from 32-bit tracees,
     * and can't misfire on page-aligned addresses.  */
    failed = ((int) result < 0 && (int) result > -4096);

    switch (sysnum) {
    case PR_void:
	/* Either the new break was below the heap (refused), or it
	 * stays in the same page (nothing to (un)map).  */
	if (new_brk_address >= tracee->heap->base)
	    tracee->heap->size = new_brk_address - tracee->heap->base;

	poke_reg(tracee, SYSARG_RESULT,
		 tracee->heap->base + tracee->heap->size);
	break;

    case PR_mmap:
    case PR_mmap2:
	/* Initial allocation of the heap, c.f. translate_brk_enter().  */
	if (tracee->heap->base == 0) {
	    if (failed) {
		poke_reg(tracee, SYSARG_RESULT, 0);
		break;
	    }

	    tracee->heap->base = result + heap_offset;
	    tracee->heap->size = 0;

	    poke_reg(tracee, SYSARG_RESULT,
		     tracee->heap->base + tracee->heap->size);
	    break;
	}

	/* Growing the heap: MAP_FIXED_NOREPLACE fails with EEXIST
	 * if something is already mapped there, like brk(2).  */
	if (!failed)
	    tracee->heap->size = new_brk_address - tracee->heap->base;

	poke_reg(tracee, SYSARG_RESULT,
		 tracee->heap->base + tracee->heap->size);
	break;

    case PR_munmap:
	if (!failed)
	    tracee->heap->size = new_brk_address - tracee->heap->base;

	poke_reg(tracee, SYSARG_RESULT,
		 tracee->heap->base + tracee->heap->size);
	break;

    case PR_mremap:
	/* On error, mremap(2) returns -errno (the last 4k is
	 * reserved this), whereas brk(2) returns the previous
	 * value.  */
	if (failed || (tracee->heap->base != result + heap_offset)) {
	    poke_reg(tracee, SYSARG_RESULT,
		     tracee->heap->base + tracee->heap->size);
	    break;
	}

	tracee->heap->size =
	    peek_reg(tracee, MODIFIED, SYSARG_3) - heap_offset;

	poke_reg(tracee, SYSARG_RESULT,
		 tracee->heap->base + tracee->heap->size);
	break;

    case PR_brk:
	/* Is it confirmed that this suspicious call to brk(2)
	 * is actually legit?  */
	if (result == peek_reg(tracee, ORIGINAL, SYSARG_1))
	    tracee->heap->disabled = true;
	break;

    default:
	assert(0);
    }

    DEBUG_BRK("brk() = 0x%lx\n", peek_reg(tracee, CURRENT, SYSARG_RESULT));
}
