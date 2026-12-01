// SPDX-License-Identifier: GPL-2.0
/* Кадр декодера MT6589 (формат "MT21", VDEC_DRV_PIXEL_FORMAT_YUV_420_PLANER_MTK) в обычные форматы.
 *
 * Раскладка получена с настоящего железа (кадры тестового ролика, сравнение с ffmpeg):
 *   яркость Y: плитки 16 байт x 32 строки, плитки идут по строкам кадра слева направо, внутри плитки построчно (512 байт);
 *   цвет UV:   чередующиеся пары U,V (как NV12), плитки 16 байт (8 пар) x 16 строк, тот же порядок плиток;
 *   ширина кадра кратна 16, высота кратна 32 (1280x720 хранится как 1280x736, лишние строки внизу не показываются).
 * Здесь только копирование и преобразование цвета (BT.601, ограниченный диапазон, как по умолчанию у swscale). */
#ifndef B8K_MT21_H
#define B8K_MT21_H

#include <stdint.h>
#include <string.h>

/* aw x ah: размеры буфера (кратны 16 и 32), dst_y/dst_uv: линейные плоскости NV12 с шагом pitch (не меньше aw). */
static inline void mt21_to_nv12(const uint8_t *src, int aw, int ah, uint8_t *dst_y, uint8_t *dst_uv, int pitch)
{
	const uint8_t *p = src;

	for (int ty = 0; ty < ah / 32; ty++)
		for (int tx = 0; tx < aw / 16; tx++)
			for (int r = 0; r < 32; r++, p += 16)
				memcpy(dst_y + (size_t)(ty * 32 + r) * pitch + tx * 16, p, 16);
	for (int ty = 0; ty < ah / 32; ty++)
		for (int tx = 0; tx < aw / 16; tx++)
			for (int r = 0; r < 16; r++, p += 16)
				memcpy(dst_uv + (size_t)(ty * 16 + r) * pitch + tx * 16, p, 16);
}

static inline uint8_t mt21_clip(int v)
{
	return v < 0 ? 0 : v > 255 ? 255 : (uint8_t)v;
}

/* Прямо из плиток в BGRX (байты B, G, R, X) без промежуточного NV12; w x h: показываемая часть кадра (кроп сверху слева),
 * dst: строки по dpitch байт.  aw: ширина буфера. */
static inline void mt21_to_bgrx_c(const uint8_t *src, int aw, int ah, int w, int h, uint8_t *dst, int dpitch)
{
	const uint8_t *ysrc = src, *uvsrc = src + (size_t)aw * ah;
	int tiles_x = aw / 16;

	for (int y = 0; y < h; y++) {
		const uint8_t *yrow = ysrc + (size_t)((y / 32) * tiles_x) * 512 + (y % 32) * 16;
		const uint8_t *uvrow = uvsrc + (size_t)(((y / 2) / 16) * tiles_x) * 256 + ((y / 2) % 16) * 16;
		uint8_t *out = dst + (size_t)y * dpitch;

		for (int x = 0; x < w; x++) {
			int yy = yrow[(x / 16) * 512 + (x % 16)];
			const uint8_t *uv = uvrow + (x / 16) * 256 + (((x % 16) / 2) * 2);	/* пара U,V */
			int u = uv[0] - 128, v = uv[1] - 128, c = 298 * (yy - 16) + 128;

			out[4 * x + 0] = mt21_clip((c + 516 * u) >> 8);
			out[4 * x + 1] = mt21_clip((c - 100 * u - 208 * v) >> 8);
			out[4 * x + 2] = mt21_clip((c + 409 * v) >> 8);
			out[4 * x + 3] = 255;
		}
	}
}


#ifdef __ARM_NEON
#include <arm_neon.h>

