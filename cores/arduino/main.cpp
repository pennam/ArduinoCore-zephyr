/*
 * Copyright (c) 2022 Dhruva Gole
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "Arduino.h"
#include "zephyr/kernel.h"
#include <zephyr/sys/math_extras.h>
#include <cstddef>
#include <cstdint>
#ifdef CONFIG_LLEXT
#include <zephyr/llext/symbol.h>
#endif

#ifdef CONFIG_MULTITHREADING
void start_static_threads();
#endif

// This function will be overwritten by most variants.
void __attribute__((weak)) initVariant(void) {
}

// This function can be overwritten by one library.
void __attribute__((weak)) __loopHook(void) {
}

int main(void) {
#if ZARD_BOARD_HAS_SERIALUSB
	SerialUSB.begin(115200);
#endif

	initVariant();

#ifdef CONFIG_MULTITHREADING
	start_static_threads();
#endif

	setup();

	for (;;) {
		loop();
#if 0 //(DT_NODE_HAS_PROP(DT_PATH(zephyr_user), cdc_acm) && CONFIG_USB_CDC_ACM) ||
	  // DT_NODE_HAS_PROP(DT_PATH(zephyr_user), serials)
    if (arduino::serialEventRun) arduino::serialEventRun();
#endif
		__loopHook();
	}

	return 0;
}

#ifdef CONFIG_LLEXT
LL_EXTENSION_SYMBOL(main);
#endif

/* These magic symbols are provided by the linker.  */
extern void (*__preinit_array_start[])(void) __attribute__((weak));
extern void (*__preinit_array_end[])(void) __attribute__((weak));
extern void (*__init_array_start[])(void) __attribute__((weak));
extern void (*__init_array_end[])(void) __attribute__((weak));

static void __libc_init_array(void) {
	size_t count;
	size_t i;

	count = __preinit_array_end - __preinit_array_start;
	for (i = 0; i < count; i++) {
		__preinit_array_start[i]();
	}

	count = __init_array_end - __init_array_start;
	for (i = 0; i < count; i++) {
		__init_array_start[i]();
	}
}

/*
 * Static mode heap: the sketch .data/.bss sit at the start of the loader's
 * llext heap region, which the loader does not use in this mode. The rest of
 * the region, from _ebss to its end, becomes a heap for malloc() & co, which
 * fall back to the loader's libc heap when it is full.
 *
 * Static sketches are linked with --wrap=malloc,free,calloc,realloc, and
 * syms-static.ld (extra/build.sh) provides the loader's libc functions as
 * __loader_*: the __real_* names can't be used, --wrap maps them back to the
 * llext_wrappers.c trampolines.
 *
 * Only sys_heap functions that the loader links for its own libc malloc are
 * called (k_heap_init, for one, may be missing), and blocks get the alignment
 * of the loader's malloc(). Like the loader's malloc(), the heap is guarded by
 * a mutex: no interrupt locking, not for use in ISRs. It is set up on first
 * use rather than in entry_point(), which is also linked in the dynamic mode
 * where these functions are not exported; there nothing references the code
 * below and the linker drops it.
 *
 * free() and realloc() pick the heap by address, so loader allocations (e.g.
 * strdup()) can be freed by the sketch. The opposite does not work: a block of
 * the sketch heap must not be freed by loader code. realloc() of a loader block
 * stays in the loader heap.
 */
extern "C" {
void *__loader_malloc(size_t size);
void __loader_free(void *ptr);
void *__loader_calloc(size_t nmemb, size_t size);
void *__loader_realloc(void *ptr, size_t size);
}

static constexpr size_t sketch_heap_align = alignof(std::max_align_t);
/* smaller tails are not worth a heap */
static constexpr size_t sketch_heap_min_size = 256;

static struct sys_heap sketch_heap;
K_MUTEX_DEFINE(sketch_heap_mutex);
static uintptr_t sketch_heap_start, sketch_heap_end;
static bool sketch_heap_inited;

