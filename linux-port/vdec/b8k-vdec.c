// SPDX-License-Identifier: GPL-2.0
/* b8k-vdec: аппаратный декодер H.264 (VDEC MT8125) через библиотеки MediaTek
 * и libhybris. Режимы --probe и --selftest не обращаются к оборудованию.
 * Режимы --hardware и --stream требуют /dev/Vcodec и B8K_VDEC_CONSENT=1.
 * Сборка, список библиотек и результаты проверки описаны в README.md.
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#include "mt21.h"
#include "vdec_drv_if.h"	/* заголовок производителя, см. README.md */

extern void *android_dlopen(const char *filename, int flag);
extern void *android_dlsym(void *handle, const char *symbol);
extern char *android_dlerror(void);

#define DEFAULT_DIR "/opt/b8k-vdec/lib"

/* --- ABI /dev/Vcodec (linux-port/drivers/mt6589-vcodec/b8k_vcodec.h; 32-битные поля) -------------------------- */
struct val_memory {
	uint32_t eMemType, u4MemSize, pvMemVa, pvMemPa, eAlignment, pvAlignMemVa, pvAlignMemPa, eMemCodec, pvReserved,
		u4ReservedSize;
};
int arena_add(void *base, size_t size);	/* arena_malloc.c */
size_t arena_used_bytes(void);

#define VCODEC_ALLOC_NON_CACHE_BUFFER _IOW('M', 0x22, void *)
#define VCODEC_ALLOC_CACHED_BUFFER _IOW('M', 0x40, void *)	/* расширение порта: кадры, которые читает процессор, кэшируемые */
#define VCODEC_SYNC_CACHED_FOR_CPU _IOW('M', 0x41, void *)
#define VCODEC_FREE_NON_CACHE_BUFFER  _IOW('M', 0x23, void *)

/* --- загрузка цепочки ---------------------------------------------------------------------------------------- */
static const char *const chain[] = {
	"libm4u.so",		/* наша подмена: первой, чтобы libvcodec_utility нашла именно её по имени */
	"libnetutils.so", "libsched.so", "libbwc.so", "libvcodec_oal.so", "libvcodec_utility.so",
	"libmp4enc_xa.ca7.so", "libvcodecdrv.so", NULL
};

static struct {
	void *m4u, *drv;
	VDEC_DRV_MRESULT_T (*query)(VDEC_DRV_QUERY_TYPE_T, void *, void *);
	VDEC_DRV_MRESULT_T (*create)(VAL_HANDLE_T *, VDEC_DRV_VIDEO_FORMAT_T);
	VDEC_DRV_MRESULT_T (*release)(VAL_HANDLE_T);
	VDEC_DRV_MRESULT_T (*init)(VAL_HANDLE_T, VDEC_DRV_RINGBUF_T *, VDEC_DRV_SEQINFO_T *);
	VDEC_DRV_MRESULT_T (*deinit)(VAL_HANDLE_T);
	VDEC_DRV_MRESULT_T (*getparam)(VAL_HANDLE_T, VDEC_DRV_GET_TYPE_T, void *, void *);
	VDEC_DRV_MRESULT_T (*setparam)(VAL_HANDLE_T, VDEC_DRV_SET_TYPE_T, void *, void *);
	VDEC_DRV_MRESULT_T (*decode)(VAL_HANDLE_T, VDEC_DRV_RINGBUF_T *, VDEC_DRV_FRAMEBUF_T *);
	int (*m4u_register)(uint32_t va, uint32_t pa, uint32_t size);
	int (*m4u_alloc_mva)(void *self, int module, uint32_t va, uint32_t size, int security, int coherent, uint32_t *mva);
} lib;

static int load_chain(const char *dir)
{
	char path[512];

	for (int i = 0; chain[i]; i++) {
		snprintf(path, sizeof path, "%s/%s", dir, chain[i]);
		void *h = android_dlopen(path, RTLD_NOW);	/* RTLD_NOW: неразрешённый символ = ошибка здесь */

		printf("  %-24s %s\n", chain[i], h ? "loaded" : "FAILED");
		if (!h) {
			char *e = android_dlerror();

			fprintf(stderr, "    %s\n", e ? e : "no message");
			return -1;
		}
		if (i == 0)
			lib.m4u = h;
		if (!strcmp(chain[i], "libvcodecdrv.so"))
			lib.drv = h;
	}
#define SYM(field, name) do { *(void **)&lib.field = android_dlsym(lib.drv, name); \
	if (!lib.field) { fprintf(stderr, "no symbol %s\n", name); return -1; } } while (0)
	SYM(query, "eVDecDrvQueryCapability");
	SYM(create, "eVDecDrvCreate");
	SYM(release, "eVDecDrvRelease");
	SYM(init, "eVDecDrvInit");
	SYM(deinit, "eVDecDrvDeInit");
	SYM(getparam, "eVDecDrvGetParam");
	SYM(setparam, "eVDecDrvSetParam");
	SYM(decode, "eVDecDrvDecode");
#undef SYM
	*(void **)&lib.m4u_register = android_dlsym(lib.m4u, "b8k_m4u_register");
	*(void **)&lib.m4u_alloc_mva =
		android_dlsym(lib.m4u, "_ZN9MTKM4UDrv13m4u_alloc_mvaE18M4U_MODULE_ID_ENUMjjiiPj");
	if (!lib.m4u_register || !lib.m4u_alloc_mva) {
		fprintf(stderr, "libm4u.so in %s is not the b8k shim\n", dir);
		return -1;
	}
	return 0;
}

/* --- --selftest: подмена M4U ---------------------------------------------------------------------------------- */
static int check(const char *what, int ok)
{
	printf("  %-62s %s\n", what, ok ? "ok" : "FAILED");
	return ok ? 0 : 1;
}

static int selftest(void)
{
	uint32_t mva = 0;
	int bad = 0;
	void *again = android_dlopen("libm4u.so", RTLD_NOW);

	bad += check("libvcodec_utility разрешает libm4u.so в нашу подмену", again == lib.m4u);
	lib.m4u_register(0x10000000, 0x80100000, 0x4000);
	bad += check("адрес внутри зарегистрированного буфера -> физический",
		     lib.m4u_alloc_mva(NULL, 0, 0x10001000, 0x100, 0, 0, &mva) == 0 && mva == 0x80101000);
	bad += check("начало буфера",
		     lib.m4u_alloc_mva(NULL, 0, 0x10000000, 0x4000, 0, 0, &mva) == 0 && mva == 0x80100000);
	/* выход за границу буфера и неотображённый адрес: ошибка, не чужой адрес */
	bad += check("выход за конец буфера -> ошибка", lib.m4u_alloc_mva(NULL, 0, 0x10003f80, 0x200, 0, 0, &mva) != 0);
	bad += check("неотображённый адрес -> ошибка", lib.m4u_alloc_mva(NULL, 0, 0x7fff0000, 0x100, 0, 0, &mva) != 0);
	/* запасной путь: настоящая страница процесса; PFN виден только root, иначе ошибка (это тоже верно) */
	void *page = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_POPULATE, -1, 0);

	if (page != MAP_FAILED) {
		memset(page, 0, 4096);
		int rc = lib.m4u_alloc_mva(NULL, 0, (uint32_t)(uintptr_t)page, 4096, 0, 0, &mva);

		printf("  pagemap, одна страница процесса                                %s (uid %d)%s\n",
		       rc == 0 ? "pa=" : "недоступно", (int)getuid(), "");
		if (rc == 0)
			printf("    физический адрес 0x%08x\n", mva);
		munmap(page, 4096);
	}
	return bad;
}

