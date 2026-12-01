// SPDX-License-Identifier: GPL-2.0
/* Подмена libm4u.so (Android 4.4.2, bionic) для декодера MediaTek на ядре Linux 7.1 без драйвера M4U.
 *
 * Родная libm4u.so говорит с /proc/M4U_device, которого в нашем ядре нет.  Библиотека libvcodec_utility.so выделяет
 * через неё «MVA» (адрес для трансляции M4U).  Наш модуль b8k_vcodec.ko на время LOCKHW переводит порты декодера
 * на физические адреса (биты Virtuality = 0, docs/vdec-port.md), поэтому здесь «MVA» = физический адрес буфера.
 *
 * Откуда берётся физический адрес:
 *   1. реестр: b8k-vdec регистрирует буферы, выделенные из /dev/Vcodec (VCODEC_ALLOC_NON_CACHE_BUFFER): VA, PA, размер;
 *   2. запасной путь: /proc/self/pagemap (нужны права root для PFN) с проверкой, что страницы идут подряд.
 * Если буфер нигде не найден или не непрерывен, возвращается ошибка (-1), а не неверный адрес.
 * Кэш: буферы /dev/Vcodec некэшируемые (coherent), поэтому m4u_cache_sync ничего не делает; буфер, найденный запасным
 * путём, может быть кэшируемым, об этом пишется предупреждение (ARM cacheflush DMA-инвалидацию не делает).
 *
 * Методы класса MTKM4UDrv задаются «ассемблерными» именами (Itanium C++ ABI): this идёт первым аргументом, объект
 * не содержит состояния.  Сборка: build-shim.ps1 (NDK r25c, API 19).  Лог: переменная окружения B8K_M4U_LOG=1.
 */
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define EXPORT __attribute__((visibility("default")))
#define PAGE 4096u
#define MAX_REGIONS 128

struct region {
	uint32_t va, pa, size;
};

static struct region regions[MAX_REGIONS];
static int nregions;
static int logging = -1;
static int warned_cacheable;

static void logf_(const char *fmt, ...)
{
	va_list ap;

	if (logging < 0)
		logging = getenv("B8K_M4U_LOG") != NULL;
	if (!logging)
		return;
	fputs("b8k-m4u: ", stderr);
	va_start(ap, fmt);
	vfprintf(stderr, fmt, ap);
	va_end(ap);
	fputc('\n', stderr);
}

/* Реестр буферов /dev/Vcodec: вызывает b8k-vdec (обычный экспорт, не часть класса). */
EXPORT int b8k_m4u_register(uint32_t va, uint32_t pa, uint32_t size)
{
	if (!size || nregions >= MAX_REGIONS)
		return -1;
	regions[nregions++] = (struct region){ va, pa, size };
	logf_("register va=0x%08x pa=0x%08x size=0x%x", va, pa, size);
	return 0;
}

EXPORT int b8k_m4u_unregister(uint32_t va)
{
	for (int i = 0; i < nregions; i++) {
		if (regions[i].va == va) {
			regions[i] = regions[--nregions];
			return 0;
		}
	}
	return -1;
}

static int from_registry(uint32_t va, uint32_t size, uint32_t *pa)
{
	for (int i = 0; i < nregions; i++) {
		const struct region *r = &regions[i];

		if (va >= r->va && (uint64_t)va + size <= (uint64_t)r->va + r->size) {
			*pa = r->pa + (va - r->va);
			return 0;
		}
	}
	return -1;
}

/* /proc/self/pagemap: бит 63 страница в памяти, биты 0-54 PFN (без root PFN читается нулём). */
static int from_pagemap(uint32_t va, uint32_t size, uint32_t *pa)
{
	int fd = open("/proc/self/pagemap", O_RDONLY);
	uint64_t entry, first = 0;
	uint32_t pages = ((va & (PAGE - 1)) + size + PAGE - 1) / PAGE;
	int rc = -1;

	if (fd < 0)
		return -1;
	for (uint32_t i = 0; i < pages; i++) {
		off_t off = (off_t)((va / PAGE) + i) * 8;

		if (pread(fd, &entry, 8, off) != 8 || !(entry >> 63))
			goto out;
		uint64_t pfn = entry & ((1ull << 55) - 1);

		if (!pfn)
			goto out;			/* нет прав на PFN или страница не выделена */
		if (i == 0)
			first = pfn;
		else if (pfn != first + i)
			goto out;			/* страницы не подряд: декодеру такой буфер не годится */
	}
	*pa = (uint32_t)(first * PAGE) + (va & (PAGE - 1));
	if (!warned_cacheable) {
		warned_cacheable = 1;
		logf_("buffer found by pagemap (not from /dev/Vcodec): it may be cacheable, results can be stale");
	}
	rc = 0;
out:
	close(fd);
	return rc;
}