/* called with sketch_heap_mutex held */
static bool sketch_heap_ready(void) {
	if (!sketch_heap_inited) {
		extern uintptr_t _ebss;
		extern uintptr_t kheap_llext_heap;
		extern uintptr_t kheap_llext_heap_size;
		uintptr_t start = ROUND_UP((uintptr_t)&_ebss, sketch_heap_align);
		uintptr_t end = (uintptr_t)&kheap_llext_heap + (uintptr_t)&kheap_llext_heap_size;

		if (end > start && end - start >= sketch_heap_min_size) {
			sys_heap_init(&sketch_heap, (void *)start, end - start);
			sketch_heap_start = start;
			sketch_heap_end = end;
		}
		sketch_heap_inited = true;
	}
	return sketch_heap_end != 0;
}

/* no lock: the bounds are set before the first block is handed out */
static bool in_sketch_heap(void *ptr) {
	return (uintptr_t)ptr >= sketch_heap_start && (uintptr_t)ptr < sketch_heap_end;
}

static void *sketch_heap_alloc(size_t size) {
	k_mutex_lock(&sketch_heap_mutex, K_FOREVER);
	void *ptr = sketch_heap_ready() ? sys_heap_aligned_alloc(&sketch_heap, sketch_heap_align, size)
									: NULL;
	k_mutex_unlock(&sketch_heap_mutex);
	return ptr;
}

static void sketch_heap_free(void *ptr) {
	k_mutex_lock(&sketch_heap_mutex, K_FOREVER);
	sys_heap_free(&sketch_heap, ptr);
	k_mutex_unlock(&sketch_heap_mutex);
}

extern "C" void *__wrap_malloc(size_t size) {
	void *ptr = sketch_heap_alloc(size);

	return ptr ? ptr : __loader_malloc(size);
}

extern "C" void __wrap_free(void *ptr) {
	if (in_sketch_heap(ptr)) {
		sketch_heap_free(ptr);
	} else {
		__loader_free(ptr);
	}
}

extern "C" void *__wrap_calloc(size_t nmemb, size_t size) {
	size_t total;
	/* on overflow the loader's calloc() fails and sets errno */
	void *ptr = size_mul_overflow(nmemb, size, &total) ? NULL : sketch_heap_alloc(total);

	return ptr ? memset(ptr, 0, total) : __loader_calloc(nmemb, size);
}

extern "C" void *__wrap_realloc(void *ptr, size_t size) {
	if (!ptr) {
		return __wrap_malloc(size);
	}
	if (!size) {
		__wrap_free(ptr);
		return NULL;
	}
	if (!in_sketch_heap(ptr)) {
		return __loader_realloc(ptr, size);
	}

	k_mutex_lock(&sketch_heap_mutex, K_FOREVER);
	size_t old_size = sys_heap_usable_size(&sketch_heap, ptr);
	void *new_ptr = sys_heap_aligned_realloc(&sketch_heap, ptr, sketch_heap_align, size);
	k_mutex_unlock(&sketch_heap_mutex);
	if (new_ptr) {
		return new_ptr;
	}

	/* the sketch heap is full: move the block to the loader's libc heap */
	new_ptr = __loader_malloc(size);
	if (new_ptr) {
		memcpy(new_ptr, ptr, MIN(old_size, size));
		sketch_heap_free(ptr);
	}
	return new_ptr;
}

extern "C" __attribute__((section(".entry_point"), used)) void entry_point(struct k_heap *stack,
																		   size_t stack_size) {
	(void)stack;
	(void)stack_size; // unused

	// copy .data in the right place
	// .bss should already be in the right place
	// call constructors
	extern uintptr_t _sidata;
	extern uintptr_t _sdata;
	extern uintptr_t _edata;
	extern uintptr_t _sbss;
	extern uintptr_t _ebss;
	extern uintptr_t __heap_start;
	extern uintptr_t __heap_end;
	extern uintptr_t kheap_llext_heap;
	extern uintptr_t kheap_llext_heap_size;

	//__asm volatile ("cpsie i");

	printk("System Heap end: %p\n", &__heap_end);
	printk("System Heap start: %p\n", &__heap_start);
	printk("Sketch Heap start: %p, size %p\n", &kheap_llext_heap, &kheap_llext_heap_size);

	memcpy(&_sdata, &_sidata, (uintptr_t)&_edata - (uintptr_t)&_sdata);
	memset(&_sbss, 0, (uintptr_t)&_ebss - (uintptr_t)&_sbss);
	__libc_init_array();
	main();
}