/* То же на NEON.  Ряд плитки ровно 16 пикселей: 16 байт яркости и 8 пар U,V.  Коэффициенты BT.601 в шестибитной дроби
 * (как в libyuv): R = (74 Y + 102 V - 14240) >> 6, G = (74 Y - 25 U - 52 V + 8672) >> 6, B = (74 Y + 129 U - 17696) >> 6,
 * вычитание с насыщением в беззнаковых 16 битах, сдвиг с насыщением до 8 бит.  Две строки кадра делят строку цвета, поэтому
 * цвет считается один раз на пару строк.  h чётное, w кратно 16. */
static inline void mt21_to_bgrx(const uint8_t *src, int aw, int ah, int w, int h, uint8_t *dst, int dpitch)
{
	const uint8_t *ysrc = src, *uvsrc = src + (size_t)aw * ah;
	const int tiles_x = aw / 16;
	const uint8x8_t k74 = vdup_n_u8(74), k129 = vdup_n_u8(129), k25 = vdup_n_u8(25), k52 = vdup_n_u8(52), k102 = vdup_n_u8(102);
	const uint16x8_t bias_b = vdupq_n_u16(17696 - 32), bias_r = vdupq_n_u16(14240 - 32), off_g = vdupq_n_u16(8672 + 32);
	const uint8x8_t opaque = vdup_n_u8(255);

	for (int y = 0; y < h; y += 2) {
		const uint8_t *yrow0 = ysrc + (size_t)((y / 32) * tiles_x) * 512 + (y % 32) * 16;
		const uint8_t *uvrow = uvsrc + (size_t)((y / 32) * tiles_x) * 256 + ((y / 2) % 16) * 16;
		uint8_t *out0 = dst + (size_t)y * dpitch, *out1 = out0 + dpitch;

		for (int t = 0; t < w / 16; t++) {
			uint8x8x2_t uv = vld2_u8(uvrow + t * 256);
			uint8x8x2_t u2 = vzip_u8(uv.val[0], uv.val[0]), v2 = vzip_u8(uv.val[1], uv.val[1]);
			uint16x8_t ub_lo = vmull_u8(u2.val[0], k129), ub_hi = vmull_u8(u2.val[1], k129);
			uint16x8_t vr_lo = vmull_u8(v2.val[0], k102), vr_hi = vmull_u8(v2.val[1], k102);
			uint16x8_t g_lo = vmlal_u8(vmull_u8(u2.val[0], k25), v2.val[0], k52);
			uint16x8_t g_hi = vmlal_u8(vmull_u8(u2.val[1], k25), v2.val[1], k52);

			for (int row = 0; row < 2; row++) {
				uint8x16_t yv = vld1q_u8(yrow0 + t * 512 + row * 16);
				uint16x8_t y_lo = vmull_u8(vget_low_u8(yv), k74), y_hi = vmull_u8(vget_high_u8(yv), k74);
				uint8x8x4_t px;
				uint8_t *o = row ? out1 : out0;

				px.val[0] = vqshrn_n_u16(vqsubq_u16(vaddq_u16(y_lo, ub_lo), bias_b), 6);
				px.val[1] = vqshrn_n_u16(vqsubq_u16(vaddq_u16(y_lo, off_g), g_lo), 6);
				px.val[2] = vqshrn_n_u16(vqsubq_u16(vaddq_u16(y_lo, vr_lo), bias_r), 6);
				px.val[3] = opaque;
				vst4_u8(o + t * 64, px);
				px.val[0] = vqshrn_n_u16(vqsubq_u16(vaddq_u16(y_hi, ub_hi), bias_b), 6);
				px.val[1] = vqshrn_n_u16(vqsubq_u16(vaddq_u16(y_hi, off_g), g_hi), 6);
				px.val[2] = vqshrn_n_u16(vqsubq_u16(vaddq_u16(y_hi, vr_hi), bias_r), 6);
				vst4_u8(o + t * 64 + 32, px);
			}
		}
	}
}
#else
#define mt21_to_bgrx mt21_to_bgrx_c
#endif

#endif
