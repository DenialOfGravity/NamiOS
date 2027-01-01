/*
 * SYS-04: scale and/or turn an 8-bit NV12 picture on the processor, plane to plane.
 *
 * Camera's preview asks AppleM2ScalerCSCDriver for a quarter turn and a new size in one call, on every frame
 * (2038x1146 -> 1126x2006 in Video mode). The DPU cannot turn a linear surface, and the scaler's general loop goes
 * through RGB pixel by pixel, which took longer than the time between frames. Both sides have the same layout here, so
 * the samples are moved as they are: nearest neighbour, at the same 16.16 positions as the general loop.
 *
 * Plain C++ without kernel headers, so tools/tests/nv12_turn_test.cpp can run it on the PC.
 */
#ifndef NAMI_NV12_TURN_H
#define NAMI_NV12_TURN_H

#include <stdint.h>

struct nami_nv12_turn {
	const uint8_t *srcY, *srcUV;
	uint8_t *dstY, *dstUV;
	uint32_t srcStrideY, srcStrideUV, dstStrideY, dstStrideUV;
	uint32_t srcW, srcH;                    /* whole source picture: reads are clamped to it */
	uint64_t cropX16, cropY16, cropW16, cropH16;    /* source rectangle, 16.16 */
	uint32_t dstX, dstY0, dstW, dstH;       /* destination rectangle, all even */
	bool rot90, flipH, flipV;               /* rot90 = clockwise; the flips apply to the destination */
};

/* One plane; T is a luma sample or a CbCr pair, sub is 0 for luma and 1 for chroma. */
template <typename T> static inline void
nami_nv12_turn_plane(const struct nami_nv12_turn *t, const uint8_t *src, uint32_t srcStride, uint8_t *dst,
    uint32_t dstStride, uint32_t sub)
{
	const uint32_t tile = 16u;
	const uint32_t w = t->dstW >> sub, h = t->dstH >> sub;
	const uint32_t maxX = (t->srcW >> sub) > 0 ? (t->srcW >> sub) - 1u : 0u;
	const uint32_t maxY = (t->srcH >> sub) > 0 ? (t->srcH >> sub) - 1u : 0u;
	const uint32_t shift = 16u + sub;
	const uint64_t stepU = (t->rot90 ? t->cropH16 : t->cropW16) / t->dstW;
	const uint64_t stepV = (t->rot90 ? t->cropW16 : t->cropH16) / t->dstH;

	for (uint32_t ty = 0; ty < h; ty += tile) {
		const uint32_t ey = ty + tile < h ? ty + tile : h;
		for (uint32_t tx = 0; tx < w; tx += tile) {
			const uint32_t nx = tx + tile < w ? tile : w - tx;
			uint32_t along[tile];           /* source column (row when turned) of each destination column */
			for (uint32_t i = 0; i < nx; i++) {
				uint32_t dx = (tx + i) << sub;
				uint32_t ux = t->flipH ? t->dstW - 1u - dx : dx;
				uint64_t p = t->rot90 ? t->cropY16 + (uint64_t)(t->dstW - 1u - ux) * stepU :
				    t->cropX16 + (uint64_t)ux * stepU;
				uint32_t v = (uint32_t)(p >> shift), m = t->rot90 ? maxY : maxX;
				along[i] = v < m ? v : m;
			}
			for (uint32_t cy = ty; cy < ey; cy++) {
				uint32_t dy = cy << sub;
				uint32_t uy = t->flipV ? t->dstH - 1u - dy : dy;
				uint32_t v = (uint32_t)(((t->rot90 ? t->cropX16 : t->cropY16) + (uint64_t)uy * stepV) >> shift);
				uint32_t m = t->rot90 ? maxX : maxY;
				uint32_t across = v < m ? v : m;
				T *d = (T *)(void *)(dst + (uint64_t)((t->dstY0 >> sub) + cy) * dstStride) + (t->dstX >> sub) + tx;
				if (t->rot90) {
					const uint8_t *s = src + (uint64_t)across * sizeof(T);
					for (uint32_t i = 0; i < nx; i++) {
						d[i] = *(const T *)(const void *)(s + (uint64_t)along[i] * srcStride);
					}
				} else {
					const T *s = (const T *)(const void *)(src + (uint64_t)across * srcStride);
					for (uint32_t i = 0; i < nx; i++) {
						d[i] = s[along[i]];
					}
				}
			}
		}
	}
}

static inline void
nami_nv12_turn(const struct nami_nv12_turn *t)
{
	nami_nv12_turn_plane<uint8_t>(t, t->srcY, t->srcStrideY, t->dstY, t->dstStrideY, 0u);
	nami_nv12_turn_plane<uint16_t>(t, t->srcUV, t->srcStrideUV, t->dstUV, t->dstStrideUV, 1u);
}

#endif /* NAMI_NV12_TURN_H */