/* --- --hardware (заперто, не проверено) -------------------------------------------------------------------- */
struct vbuf {
	uint32_t va, pa, size;
};

static int vcodec_fd = -1;

static int alloc_buf(struct vbuf *b, uint32_t size, int cached)
{
	struct val_memory mem;

	memset(&mem, 0, sizeof mem);
	mem.u4MemSize = size;
	if (ioctl(vcodec_fd, cached ? VCODEC_ALLOC_CACHED_BUFFER : VCODEC_ALLOC_NON_CACHE_BUFFER, &mem) < 0)
		return -1;
	void *va = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, vcodec_fd, mem.pvMemPa);	/* смещение = физический адрес */

	if (va == MAP_FAILED)
		return -1;
	b->va = (uint32_t)(uintptr_t)va;
	b->pa = mem.pvMemPa;
	b->size = size;
	lib.m4u_register(b->va, b->pa, b->size);
	return 0;
}

static int alloc_coherent(struct vbuf *b, uint32_t size)
{
	return alloc_buf(b, size, 0);
}

/* Кадр записал декодер мимо кэша процессора: перед чтением выбросить устаревшие строки кэша. */
static void sync_for_cpu(const struct vbuf *b)
{
	struct val_memory mem;

	memset(&mem, 0, sizeof mem);
	mem.pvMemPa = b->pa;
	ioctl(vcodec_fd, VCODEC_SYNC_CACHED_FOR_CPU, &mem);
}

/* Поток Annex-B -> кадры (access units): библиотека не двигает u4Read, ей нужен один кадр за вызов Decode.  Кадр
 * начинается с SPS/PPS/SEI/AUD после среза или со среза с first_mb_in_slice == 0 (старший бит первого байта данных). */
struct au {
	uint32_t off, len;
};

static int split_aus(const uint8_t *d, size_t n, struct au *aus, int max)
{
	int count = 0, have_slice = 0;
	size_t cur = 0;
	static size_t sc[16384];
	int nsc = 0;

	for (size_t i = 0; i + 3 < n && nsc < 16384; i++) {
		if (d[i] == 0 && d[i + 1] == 0 && d[i + 2] == 1) {
			sc[nsc++] = (i && d[i - 1] == 0) ? i - 1 : i;	/* четырёхбайтный старт-код */
			i += 2;
		}
	}
	for (int k = 0; k < nsc; k++) {
		size_t p = sc[k] + (d[sc[k]] == 0 && d[sc[k] + 1] == 0 && d[sc[k] + 2] == 0 ? 4 : 3);
		int type = d[p] & 0x1f, first = (type == 1 || type == 5) && p + 1 < n && (d[p + 1] & 0x80);
		int starts_au = (type == 6 || type == 7 || type == 8 || type == 9) ? have_slice : (first && have_slice);

		if (starts_au && count < max) {
			aus[count++] = (struct au){ (uint32_t)cur, (uint32_t)(sc[k] - cur) };
			cur = sc[k];
			have_slice = 0;
		}
		if (type == 1 || type == 5)
			have_slice = 1;
	}
	if (count < max && cur < n)
		aus[count++] = (struct au){ (uint32_t)cur, (uint32_t)(n - cur) };
	return count;
}

enum { CHUNK = 2 << 20, RING = 1 << 20 };	/* арена malloc библиотек, поток */

/* Устройство, арена malloc библиотек и кольцевой буфер потока. */
static int hw_open(struct vbuf *ring, FILE **in, const char *in_path, FILE **out, const char *out_path)
{
	struct vbuf pool;

	vcodec_fd = open("/dev/Vcodec", O_RDWR);
	if (vcodec_fd < 0) {
		perror("/dev/Vcodec (модуль b8k_vcodec.ko загружен?)");
		return 2;
	}
	/* Сплошных блоков по 4 МБ после долгой работы системы может не быть: только для root, иначе это делает служба. */
	int cf = open("/proc/sys/vm/compact_memory", O_WRONLY);

	if (cf >= 0) {
		if (write(cf, "1", 1) < 0)
			perror("compact_memory");
		close(cf);
	}
	if (in_path) {
		*in = fopen(in_path, "rb");
		*out = fopen(out_path, "wb");
		if (!*in || !*out) {
			perror("файлы");
			return 2;
		}
	}
	/* Рабочие буферы библиотек MediaTek идут через malloc и должны быть физически сплошными: после этого весь malloc
	 * процесса (arena_malloc.c) работает из одной арены /dev/Vcodec, которая целиком известна подмене libm4u. */
	for (int i = 0; i < 8; i++) {			/* ядро даёт сплошную память блоками не больше 4 МБ: два куска по 4 МБ, шесть по 2 МБ */
		if (alloc_coherent(&pool, i < 2 ? 4u << 20 : CHUNK) && (i >= 2 || alloc_coherent(&pool, CHUNK))) {
			perror("кусок арены");
			if (!i)
				return 2;
			break;
		}
		arena_add((void *)(uintptr_t)pool.va, pool.size);
		fprintf(stderr, "арена malloc: кусок %d va=0x%08x pa=0x%08x %u МБ\n", i, pool.va, pool.pa, pool.size >> 20);
	}
	if (alloc_coherent(ring, RING)) {
		perror("выделение буфера потока");
		return 2;
	}
	return 0;
}

/* Библиотека отдаёт кадр на показ лишь через два вызова Decode после его поступления (при 25 кадрах/с это 80 мс); слив пустым
 * Decode посреди потока рвёт декодер (после него кадров больше нет), поэтому на потоках с редкими кадрами последние два кадра
 * ждут следующих.  Наши источники (ТВ, YouTube, Кинопоиск) кодируются непрерывно, для них это не важно.
 *
 * Размер окна кольцевого буфера, который видит библиотека: при каждом вызове Decode она проходит (и, судя по времени,
 * копирует) всё окно rBase.u4Size, а не только данные от u4Read до u4Write, поэтому окно 1 МБ стоило 21 мс на кадр, а
 * окно в 16 КБ 2 мс.  Окно по размеру кадра, округлённое вверх до 16 КБ. */