static int translate(uint32_t va, uint32_t size, uint32_t *pa)
{
	int rc = from_registry(va, size, pa);

	if (rc)
		rc = from_pagemap(va, size, pa);
	logf_("translate va=0x%08x size=0x%x -> %s pa=0x%08x", va, size, rc ? "FAILED" : "ok", rc ? 0 : *pa);
	return rc;
}

/* --- методы класса MTKM4UDrv (имена: Itanium ABI, как в родной libm4u.so) --------------------------- */

EXPORT void shim_ctor(void *self) __asm__("_ZN9MTKM4UDrvC1Ev");
EXPORT void shim_ctor2(void *self) __asm__("_ZN9MTKM4UDrvC2Ev");
EXPORT void shim_dtor(void *self) __asm__("_ZN9MTKM4UDrvD1Ev");
EXPORT void shim_dtor2(void *self) __asm__("_ZN9MTKM4UDrvD2Ev");
void shim_ctor(void *self) { (void)self; }
void shim_ctor2(void *self) { (void)self; }
void shim_dtor(void *self) { (void)self; }
void shim_dtor2(void *self) { (void)self; }

/* m4u_alloc_mva(module, VA, size, security, cache_coherent, *MVA) */
EXPORT int shim_alloc_mva(void *self, int module, uint32_t va, uint32_t size, int security, int coherent, uint32_t *mva)
	__asm__("_ZN9MTKM4UDrv13m4u_alloc_mvaE18M4U_MODULE_ID_ENUMjjiiPj");
int shim_alloc_mva(void *self, int module, uint32_t va, uint32_t size, int security, int coherent, uint32_t *mva)
{
	(void)self; (void)module; (void)security; (void)coherent;
	return mva ? translate(va, size, mva) : -1;
}

EXPORT int shim_register_buffer(void *self, int module, uint32_t va, uint32_t size, int security, int coherent, uint32_t *mva)
	__asm__("_ZN9MTKM4UDrv19m4u_register_bufferE18M4U_MODULE_ID_ENUMjjiiPj");
int shim_register_buffer(void *self, int module, uint32_t va, uint32_t size, int security, int coherent, uint32_t *mva)
{
	return shim_alloc_mva(self, module, va, size, security, coherent, mva);
}

EXPORT int shim_query_mva(void *self, int module, uint32_t va, uint32_t size, uint32_t *mva)
	__asm__("_ZN9MTKM4UDrv13m4u_query_mvaE18M4U_MODULE_ID_ENUMjjPj");
int shim_query_mva(void *self, int module, uint32_t va, uint32_t size, uint32_t *mva)
{
	(void)self; (void)module;
	return mva ? translate(va, size, mva) : -1;
}

