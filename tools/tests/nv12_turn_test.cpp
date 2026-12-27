/*
 * SYS-04: host test of the scaler's NV12 turn-and-scale loop (the same header the kernel compiles).
 *   c++ -std=c++17 -O2 -Wall -Wextra -fsanitize=address,undefined -I xnu/src tools/tests/nv12_turn_test.cpp -o /tmp/t && /tmp/t
 * Or run via: python3 tools/tests/test_nv12_turn.py
 * Every case is compared with a plain per-pixel loop written from the scaler's general path, and the bytes around the
 * destination rectangle must stay untouched.
 */
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <vector>
#include "iokit/Kernel/arm/nami/qcom/NamiNv12Turn.h"

struct pic {
	uint32_t w, h, stride;
	std::vector<uint8_t> y, uv;
	pic(uint32_t W, uint32_t H, uint32_t pad) : w(W), h(H), stride(((W + 1) & ~1u) + pad), y(stride * H), uv(stride * ((H + 1) / 2)) {}
};

static int failures, cases;

static void
run(uint32_t sw, uint32_t sh, uint64_t cx, uint64_t cy, uint64_t cw, uint64_t ch, uint32_t dw, uint32_t dh,
    uint32_t dx0, uint32_t dy0, uint32_t rw, uint32_t rh)
{
	pic s(sw, sh, 32), d(dw, dh, 64);
	unsigned r = 12345;
	for (auto &b : s.y) { b = (uint8_t)((r = r * 1103515245u + 12345u) >> 16); }
	for (auto &b : s.uv) { b = (uint8_t)((r = r * 1103515245u + 12345u) >> 16); }
	for (int o = 0; o < 8; o++) {
		bool fh = o & 1, fv = o & 2, rot = o & 4;
		std::fill(d.y.begin(), d.y.end(), 0xa5);
		std::fill(d.uv.begin(), d.uv.end(), 0x5a);
		std::vector<uint8_t> wy = d.y, wuv = d.uv;
		uint64_t stepU = (rot ? ch : cw) / rw, stepV = (rot ? cw : ch) / rh;
		for (uint32_t y = 0; y < rh; y++) {
			uint32_t uy = fv ? rh - 1 - y : y;
			for (uint32_t x = 0; x < rw; x++) {
				uint32_t ux = fh ? rw - 1 - x : x;
				uint64_t fx = rot ? cx + uy * stepV : cx + ux * stepU;
				uint64_t fy = rot ? cy + (rw - 1 - ux) * stepU : cy + uy * stepV;
				uint32_t sx = (uint32_t)(fx >> 16), sy = (uint32_t)(fy >> 16);
				if (sx >= sw) { sx = sw - 1; }
				if (sy >= sh) { sy = sh - 1; }
				wy[(dy0 + y) * d.stride + dx0 + x] = s.y[sy * s.stride + sx];
				if (((x | y) & 1) == 0) {
					uint32_t csx = sx / 2 < sw / 2 ? sx / 2 : sw / 2 - 1, csy = sy / 2 < sh / 2 ? sy / 2 : sh / 2 - 1;
					for (int k = 0; k < 2; k++) {
						wuv[(dy0 + y) / 2 * d.stride + dx0 + x + k] = s.uv[csy * s.stride + csx * 2 + k];
					}
				}
			}
		}
		struct nami_nv12_turn t = { s.y.data(), s.uv.data(), d.y.data(), d.uv.data(), s.stride, s.stride, d.stride, d.stride,
			sw, sh, cx, cy, cw, ch, dx0, dy0, rw, rh, rot, fh, fv };
		auto a = std::chrono::steady_clock::now();
		nami_nv12_turn(&t);
		double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - a).count();
		cases++;
		if (d.y != wy || d.uv != wuv) {
			failures++;
			printf("FAIL %ux%u -> %ux%u orientation %d: luma %s chroma %s\n", sw, sh, rw, rh, o,
			    d.y == wy ? "ok" : "differs", d.uv == wuv ? "ok" : "differs");
		} else if (rw * rh > 1000000 && o == 4) {
			printf("%ux%u -> %ux%u turned: %.1f ms\n", sw, sh, rw, rh, ms);
		}
	}
}

#define F(v) ((uint64_t)((v) * 65536.0))
int
main()
{
	run(2112, 1188, F(37), F(21), F(2038), F(1146), 1126, 2436, 0, 140, 1126, 2006);        /* Camera, Video mode */
	run(2304, 1728, F(41), F(31), F(2222), F(1666), 1126, 2436, 0, 306, 1126, 1504);        /* Camera, Photo mode */
	run(640, 480, 0, 0, F(640), F(480), 480, 640, 0, 0, 480, 640);
	run(64, 48, F(1.5), F(3.25), F(40.75), F(30.5), 100, 90, 10, 6, 70, 34);                /* fractions, enlarging */
	run(65, 47, F(20), F(20), F(45), F(27), 40, 40, 2, 2, 18, 30);                          /* odd size, to the edge */
	run(2, 2, 0, 0, F(2), F(2), 32, 32, 0, 0, 32, 32);
	printf("%d cases, %d failed\n", cases, failures);
	return failures != 0;
}