static uint32_t ring_window(uint32_t au_len, uint32_t ring_size)
{
	uint32_t w = (au_len + 0x4000 + 0x3fff) & ~0x3fffu;

	return w > ring_size ? ring_size : w;
}

/* Кадр MT21 -> обычный планарный I420 показываемого размера (для сравнения с ffmpeg: cmp). */
static void write_i420(FILE *out, const uint8_t *mt21, int aw, int ah, int dw, int dh)
{
	static uint8_t y[2048 * 1152], uv[2048 * 576];

	mt21_to_nv12(mt21, aw, ah, y, uv, aw);
	for (int r = 0; r < dh; r++)
		fwrite(y + (size_t)r * aw, 1, dw, out);
	for (int plane = 0; plane < 2; plane++)
		for (int r = 0; r < dh / 2; r++) {
			uint8_t line[1024];

			for (int x = 0; x < dw / 2; x++)
				line[x] = uv[(size_t)r * aw + 2 * x + plane];
			fwrite(line, 1, dw / 2, out);
		}
}

static int hardware(const char *in_path, const char *out_path)
{
	if (!getenv("B8K_VDEC_CONSENT")) {
		fprintf(stderr, "--hardware: заперто. Нужно согласие пользователя на первую загрузку b8k_vcodec.ko (B8K_VDEC_CONSENT=1).\n");
		return 2;
	}
	alarm(25);			/* страховка: библиотека при ошибке уходит в бесконечный повтор LOCKHW (процесс крутится); SIGALRM его завершает, ядро отпускает блок */
	FILE *in = NULL, *out = NULL;
	struct vbuf ring;

	if (hw_open(&ring, &in, in_path, &out, out_path))
		return 2;
	static uint8_t file[16 << 20];		/* весь ролик; не malloc: каждый кусок арены нужен библиотекам целиком */
	static struct au aus[8192];
	size_t got = fread(file, 1, sizeof file, in);
	int nau, au_next = 0;

	nau = split_aus(file, got, aus, 8192);
	memcpy((void *)(uintptr_t)ring.va, file, got < RING ? got : RING);	/* Init читает начало потока (SPS/PPS) */
	if (got > RING)
		got = RING;
	printf("поток %zu байт, кадров (access units): %d\n", got, nau);

	VAL_HANDLE_T h = 0;
	VDEC_DRV_RINGBUF_T rb = { .rBase = { ring.va, ring.pa, ring.size }, .u4Read = ring.va, .u4Write = ring.va + got };
	VDEC_DRV_SEQINFO_T seq;
	VDEC_DRV_SET_BUFFER_MODE_T mode = { VDEC_DRV_BUFFER_CONTROL_REF_INT_DISP_EXT };	/* опорные кадры внутри, показ во внешних буферах */
	VDEC_DRV_VIDEO_FBTYPE_T fbtype = { VDEC_DRV_FBTYPE_YUV420_RS };			/* линейный формат, без блочного MTK */

	memset(&seq, 0, sizeof seq);
	printf("create... %d\n", lib.create(&h, VDEC_DRV_VIDEO_FORMAT_H264));
	printf("buffer mode... %d\n", lib.setparam(h, VDEC_DRV_SET_TYPE_SET_BUFFER_MODE, &mode, NULL));
	printf("frame type (raster)... %d\n", lib.setparam(h, VDEC_DRV_SET_TYPE_SET_FRAME_BUFFER_TYPE, &fbtype, NULL));
	printf("init... %d\n", lib.init(h, &rb, &seq));
	printf("sequence %lux%lu (display %lux%lu)\n", seq.u4Width, seq.u4Height, seq.u4PicWidth, seq.u4PicHeight);

	/* Режим REF_INT_DISP_EXT: опорные кадры библиотека держит внутри, кадры для показа пишет в НАШИ буферы.  Каждому вызову
	 * Decode отдаётся свободный буфер; кадр на показ приходит через GetParam(DISP_FRAME_BUFFER), буфер, который библиотеке
	 * больше не нужен, через GetParam(FREE_FRAME_BUFFER).  Один и тот же буфер подряд давал "cannot found free node to
	 * keep FB".  TODO(железо): размер строки (SET_CODEC_YUV_STRIDE), порядок показа, изменение размера кадра. */
	enum { NB = 12 };
	struct vbuf pool_fb[NB];
	int is_free[NB];
	uint32_t fb_size = (seq.u4Width * seq.u4Height * 3 / 2 + 4095) & ~4095u;
	int frames = 0, calls = 0, nofree = 0;

	static VDEC_DRV_FRAMEBUF_T fbs[NB];	/* библиотека запоминает УКАЗАТЕЛЬ на структуру кадра: у каждого буфера своя, постоянная */

	for (int i = 0; i < NB; i++) {
		if (alloc_buf(&pool_fb[i], fb_size, !getenv("B8K_VDEC_UNCACHED"))) {	/* кэшируемые: кадры читает процессор */
			perror("буфер кадра");
			return 2;
		}
		memset(&fbs[i], 0, sizeof fbs[i]);
		fbs[i].rBaseAddr = (VAL_MEM_ADDR_T){ pool_fb[i].va, pool_fb[i].pa, pool_fb[i].size };
		fbs[i].u4BufWidth = seq.u4Width;
		fbs[i].u4BufHeight = seq.u4Height;
		is_free[i] = 1;
	}
#define MARK_FREE(addr) do { for (int k = 0; k < NB; k++) if (pool_fb[k].va == (uint32_t)(addr)) is_free[k] = 1; } while (0)

	int flushing = 0;
	long dec_us = 0, copy_us = 0;

	while (calls < 400) {
		int pick = -1;
		VDEC_DRV_MRESULT_T r;
		void *got_fb[1];
		int idle = 1;

		for (int k = 0; k < NB; k++)
			if (is_free[k]) { pick = k; break; }
		if (pick < 0) {
			fprintf(stderr, "нет свободного буфера кадра (вызовов %d)\n", calls);
			nofree = 1;
			break;
		}
		if (au_next < nau) {			/* один кадр за вызов, в начало кольцевого буфера */
			memcpy((void *)(uintptr_t)ring.va, file + aus[au_next].off, aus[au_next].len);
			rb.u4Read = ring.va;
			rb.u4Write = ring.va + aus[au_next].len;
			rb.rBase.u4Size = ring_window(aus[au_next].len, ring.size);
			au_next++;
		} else {
			flushing++;			/* поток кончился: дозвать декодер с пустым входом, пока не перестанет отдавать кадры */
		}
		if (flushing > 4)
			break;
		is_free[pick] = 0;
		struct timespec t0, t1;

		clock_gettime(CLOCK_MONOTONIC, &t0);
		r = lib.decode(h, flushing ? NULL : &rb, &fbs[pick]);
		clock_gettime(CLOCK_MONOTONIC, &t1);
		dec_us += (t1.tv_sec - t0.tv_sec) * 1000000L + (t1.tv_nsec - t0.tv_nsec) / 1000;
		calls++;
		if (calls <= 10)
			printf("вызов %d: r=%d, чтение +%lu из %lu, запись +%lu, буфер %d\n", calls, r, rb.u4Read - ring.va,
			       (unsigned long)got, rb.u4Write - ring.va, pick);
		if (r != VDEC_DRV_MRESULT_OK && r != VDEC_DRV_MRESULT_RESOLUTION_CHANGED) {
			fprintf(stderr, "decode -> %d (вызов %d), остановка\n", r, calls);
			break;
		}
		got_fb[0] = NULL;
		while (lib.getparam(h, VDEC_DRV_GET_TYPE_DISP_FRAME_BUFFER, NULL, got_fb) == VDEC_DRV_MRESULT_OK && got_fb[0]) {
			VDEC_DRV_FRAMEBUF_T *d = got_fb[0];

			if (!frames)
				printf("кадр 0: буфер %lux%lu, показ %lux%lu, строка %lu, тип %lu, статус %lu\n", d->u4BufWidth,
				       d->u4BufHeight, d->u4DispWidth, d->u4DispHeight, d->u4DispPitch, d->u4FrameBufferType,
				       d->u4FrameBufferStatus);
			{
				static uint8_t scratch[4 << 20];
				struct timespec c0, c1;

				clock_gettime(CLOCK_MONOTONIC, &c0);
				for (int k = 0; k < NB; k++)
					if (pool_fb[k].va == d->rBaseAddr.u4VA)
						sync_for_cpu(&pool_fb[k]);
				memcpy(scratch, (void *)(uintptr_t)d->rBaseAddr.u4VA, seq.u4Width * seq.u4Height * 3 / 2);
				clock_gettime(CLOCK_MONOTONIC, &c1);
				copy_us += (c1.tv_sec - c0.tv_sec) * 1000000L + (c1.tv_nsec - c0.tv_nsec) / 1000;
				if (getenv("B8K_VDEC_I420"))
					write_i420(out, scratch, seq.u4Width, seq.u4Height, seq.u4PicWidth, seq.u4PicHeight);
				else
					fwrite(scratch, 1, seq.u4Width * seq.u4Height * 3 / 2, out);
			}
			frames++;
			idle = 0;
			/* Буфер НЕ свободен: показанный кадр остаётся опорным для следующих.  Свободным он становится только когда
			 * библиотека вернёт его через FREE_FRAME_BUFFER (иначе новый кадр пишется поверх опорного, ошибки в P-кадрах). */
			got_fb[0] = NULL;
		}
		while (lib.getparam(h, VDEC_DRV_GET_TYPE_FREE_FRAME_BUFFER, NULL, got_fb) == VDEC_DRV_MRESULT_OK && got_fb[0]) {
			VDEC_DRV_FRAMEBUF_T *d = got_fb[0];

			MARK_FREE(d->rBaseAddr.u4VA);
			got_fb[0] = NULL;
		}
		if (flushing && idle)
			break;
	}
	if (nofree)
		printf("остановка из-за нехватки буферов\n");
	printf("кадров: %d (арена: использовано %zu КБ), в Decode %ld мс на %d вызовов (%ld мкс на вызов), чтение кадра из памяти декодера %ld мкс\n",
	       frames, arena_used_bytes() >> 10, dec_us / 1000, calls, calls ? dec_us / calls : 0L, frames ? copy_us / frames : 0L);
	lib.deinit(h);
	lib.release(h);
	fclose(out);
	return 0;
}

