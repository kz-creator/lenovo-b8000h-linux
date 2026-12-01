// SPDX-License-Identifier: GPL-2.0
/* malloc для b8k-vdec: после arena_add() выделение идёт из физически сплошных кусков арены /dev/Vcodec.
 *
 * Почему: родные библиотеки MediaTek выделяют рабочие буферы декодера обычным malloc и просят у M4U адрес для аппаратного
 * блока.  M4U у нас нет, блок видит память напрямую по физическим адресам, поэтому такой буфер обязан лежать подряд
 * физически.  Libhybris вызывает malloc процесса, а он здесь подменён: после arena_add() всё идёт из арены, а куски арены
 * зарегистрированы в подмене libm4u (b8k_m4u_register), то есть любой буфер библиотеки получает физический адрес.
 * Память арены не кэшируется (coherent DMA, write-combine): кэш-операции не нужны, но обращения CPU медленнее.
 * Кусков несколько, потому что ядро даёт сплошную память блоками не больше 4 МБ (нет CMA); буфер обязан влезть в один кусок.
 *
 * До первого arena_add() всё делегируется malloc из glibc (__libc_malloc и родня); блоки освобождаются там же (по адресу
 * видно, чей блок).  Блоки арены: до 256 КБ степень двойки, больше: точный размер с округлением до страницы (рабочие буферы
 * декодера бывают ровно 2 МБ); заголовок 16 байт; списки свободных по классам и список свободных больших блоков.
 */
#include <errno.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

extern void *__libc_malloc(size_t);
extern void __libc_free(void *);
extern void *__libc_calloc(size_t, size_t);
extern void *__libc_realloc(void *, size_t);
extern void *__libc_memalign(size_t, size_t);

struct hdr {
	uint32_t cls, magic, back, size;	/* cls 0: большой блок (size - его размер); back != 0: выровненный указатель */
};

#define MAGIC 0xB8CAFE01u
#define MINCLS 5
#define MAXSMALL 18			/* блоки до 2^18 = 256 КБ по классам */
#define PAGE 4096u

#define MAXCHUNK 16
static uint8_t *chunk_base[MAXCHUNK];
static size_t chunk_size[MAXCHUNK], chunk_used[MAXCHUNK];
static int nchunks;
static size_t arena_total_used;
static struct hdr *freelist[MAXSMALL + 1];
static struct hdr *bigfree;
static volatile int lock_word;

static void lk(void) { while (__sync_lock_test_and_set(&lock_word, 1)) ; }
static void unlk(void) { __sync_lock_release(&lock_word); }

static int in_arena(const void *p)
{
	for (int i = 0; i < nchunks; i++)
		if ((const uint8_t *)p >= chunk_base[i] && (const uint8_t *)p < chunk_base[i] + chunk_size[i])
			return 1;
	return 0;
}

/* Добавить кусок арены: base/size из VCODEC_ALLOC_NON_CACHE_BUFFER + mmap (вызывающий регистрирует его в libm4u). */
int arena_add(void *base, size_t size)
{
	int rc = -1;

	lk();
	if (nchunks < MAXCHUNK) {
		chunk_base[nchunks] = base;
		chunk_size[nchunks] = size;
		chunk_used[nchunks] = 0;
		nchunks++;
		rc = 0;
	}
	unlk();
	return rc;
}

size_t arena_used_bytes(void)
{
	return arena_total_used;
}

static struct hdr *bump(size_t bytes)
{
	for (int i = 0; i < nchunks; i++) {
		if (chunk_used[i] + bytes <= chunk_size[i]) {
			struct hdr *h = (struct hdr *)(chunk_base[i] + chunk_used[i]);

			chunk_used[i] += bytes;
			arena_total_used += bytes;
			return h;
		}
	}
	return NULL;
}

static struct hdr *take(size_t n)
{
	size_t need = n + sizeof(struct hdr);
	struct hdr *h;