/* Всё остальное: нечего делать без M4U, успех. */
#define OK_STUB(fn, label, ...) \
	EXPORT int fn(void *self, ##__VA_ARGS__) __asm__(label); \
	int fn(void *self, ##__VA_ARGS__) { (void)self; return 0; }

#define OK_STUB_P(fn, label, proto, ...) \
	EXPORT int fn proto __asm__(label); \
	int fn proto { __VA_ARGS__; return 0; }

OK_STUB(shim_dealloc_mva, "_ZN9MTKM4UDrv15m4u_dealloc_mvaE18M4U_MODULE_ID_ENUMjjj", int m, uint32_t a, uint32_t b, uint32_t c)
OK_STUB(shim_cache_sync, "_ZN9MTKM4UDrv14m4u_cache_syncE18M4U_MODULE_ID_ENUM19M4U_CACHE_SYNC_ENUMjj", int m, int t, uint32_t a, uint32_t b)
OK_STUB(shim_cache_flush_all, "_ZN9MTKM4UDrv19m4u_cache_flush_allE18M4U_MODULE_ID_ENUM", int m)
OK_STUB(shim_enable, "_ZN9MTKM4UDrv19m4u_enable_m4u_funcE18M4U_MODULE_ID_ENUM", int m)
OK_STUB(shim_disable, "_ZN9MTKM4UDrv20m4u_disable_m4u_funcE18M4U_MODULE_ID_ENUM", int m)
OK_STUB(shim_check_en, "_ZN9MTKM4UDrv16m4u_check_m4u_enE18M4U_MODULE_ID_ENUM", int m)
OK_STUB(shim_config_port, "_ZN9MTKM4UDrv15m4u_config_portEP9_M4U_PORT", void *port)
OK_STUB(shim_config_port_rotator, "_ZN9MTKM4UDrv23m4u_config_port_rotatorEP17_M4U_PORT_ROTATOR", void *port)
OK_STUB(shim_insert_tlb_range, "_ZN9MTKM4UDrv20m4u_insert_tlb_rangeE18M4U_MODULE_ID_ENUMjj23M4U_RANGE_PRIORITY_ENUMj", int m, uint32_t a, uint32_t b, int p, uint32_t n)
OK_STUB(shim_invalid_tlb_range, "_ZN9MTKM4UDrv21m4u_invalid_tlb_rangeE18M4U_MODULE_ID_ENUMjj", int m, uint32_t a, uint32_t b)
OK_STUB(shim_invalid_tlb_all, "_ZN9MTKM4UDrv19m4u_invalid_tlb_allE18M4U_MODULE_ID_ENUM", int m)
OK_STUB(shim_manual_insert_entry, "_ZN9MTKM4UDrv23m4u_manual_insert_entryE18M4U_MODULE_ID_ENUMjb", int m, uint32_t a, int lock)
OK_STUB(shim_insert_wrapped_range, "_ZN9MTKM4UDrv24m4u_insert_wrapped_rangeE18M4U_MODULE_ID_ENUM16M4U_PORT_ID_ENUMjj", int m, int port, uint32_t a, uint32_t b)
OK_STUB(shim_power_on, "_ZN9MTKM4UDrv12m4u_power_onE18M4U_MODULE_ID_ENUM", int m)
OK_STUB(shim_power_off, "_ZN9MTKM4UDrv13m4u_power_offE18M4U_MODULE_ID_ENUM", int m)
OK_STUB(shim_reset_mva_release_tlb, "_ZN9MTKM4UDrv25m4u_reset_mva_release_tlbE18M4U_MODULE_ID_ENUM", int m)
OK_STUB(shim_dump_info, "_ZN9MTKM4UDrv13m4u_dump_infoE18M4U_MODULE_ID_ENUM", int m)
OK_STUB(shim_dump_reg, "_ZN9MTKM4UDrv12m4u_dump_regE18M4U_MODULE_ID_ENUM", int m)
OK_STUB(shim_dump_pagetable, "_ZN9MTKM4UDrv18m4u_dump_pagetableE18M4U_MODULE_ID_ENUMjjj", int m, uint32_t a, uint32_t b, uint32_t c)
OK_STUB(shim_monitor_start, "_ZN9MTKM4UDrv17m4u_monitor_startE16M4U_PORT_ID_ENUM", int port)
OK_STUB(shim_monitor_stop, "_ZN9MTKM4UDrv16m4u_monitor_stopE16M4U_PORT_ID_ENUM", int port)
OK_STUB(shim_print_enable_status, "_ZN9MTKM4UDrv27m4u_print_m4u_enable_statusEv")
OK_STUB(shim_set_reg, "_ZN9MTKM4UDrv11m4u_set_regEjj", uint32_t a, uint32_t b)
OK_STUB(shim_get_reg, "_ZN9MTKM4UDrv11m4u_get_regEj", uint32_t a)

/* Свободная функция m4u_get_module_by_port(M4U_PORT_ID_ENUM): модуль не нужен, 0. */
EXPORT int shim_module_by_port(int port) __asm__("_Z22m4u_get_module_by_port16M4U_PORT_ID_ENUM");
int shim_module_by_port(int port) { (void)port; return 0; }