/* --- --stream: H.264 Annex-B со стандартного входа, кадры BGRX на стандартный выход --------------------------------- */
static uint8_t ibuf[8 << 20];			/* вход: несколько кадров подряд */
static size_t ilen;
static int ieof;

/* Вход бывает двух видов, определяется по первому байту: Annex-B (старт-код 00 00 01) или MPEG-TS (sync 0x47 каждые 188
 * байт).  TS нужен потому, что muxer "h264" у ffmpeg без размеров кадра в параметрах потока отказывается писать
 * ("dimensions not set"), а при быстром старте прямой трансляции их ещё нет; muxer mpegts размеров не требует. */
static int in_ts = -1;				/* -1 ещё не знаем, 0 Annex-B, 1 MPEG-TS */
static int ts_pid = -1;				/* PID видео: первый, у кого пакет PES начинается с 00 00 01 E0..EF */
static uint8_t tsbuf[188 * 256];
static size_t tslen;

/* Границы кадров в TS: один PES = один кадр (так пишет ffmpeg).  Кадр закончен, когда набрана длина PES из заголовка или
 * начался следующий PES; если длина 0 (кадр больше 64 КБ) и новых данных долго нет, fill_input() считает кадр законченным
 * сам.  Иначе кадр ждал бы начала следующего: у статичной страницы (Кинопоиск) кадры редки и картинка запаздывала бы. */
static size_t au_q[256];			/* концы законченных кадров во входном буфере, по порядку */
static int au_n;
static int pes_open;
static long pes_left = -1;			/* сколько байт данных ещё ждём в этом PES, -1 длина неизвестна */

static void au_push(size_t end)
{
	if (au_n < (int)(sizeof au_q / sizeof au_q[0]) && end > (au_n ? au_q[au_n - 1] : 0))
		au_q[au_n++] = end;
}