	if (need <= ((size_t)1 << MAXSMALL)) {
		int c = MINCLS;

		while (((size_t)1 << c) < need)
			c++;
		h = freelist[c];
		if (h) {
			freelist[c] = *(struct hdr **)(h + 1);
		} else {
			h = bump((size_t)1 << c);
			if (!h)
				return NULL;
		}
		h->cls = c;
		h->size = (uint32_t)1 << c;
	} else {
		struct hdr **pp = &bigfree;

		need = (need + PAGE - 1) & ~(size_t)(PAGE - 1);
		for (; *pp; pp = (struct hdr **)((*pp) + 1)) {	/* первый подходящий свободный большой блок */
			if ((*pp)->size >= need) {
				h = *pp;
				*pp = *(struct hdr **)(h + 1);
				h->cls = 0;
				return h;
			}
		}
		h = bump(need);
		if (!h)
			return NULL;
		h->cls = 0;
		h->size = (uint32_t)need;
	}
	return h;
}

static struct hdr *block_of(void *p)
{
	struct hdr *h = (struct hdr *)p - 1;

	if (h->back)
		h = (struct hdr *)((char *)p - h->back) - 1;
	return h;
}

void *malloc(size_t n)
{
	struct hdr *h;

	if (!nchunks)
		return __libc_malloc(n);
	if (n > ((size_t)1 << 30)) {
		errno = ENOMEM;
		return NULL;
	}
	lk();
	h = take(n);
	unlk();
	if (!h) {
		errno = ENOMEM;
		return NULL;
	}
	h->magic = MAGIC;
	h->back = 0;
	return h + 1;
}

void free(void *p)
{
	struct hdr *h;

	if (!p)
		return;
	if (!in_arena(p)) {
		__libc_free(p);
		return;
	}
	h = block_of(p);
	if (h->magic != MAGIC)
		return;
	lk();
	if (h->cls) {
		*(struct hdr **)(h + 1) = freelist[h->cls];
		freelist[h->cls] = h;
	} else {
		*(struct hdr **)(h + 1) = bigfree;
		bigfree = h;
	}
	unlk();
}

size_t malloc_usable_size(void *p)
{
	struct hdr *h;

	if (!p)
		return 0;
	if (!in_arena(p)) {			/* блок glibc: размер в слове перед указателем (32 бита: флаги в младших трёх битах) */
		size_t s = ((size_t *)p)[-1];

		return (s & ~(size_t)7) - ((s & 2) ? 2 * sizeof(size_t) : sizeof(size_t));
	}
	h = block_of(p);
	return h->size - sizeof(*h) - (size_t)((char *)p - (char *)(h + 1));
}

void *calloc(size_t a, size_t b)
{
	size_t n;
	void *p;

	if (!nchunks)
		return __libc_calloc(a, b);
	if (__builtin_mul_overflow(a, b, &n)) {
		errno = ENOMEM;
		return NULL;
	}
	p = malloc(n);
	if (p)
		memset(p, 0, n);
	return p;
}

void *realloc(void *p, size_t n)
{
	void *q;
	size_t old;

	if (!p)
		return malloc(n);
	if (!in_arena(p) && !nchunks)
		return __libc_realloc(p, n);
	if (!n) {
		free(p);
		return NULL;
	}
	old = malloc_usable_size(p);
	if (n <= old)
		return p;
	q = malloc(n);
	if (q) {
		memcpy(q, p, old);
		free(p);			/* блок glibc уходит в glibc, блок арены в свои списки */
	}
	return q;
}

void *memalign(size_t al, size_t n)
{
	char *raw, *p;
	struct hdr *rh, *ph;

	if (!nchunks)
		return __libc_memalign(al, n);
	if (al <= 16)
		return malloc(n);
	raw = malloc(n + al + sizeof(struct hdr));
	if (!raw)
		return NULL;
	p = (char *)(((uintptr_t)raw + sizeof(struct hdr) + al - 1) & ~(uintptr_t)(al - 1));
	rh = (struct hdr *)raw - 1;
	ph = (struct hdr *)p - 1;
	ph->cls = rh->cls;
	ph->size = rh->size;
	ph->magic = MAGIC;
	ph->back = (uint32_t)(p - raw);
	return p;
}

int posix_memalign(void **out, size_t al, size_t n)
{
	void *p;

	if (al < sizeof(void *) || (al & (al - 1)))
		return EINVAL;
	p = memalign(al, n);
	if (!p)
		return ENOMEM;
	*out = p;
	return 0;
}

void *aligned_alloc(size_t al, size_t n)
{
	return memalign(al, n);
}

void *valloc(size_t n)
{
	return memalign(4096, n);
}
