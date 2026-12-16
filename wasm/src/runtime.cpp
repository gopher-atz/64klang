// Freestanding runtime for the 64klang wasm build: memory functions and a size-class allocator.
// No libc: the engine needs only memcpy/memset/memmove, aligned malloc/free, and sin/cos (imported from JS Math).
#include <stddef.h>
#include <stdint.h>

extern "C" {

void* memcpy(void* d, const void* s, size_t n) { return __builtin_memcpy(d, s, n); }   // wasm bulk-memory
void* memmove(void* d, const void* s, size_t n) { return __builtin_memmove(d, s, n); }
void* memset(void* d, int c, size_t n) { return __builtin_memset(d, c, n); }

// Heap: grows the wasm memory on demand. Blocks are 16-byte aligned with a 16-byte header holding the size class;
// freed blocks go to a per-class free list (power-of-two classes from 32 B), so voices that come and go reuse memory.
extern unsigned char __heap_base;
static uintptr_t heap_top = 0, heap_end = 0;
static void* free_list[40];

static int size_class(size_t n) { int c = 5; while (((size_t)1 << c) < n) c++; return c; }

void* malloc(size_t n)
{
	int c = size_class(n + 16);
	void* blk;
	if (free_list[c]) { blk = free_list[c]; free_list[c] = *(void**)blk; }
	else
	{
		if (!heap_top) heap_top = heap_end = ((uintptr_t)&__heap_base + 15) & ~(uintptr_t)15;
		size_t sz = (size_t)1 << c;
		if (heap_top + sz > heap_end)
		{
			size_t need = heap_top + sz - heap_end;
			size_t pages = (need + 65535) / 65536;
			if (__builtin_wasm_memory_grow(0, pages) == (size_t)-1) return 0;
			heap_end += pages * 65536;
		}
		blk = (void*)heap_top;
		heap_top += sz;
	}
	*(int*)blk = c;
	return (unsigned char*)blk + 16;
}

void free(void* p)
{
	if (!p) return;
	void* blk = (unsigned char*)p - 16;
	int c = *(int*)blk;
	*(void**)blk = free_list[c];
	free_list[c] = blk;
}

void* _mm_malloc(unsigned long size, unsigned long) { return malloc(size); }   // already 16-byte aligned
void  _mm_free(void* p) { free(p); }

size_t k64w_heap_bytes() { return heap_top - (((uintptr_t)&__heap_base + 15) & ~(uintptr_t)15); }

}