/* Разобрать целые пакеты TS из tsbuf в ibuf (элементарный поток H.264); возвращает число добавленных байт. */
static size_t ts_demux(void)
{
	size_t pos = 0, added = 0;

	while (pos + 188 <= tslen) {
		const uint8_t *p = tsbuf + pos;
		int pid, af, start;
		size_t off;

		if (p[0] != 0x47) {			/* потеря синхронизации: искать следующий 0x47 */
			pos++;
			continue;
		}
		pid = ((p[1] & 0x1f) << 8) | p[2];
		start = p[1] & 0x40;
		af = (p[3] >> 4) & 3;			/* 1 только данные, 2 только адаптация, 3 оба */
		off = 4;
		if (af & 2)
			off += 1 + p[4];
		if (!(af & 1) || off >= 188 || p[1] & 0x80) {	/* без данных, или ошибка транспорта */
			pos += 188;
			continue;
		}
		if (start && off + 9 <= 188 && p[off] == 0 && p[off + 1] == 0 && p[off + 2] == 1 && (p[off + 3] & 0xf0) == 0xe0) {
			if (ts_pid < 0)
				ts_pid = pid;
			if (pid == ts_pid) {
				size_t plen = ((size_t)p[off + 4] << 8) | p[off + 5], hl = p[off + 8];

				if (pes_open)
					au_push(ilen + added);	/* прежний PES кончился: длины не было или не набралась */
				pes_open = 1;
				pes_left = plen ? (long)plen - 3 - (long)hl : -1;
				off += 9 + hl;		/* заголовок PES */
			} else {
				off = 188;
			}
		} else if (pid != ts_pid) {
			off = 188;
		}
		if (off < 188) {
			size_t n = 188 - off;

			if (pes_left >= 0 && (long)n > pes_left)
				n = pes_left;		/* остальное в пакете набивка */
			if (ilen + added + n > sizeof ibuf)
				break;			/* некуда класть: остаток при следующем вызове */
			memcpy(ibuf + ilen + added, p + off, n);
			added += n;
			if (pes_open && pes_left >= 0) {
				pes_left -= n;
				if (pes_left <= 0) {	/* набрана длина PES: кадр целый */
					au_push(ilen + added);
					pes_open = 0;
					pes_left = -1;
				}
			}
		}
		pos += 188;
	}
	memmove(tsbuf, tsbuf + pos, tslen - pos);
	tslen -= pos;
	return added;
}

static int fill_input(void)
{
	ssize_t n;

	if (ieof || ilen >= sizeof ibuf)
		return 0;
	for (;;) {
		uint8_t *dst = in_ts == 1 ? tsbuf + tslen : ibuf + ilen;
		size_t room = in_ts == 1 ? sizeof tsbuf - tslen : sizeof ibuf - ilen;

		if (in_ts == 1 && pes_open && pes_left < 0 && ilen > (au_n ? au_q[au_n - 1] : 0)) {
			struct pollfd pf = { .fd = 0, .events = POLLIN };

			if (poll(&pf, 1, 80) == 0) {	/* PES без длины и тишина: кадр целый */
				au_push(ilen);
				pes_open = 0;
				return 1;
			}
		}
		if (in_ts < 0 && room > sizeof tsbuf)
			room = sizeof tsbuf;		/* первое чтение может оказаться TS: должно влезть в tsbuf */
		do
			n = read(0, dst, room);
		while (n < 0 && errno == EINTR);
		if (n <= 0) {
			ieof = 1;
			return 0;
		}
		if (in_ts < 0)
			in_ts = dst[0] == 0x47;		/* первый байт: TS или Annex-B (00) */
		if (in_ts != 1) {
			ilen += n;
			return 1;
		}
		if (dst != tsbuf + tslen) {		/* первое чтение было прочитано как Annex-B: переложить */
			memcpy(tsbuf + tslen, dst, n);
		}
		tslen += n;
		n = ts_demux();
		if (n) {
			ilen += n;
			return 1;
		}
	}
}

/* Длина первого целого кадра (access unit) во входном буфере; 0 если нужно больше данных (на конце потока: остаток).
 * *has_sps: в кадре есть SPS.  Данные до первого старт-кода выбрасываются. */
static void drop_input(size_t n);

static size_t next_au(int *has_sps)
{
	int have_slice = 0;
	size_t g = 0;

	*has_sps = 0;
	if (in_ts == 1) {				/* границы кадров дал разбор TS */
		size_t e = au_n ? au_q[0] : (ieof ? ilen : 0);

		for (size_t i = 0; i + 3 < e; i++)
			if (ibuf[i] == 0 && ibuf[i + 1] == 0 && ibuf[i + 2] == 1 && (ibuf[i + 3] & 0x1f) == 7) {
				*has_sps = 1;
				break;
			}
		return e;
	}
	while (g + 3 < ilen && !(ibuf[g] == 0 && ibuf[g + 1] == 0 && ibuf[g + 2] == 1))
		g++;
	if (g && g + 3 < ilen)
		drop_input(g > 0 && ibuf[g - 1] == 0 ? g - 1 : g);	/* мусор перед первым старт-кодом */
	for (size_t i = 0; i + 4 < ilen; i++) {
		if (!(ibuf[i] == 0 && ibuf[i + 1] == 0 && ibuf[i + 2] == 1))
			continue;
		size_t sc = (i && ibuf[i - 1] == 0) ? i - 1 : i;
		int type = ibuf[i + 3] & 0x1f, first = (type == 1 || type == 5) && (ibuf[i + 4] & 0x80);
		int starts_au = (type >= 6 && type <= 9) ? have_slice : (first && have_slice);

		if (starts_au)
			return sc;
		if (type == 7)
			*has_sps = 1;
		if (type == 1 || type == 5)
			have_slice = 1;
		i += 2;
	}
	return ieof ? ilen : 0;
}

/* Кадр во входном буфере -> кольцо библиотеки без AUD, SEI и заполнителя (NAL 9, 6, 12): "invalid NALU" на них Init отвергает поток, а ffmpeg и
 * кодеры TS его вставляют в каждый кадр.  Возвращает длину данных в кольце. */
static size_t copy_au(uint8_t *dst, const uint8_t *src, size_t len)
{
	size_t out = 0, i = 0;

	while (i < len) {
		size_t p = i, j;				/* NAL: [i, j), p указывает на байт заголовка после старт-кода */

		while (p < len && src[p] == 0)
			p++;
		if (p < len && src[p] == 1)
			p++;
		j = p + 1;
		while (j + 2 < len && !(src[j] == 0 && src[j + 1] == 0 && src[j + 2] == 1))
			j++;
		if (j + 2 >= len)
			j = len;
		else if (src[j - 1] == 0)
			j--;					/* четырёхбайтный старт-код следующего блока */
		if (j <= i)
			j = i + 1;				/* не зациклиться на мусоре */
		if (p < len && ((src[p] & 0x1f) == 9 || (src[p] & 0x1f) == 6 || (src[p] & 0x1f) == 12)) {
			i = j;					/* AUD, SEI, заполнитель: пропустить целиком */
			continue;
		}
		memcpy(dst + out, src + i, j - i);
		out += j - i;
		i = j;
	}
	return out;
}

static void drop_input(size_t n)
{
	int k = 0;

	memmove(ibuf, ibuf + n, ilen - n);
	ilen -= n;
	for (int i = 0; i < au_n; i++)			/* границы кадров сдвигаются вместе с данными */
		if (au_q[i] > n)
			au_q[k++] = au_q[i] - n;
	au_n = k;
}

static int write_all(int fd, const void *buf, size_t n)
{
	const uint8_t *p = buf;

	while (n) {
		ssize_t w = write(fd, p, n);

		if (w < 0 && errno == EINTR)
			continue;
		if (w <= 0)
			return -1;
		p += w;
		n -= w;
	}
	return 0;
}

/* malloc процесса после hw_open() идёт из арены декодера, которую целиком съедают библиотеки: свои большие буферы берём
 * прямо у системы. */
/* B8K_VDEC_PROF=1: выборка счётчика команд по таймеру процессорного времени, итог по адресам библиотек (куда уходит процессор). */
#include <signal.h>
#include <ucontext.h>

static unsigned long prof_pc[1 << 14], prof_lr[1 << 14];
static volatile int prof_n;

static void prof_handler(int sig, siginfo_t *si, void *ctx)
{
	ucontext_t *uc = ctx;

	if (prof_n < (int)(sizeof prof_pc / sizeof prof_pc[0])) {
		prof_lr[prof_n] = uc->uc_mcontext.arm_lr;
		prof_pc[prof_n++] = uc->uc_mcontext.arm_pc;
	}
}

static void prof_where(const char *maps, unsigned long addr, char *path, size_t n)
{
	const char *l = maps;
	unsigned long lo, hi, off2;

	snprintf(path, n, "?");
	while (l && *l) {
		const char *nl = strchr(l, '\n');

		if (sscanf(l, "%lx-%lx %*s %lx", &lo, &hi, &off2) == 3 && addr >= lo && addr < hi) {
			const char *slash = strchr(l, '/');

			if (slash && nl)
				snprintf(path, n, "%.*s +0x%lx", (int)(nl - slash), slash, addr - lo + off2);
			else
				snprintf(path, n, "[безымянная область] 0x%lx", addr);
			return;
		}
		l = nl ? nl + 1 : NULL;
	}
}

static void prof_start(void)
{
	struct sigaction sa = { .sa_sigaction = prof_handler, .sa_flags = SA_SIGINFO | SA_RESTART };
	struct itimerval it = { { 0, 1000 }, { 0, 1000 } };

	sigaction(SIGPROF, &sa, NULL);
	setitimer(ITIMER_PROF, &it, NULL);
}

static void prof_report(void)
{
	struct itimerval off = { { 0, 0 }, { 0, 0 } };
	char maps[16384], line[256];
	unsigned long top_pc[16] = { 0 };
	int top_n[16] = { 0 };
	FILE *f = fopen("/proc/self/maps", "r");

	setitimer(ITIMER_PROF, &off, NULL);
	fprintf(stderr, "профиль: %d выборок\n", prof_n);
	maps[0] = 0;
	while (f && fgets(line, sizeof line, f) && strlen(maps) + strlen(line) < sizeof maps - 1)
		strcat(maps, line);
	if (f)
		fclose(f);
	/* частоты по адресам с шагом 16 байт */
	for (int i = 0; i < prof_n; i++) {
		unsigned long pc = prof_pc[i] & ~15ul;
		int cnt = 0;

		if (!pc)
			continue;
		for (int j = i; j < prof_n; j++)
			if ((prof_pc[j] & ~15ul) == pc) {
				cnt++;
				prof_pc[j] = 0;
			}
		for (int k = 0; k < 16; k++)
			if (cnt > top_n[k]) {
				for (int m = 15; m > k; m--) {
					top_n[m] = top_n[m - 1];
					top_pc[m] = top_pc[m - 1];
				}
				top_n[k] = cnt;
				top_pc[k] = pc;
				break;
			}
	}
	for (int k = 0; k < 16 && top_n[k]; k++) {
		unsigned long lo, hi, off2;
		char *l = maps, path[200];

		strcpy(path, "?");
		while (l && *l) {
			char *nl = strchr(l, '\n');

			if (sscanf(l, "%lx-%lx %*s %lx", &lo, &hi, &off2) == 3 && top_pc[k] >= lo && top_pc[k] < hi) {
				char *slash = strchr(l, '/');

				if (slash && nl)
					snprintf(path, sizeof path, "%.*s +0x%lx", (int)(nl - slash), slash, top_pc[k] - lo + off2);
				else
					snprintf(path, sizeof path, "[безымянная область] 0x%lx", top_pc[k]);
				break;
			}
			l = nl ? nl + 1 : NULL;
		}
		fprintf(stderr, "  %4d  0x%08lx  %s\n", top_n[k], top_pc[k], path);
	}
	/* кто вызывает: адреса возврата (LR) в порядке частоты */
	fprintf(stderr, "вызывающие (LR):\n");
	for (int rep = 0; rep < 8; rep++) {
		unsigned long best = 0;
		int bestn = 0;
		char path[200];

		for (int i = 0; i < prof_n; i++) {
			int cnt = 0;

			if (!prof_lr[i])
				continue;
			for (int j = i; j < prof_n; j++)
				cnt += prof_lr[j] == prof_lr[i];
			if (cnt > bestn) {
				bestn = cnt;
				best = prof_lr[i];
			}
		}
		if (!bestn)
			break;
		for (int j = 0; j < prof_n; j++)
			if (prof_lr[j] == best)
				prof_lr[j] = 0;
		prof_where(maps, best, path, sizeof path);
		fprintf(stderr, "  %4d  lr=0x%08lx  %s\n", bestn, best, path);
	}
}

static long cpu_us(void)
{
	struct timespec t;

	clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &t);
	return t.tv_sec * 1000000L + t.tv_nsec / 1000;
}

static long wall_us(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec * 1000000L + t.tv_nsec / 1000;
}

static long t_start_us;

static void *anon_alloc(size_t n)
{
	void *p = mmap(NULL, n, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);

	return p == MAP_FAILED ? NULL : p;
}

static int stream_mode(int outfd, int out_w, int out_h)
{
	struct vbuf ring;
	FILE *unused = NULL;

	if (!getenv("B8K_VDEC_CONSENT")) {
		fprintf(stderr, "--stream: B8K_VDEC_CONSENT=1 нужно (запись в регистры декодера)\n");
		return 2;
	}
	if (hw_open(&ring, &unused, NULL, &unused, NULL))
		return 2;

	/* Начало потока: пропустить всё до кадра с SPS (поток TV подключается посреди GOP). */
	size_t first;
	int sps = 0;

	for (;;) {
		first = next_au(&sps);
		if (first && sps)
			break;
		if (first) {
			drop_input(first);
			continue;
		}
		if (!fill_input()) {
			first = next_au(&sps);
			if (first && sps)
				break;
			fprintf(stderr, "stream: нет кадра с SPS во входном потоке\n");
			return 3;
		}
	}
	if (first > RING) {
		fprintf(stderr, "stream: кадр больше кольцевого буфера\n");
		return 3;
	}
	size_t first_n = copy_au((uint8_t *)(uintptr_t)ring.va, ibuf, first);

	VAL_HANDLE_T h = 0;
	VDEC_DRV_RINGBUF_T rb = { .rBase = { ring.va, ring.pa, ring_window(first_n, ring.size) }, .u4Read = ring.va, .u4Write = ring.va + first_n };
	VDEC_DRV_SEQINFO_T seq;
	VDEC_DRV_SET_BUFFER_MODE_T mode = { VDEC_DRV_BUFFER_CONTROL_REF_INT_DISP_EXT };
	VDEC_DRV_VIDEO_FBTYPE_T fbtype = { VDEC_DRV_FBTYPE_YUV420_RS };

	memset(&seq, 0, sizeof seq);
	if (lib.create(&h, VDEC_DRV_VIDEO_FORMAT_H264) || lib.setparam(h, VDEC_DRV_SET_TYPE_SET_BUFFER_MODE, &mode, NULL) ||
	    lib.setparam(h, VDEC_DRV_SET_TYPE_SET_FRAME_BUFFER_TYPE, &fbtype, NULL) || lib.init(h, &rb, &seq)) {
		fprintf(stderr, "stream: не удалось создать или запустить декодер (память: echo 1 > /proc/sys/vm/compact_memory)\n");
		return 4;
	}
	int aw = seq.u4Width, ah = seq.u4Height, dw = seq.u4PicWidth, dh = seq.u4PicHeight;

	if (aw > 1280 || ah > 736 || aw <= 0 || ah <= 0) {	/* больше 720p в арену не помещается: приложение вернётся к программному декодеру */
		fprintf(stderr, "stream: кадр %dx%d больше 1280x720, не поддерживается\n", aw, ah);
		return 5;
	}
	if (!out_w || !out_h) {
		out_w = dw;
		out_h = dh;
	}
	fprintf(stderr, "stream: буфер %dx%d, кадр %dx%d, выход %dx%d BGRX\n", aw, ah, dw, dh, out_w, out_h);

	enum { NB = 18, NB0 = 8 };		/* до 18 буферов (DPB H.264 до 16 кадров), сначала 8, остальные по мере нужды */
	static struct vbuf pool_fb[NB];
	static int is_free[NB];
	static VDEC_DRV_FRAMEBUF_T fbs[NB];
	uint32_t fb_size = (aw * ah * 3 / 2 + 4095) & ~4095u;
	int nb = NB0, rc = 0;

	for (int i = 0; i < NB0; i++) {
		if (alloc_buf(&pool_fb[i], fb_size, 1)) {
			perror("буфер кадра");
			return 4;
		}
		fbs[i].rBaseAddr = (VAL_MEM_ADDR_T){ pool_fb[i].va, pool_fb[i].pa, pool_fb[i].size };
		fbs[i].u4BufWidth = aw;
		fbs[i].u4BufHeight = ah;
		is_free[i] = 1;
	}
	if (fcntl(outfd, F_SETPIPE_SZ, 1 << 20) < 0)	/* канал по умолчанию 64 КБ: кадр 720p это 57 записей и столько же переключений между процессами */
		perror("F_SETPIPE_SZ");
	uint8_t *lin = (out_w == dw && out_h == dh) ? NULL : anon_alloc((size_t)dw * dh * 4);	/* кадр до масштабирования */
	uint8_t *outb = anon_alloc((size_t)out_w * out_h * 4);
	int *xmap = anon_alloc(sizeof(int) * out_w);

	for (int x = 0; x < out_w; x++)
		xmap[x] = (int)((long)x * dw / out_w) * 4;
	if (!outb || !xmap || (!lin && (out_w != dw || out_h != dh))) {
		perror("malloc");
		return 4;
	}

	long dec_cpu = 0, dec_wall = 0, conv_cpu = 0;
	if (getenv("B8K_VDEC_PROF"))
		prof_start();
	int flushing = 0, au_len = (int)first, frames = 0, calls = 0, trace = getenv("B8K_VDEC_TRACE") != NULL;

	for (;;) {
		int pick = -1, idle = 1;
		void *got_fb[1];

		for (int k = 0; k < nb; k++)
			if (is_free[k]) { pick = k; break; }
		if (pick < 0 && nb < NB && !alloc_buf(&pool_fb[nb], fb_size, 1)) {	/* библиотека держит больше кадров, чем думали */
			fbs[nb].rBaseAddr = (VAL_MEM_ADDR_T){ pool_fb[nb].va, pool_fb[nb].pa, pool_fb[nb].size };
			fbs[nb].u4BufWidth = aw;
			fbs[nb].u4BufHeight = ah;
			is_free[nb] = 1;
			pick = nb++;
			fprintf(stderr, "stream: буферов кадра теперь %d\n", nb);
		}
		if (pick < 0) {
			fprintf(stderr, "stream: нет свободного буфера кадра (%d занято библиотекой)\n", nb);
			rc = 6;
			break;
		}
		if (!flushing) {
			if (au_len > RING) {
				drop_input(au_len);	/* аномально большой кадр: пропустить */
				au_len = 0;
			}
			if (au_len) {
				size_t n = copy_au((uint8_t *)(uintptr_t)ring.va, ibuf, au_len);

				rb.u4Read = ring.va;
				rb.u4Write = ring.va + n;
				rb.rBase.u4Size = ring_window(n, ring.size);
				drop_input(au_len);
			}
		}
		if (flushing > 3)
			break;
		is_free[pick] = 0;
		long c0 = cpu_us(), w0 = wall_us();
		VDEC_DRV_MRESULT_T r = lib.decode(h, flushing ? NULL : &rb, &fbs[pick]);

		dec_cpu += cpu_us() - c0;
		dec_wall += wall_us() - w0;

		if (trace && calls < 60)
			fprintf(stderr, "stream: вызов %d, кадр %d байт, буфер %d, r=%d, слив=%d\n", calls, au_len, pick, r, flushing);
		calls++;
		if (r != VDEC_DRV_MRESULT_OK && r != VDEC_DRV_MRESULT_RESOLUTION_CHANGED) {
			fprintf(stderr, "stream: decode -> %d, остановка\n", r);
			break;
		}
		if (r == VDEC_DRV_MRESULT_RESOLUTION_CHANGED) {
			fprintf(stderr, "stream: размер кадра изменился, нужен новый запуск\n");
			break;
		}
		got_fb[0] = NULL;
		while (lib.getparam(h, VDEC_DRV_GET_TYPE_DISP_FRAME_BUFFER, NULL, got_fb) == VDEC_DRV_MRESULT_OK && got_fb[0]) {
			VDEC_DRV_FRAMEBUF_T *d = got_fb[0];

			for (int k = 0; k < NB; k++)
				if (pool_fb[k].va == d->rBaseAddr.u4VA) {
					sync_for_cpu(&pool_fb[k]);	/* буфер остаётся занят до FREE_FRAME_BUFFER (он ещё опорный) */
				}
			if (lin) {
				mt21_to_bgrx((const uint8_t *)(uintptr_t)d->rBaseAddr.u4VA, aw, ah, dw, dh, lin, dw * 4);
				for (int y = 0; y < out_h; y++) {
					const uint8_t *srow = lin + (size_t)((long)y * dh / out_h) * dw * 4;
					uint32_t *drow = (uint32_t *)(outb + (size_t)y * out_w * 4);

					for (int x = 0; x < out_w; x++)
						drow[x] = *(const uint32_t *)(srow + xmap[x]);
				}
			} else {
				long cc = cpu_us();

				mt21_to_bgrx((const uint8_t *)(uintptr_t)d->rBaseAddr.u4VA, aw, ah, dw, dh, outb, dw * 4);
				conv_cpu += cpu_us() - cc;
			}
			if (!frames)
				fprintf(stderr, "stream: первый кадр через %ld мс после запуска\n", (wall_us() - t_start_us) / 1000);
			if (trace && frames < 60) {
				int bi = -1;

				for (int k = 0; k < NB; k++)
					if (pool_fb[k].va == d->rBaseAddr.u4VA)
						bi = k;
				fprintf(stderr, "stream:   показ кадра %d из буфера %d\n", frames, bi);
			}
			if (write_all(outfd, outb, (size_t)out_w * out_h * 4))
				goto done;			/* читатель закрыл канал */
			frames++;
			idle = 0;
			got_fb[0] = NULL;
		}
		while (lib.getparam(h, VDEC_DRV_GET_TYPE_FREE_FRAME_BUFFER, NULL, got_fb) == VDEC_DRV_MRESULT_OK && got_fb[0]) {
			VDEC_DRV_FRAMEBUF_T *d = got_fb[0];

			for (int k = 0; k < NB; k++)
				if (pool_fb[k].va == d->rBaseAddr.u4VA)
					is_free[k] = 1;
			got_fb[0] = NULL;
		}
		if (flushing) {
			flushing += idle;
			continue;
		}
		/* следующий кадр: докачать вход, пока он не окажется целым */
		int dummy;

		for (;;) {
			au_len = (int)next_au(&dummy);
			if (au_len)
				break;
			if (!fill_input()) {
				au_len = (int)next_au(&dummy);
				if (!au_len)
					flushing = 1;
				break;
			}
		}
		if (flushing)
			au_len = 0;
	}
done:
	fprintf(stderr, "stream: кадров %d; Decode: %ld мс стены, %ld мс процессора; преобразование цвета %ld мс процессора\n", frames,
		dec_wall / 1000, dec_cpu / 1000, conv_cpu / 1000);
	if (getenv("B8K_VDEC_PROF"))
		prof_report();
	lib.deinit(h);
	lib.release(h);
	return rc;
}

/* --convtest: преобразование MT21 -> BGRX на случайных данных, NEON против обычного C: расхождение и время. */
static int convtest(void)
{
	enum { AW = 1280, AH = 736, W = 1280, H = 720 };
	static uint8_t src[AW * AH * 3 / 2], a[W * H * 4], b[W * H * 4];
	struct timespec t0, t1;
	long diff_max = 0, diff_sum = 0;
	uint32_t seed = 12345;

	for (size_t i = 0; i < sizeof src; i++) {
		seed = seed * 1664525u + 1013904223u;
		src[i] = (uint8_t)(seed >> 24);
	}
	clock_gettime(CLOCK_MONOTONIC, &t0);
	for (int i = 0; i < 20; i++)
		mt21_to_bgrx_c(src, AW, AH, W, H, a, W * 4);
	clock_gettime(CLOCK_MONOTONIC, &t1);
	printf("C:    %.2f мс на кадр\n", ((t1.tv_sec - t0.tv_sec) * 1e3 + (t1.tv_nsec - t0.tv_nsec) / 1e6) / 20);
	clock_gettime(CLOCK_MONOTONIC, &t0);
	for (int i = 0; i < 20; i++)
		mt21_to_bgrx(src, AW, AH, W, H, b, W * 4);
	clock_gettime(CLOCK_MONOTONIC, &t1);
	printf("NEON: %.2f мс на кадр\n", ((t1.tv_sec - t0.tv_sec) * 1e3 + (t1.tv_nsec - t0.tv_nsec) / 1e6) / 20);
	for (size_t i = 0; i < sizeof a; i++) {
		long d = (long)a[i] - b[i];

		d = d < 0 ? -d : d;
		diff_sum += d;
		if (d > diff_max)
			diff_max = d;
	}
	printf("расхождение: среднее %.3f, максимум %ld\n", (double)diff_sum / sizeof a, diff_max);
	return diff_max > 3;
}

int main(int argc, char **argv)
{
	setvbuf(stdout, NULL, _IONBF, 0);		/* прогон на железе может зависнуть: вывод нужен сразу */
	t_start_us = wall_us();
	const char *mode = argc > 1 ? argv[1] : "--probe";

	if (!strcmp(mode, "--convtest"))
		return convtest();
	int hw = !strcmp(mode, "--hardware"), st = !strcmp(mode, "--stream");
	const char *dir = hw ? (argc > 4 ? argv[4] : DEFAULT_DIR) : (argc > 2 ? argv[2] : DEFAULT_DIR);
	int outfd = 1;

	if (st) {				/* кадры идут в stdout: всё прочее, что печатают мы и библиотеки, в stderr */
		outfd = dup(1);
		dup2(2, 1);
		dir = DEFAULT_DIR;
	}
	if (hw && argc < 4) {
		fprintf(stderr, "usage: B8K_VDEC_CONSENT=1 %s --hardware in.h264 out.yuv [dir]\n", argv[0]);
		return 2;
	}
	printf("b8k-vdec: библиотеки из %s\n", dir);
	if (load_chain(dir))
		return 1;
	printf("  eVDecDrv*: Create %p Init %p Decode %p\n", (void *)lib.create, (void *)lib.init, (void *)lib.decode);
	if (!strcmp(mode, "--probe"))
		return 0;
	if (!strcmp(mode, "--selftest"))
		return selftest() ? 1 : 0;
	if (st)
		return stream_mode(outfd, argc > 3 ? atoi(argv[2]) : 0, argc > 3 ? atoi(argv[3]) : 0);
	if (hw)
		return hardware(argv[2], argv[3]);
	fprintf(stderr, "режимы: --probe | --selftest | --hardware in.h264 out.yuv | --stream [ширина высота]\n");
	return 2;
}
