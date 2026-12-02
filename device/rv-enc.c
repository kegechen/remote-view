// rv-enc：rv-cap 各采集后端共用的部分，说明见 rv-enc.h
#define _GNU_SOURCE
#include "rv-enc.h"
#include <errno.h>
#include <math.h>
#include <pthread.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#ifdef __aarch64__
#include <arm_neon.h>
#endif
#ifdef HAVE_VAAPI
#include "venc-va.h"
#endif

int rv_req_w, rv_req_h;
const char *rv_encoder_pref = "auto";
int rv_max_fps = 30, rv_crf = 23, rv_threads = 4;
bool rv_cursor = true, rv_force_cpu, rv_check_only;
int rv_src_w, rv_src_h, rv_out_w, rv_out_h;
bool rv_swap_rb;

void rv_die(const char *msg) {
	LOG("%s%s", msg, msg[0] && msg[strlen(msg) - 1] == '\n' ? "" : "\n");
	exit(2);
}

double rv_now_ms(void) {
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec * 1e3 + t.tv_nsec / 1e6;
}

/* 输出：编码线程和主线程都会写，整包加锁 */
static pthread_mutex_t out_mu = PTHREAD_MUTEX_INITIALIZER;

static void write_all(const void *p, size_t n) {
	const uint8_t *b = p;
	while (n) {
		ssize_t r = write(1, b, n);
		if (r < 0) {
			if (errno == EINTR) continue;
			exit(0); // 对端关了管道
		}
		b += r; n -= r;
	}
}

void rv_send_pkt(uint8_t type, uint8_t flags, const void *data, uint32_t len) {
	uint8_t h[8] = {type, flags, 0, 0, len >> 24, len >> 16, len >> 8, len};
	pthread_mutex_lock(&out_mu);
	write_all(h, 8);
	write_all(data, len);
	pthread_mutex_unlock(&out_mu);
}

void rv_notice(const char *msg, bool sticky) {
	LOG("%s\n", msg);
	rv_send_pkt(3, sticky ? 1 : 0, msg, strlen(msg));
}

/* 参数 */
void rv_parse_args(int argc, char **argv) {
	int opt;
	while ((opt = getopt(argc, argv, "w:h:r:q:t:E:nCc")) != -1) {
		switch (opt) {
		case 'E':
			if (strcmp(optarg, "auto") && strcmp(optarg, "x264") && strcmp(optarg, "va")) {
				fprintf(stderr, "-E 只能是 auto、x264 或 va\n");
				exit(1);
			}
			rv_encoder_pref = optarg;
			break;
		case 'w': rv_req_w = atoi(optarg); break;
		case 'h': rv_req_h = atoi(optarg); break;
		case 'r': rv_max_fps = atoi(optarg); break;
		case 'q': rv_crf = atoi(optarg); break;
		case 't': rv_threads = atoi(optarg); break;
		case 'n': rv_cursor = false; break;
		case 'C': rv_force_cpu = true; break;
		case 'c': rv_check_only = true; break;
		default:
			fprintf(stderr, "用法: %s [-w 宽] [-h 高] [-r 最大帧率] [-q crf] [-t 线程] [-E auto|x264|va] "
			                "[-n 不叠加光标] [-C 不用 GPU 转换] [-c 只检查能否采集]\n", argv[0]);
			exit(1);
		}
	}
	if (rv_max_fps < 1) rv_max_fps = 1;
	if (rv_max_fps > 120) rv_max_fps = 120;
	if (rv_threads < 1) rv_threads = 1;
	signal(SIGPIPE, SIG_IGN);
}

void rv_set_size(int src_w, int src_h, int w_align) {
	rv_src_w = src_w;
	rv_src_h = src_h;
	int w = rv_req_w, h = rv_req_h;
	if (!w && !h) {
		w = src_w;
		h = src_h;
		// 4K 之类的大屏原尺寸 CPU 编码跟不上，默认减半；要原尺寸就显式给 --size
		if ((long)src_w * src_h > 2560L * 1600) {
			w = src_w / 2;
			h = src_h / 2;
		}
	} else if (!h) {
		h = (int)lround((double)w * src_h / src_w);
	} else if (!w) {
		w = (int)lround((double)h * src_w / src_h);
	}
	w &= ~(w_align - 1);
	h &= ~1;
	if (w < 16 || h < 16 || w > src_w || h > src_h || w * 3 < src_w || h * 3 < src_h)
		rv_die("输出尺寸只能在源尺寸的 1/3 到 1 倍之间");
	rv_out_w = w;
	rv_out_h = h;
}

/* 面积平均缩放 */
typedef struct { int n, idx[4], w[4]; } taps_t;
static taps_t *taps_x, *taps_y;
static uint16_t *tmp_h;       // 横向缩放中间结果 src_h × out_w × 3
static uint8_t *scaled;       // 缩放后的 BGRX out_w × out_h
static bool need_scale;

static taps_t *make_taps(int S, int D) {
	taps_t *t = calloc(D, sizeof *t);
	double r = (double)S / D;
	for (int i = 0; i < D; i++) {
		double a = i * r, b = (i + 1) * r;
		int sum = 0, best = 0;
		for (int j = (int)floor(a); j < S && j < b && t[i].n < 4; j++) {
			double lo = fmax(a, j), hi = fmin(b, j + 1);
			int w = (int)lround((hi - lo) / r * 256);
			if (w <= 0) continue;
			t[i].idx[t[i].n] = j; t[i].w[t[i].n] = w;
			if (w > t[i].w[best]) best = t[i].n;
			sum += w; t[i].n++;
		}
		t[i].w[best] += 256 - sum; // 舍入误差补到最大的那一项，保证权重和为 256
	}
	return t;
}

static void scale_bgrx(const uint8_t *src, size_t stride) {
	const int src_h = rv_src_h, out_w = rv_out_w, out_h = rv_out_h;
	#pragma omp parallel for num_threads(rv_threads) schedule(static)
	for (int y = 0; y < src_h; y++) {
		const uint8_t *s = src + (size_t)y * stride;
		uint16_t *d = tmp_h + (size_t)y * out_w * 3;
		for (int x = 0; x < out_w; x++) {
			const taps_t *t = &taps_x[x];
			int b = 0, g = 0, r = 0;
			for (int k = 0; k < t->n; k++) {
				const uint8_t *p = s + t->idx[k] * 4;
				b += p[0] * t->w[k]; g += p[1] * t->w[k]; r += p[2] * t->w[k];
			}
			d[x * 3] = b; d[x * 3 + 1] = g; d[x * 3 + 2] = r;
		}
	}
	#pragma omp parallel for num_threads(rv_threads) schedule(static)
	for (int y = 0; y < out_h; y++) {
		const taps_t *t = &taps_y[y];
		uint8_t *d = scaled + (size_t)y * out_w * 4;
		for (int x = 0; x < out_w * 3; x++) {
			int acc = 0;
			for (int k = 0; k < t->n; k++)
				acc += tmp_h[(size_t)t->idx[k] * out_w * 3 + x] * t->w[k];
			d[(x / 3) * 4 + x % 3] = (acc + 32768) >> 16;
		}
	}
}

/* BGRX → I420（BT.709 有限范围） */
// 标量版：处理一对行里 [x0, w) 的像素（NEON 版处理不完的尾巴也用它）
static void i420_rows_scalar(const uint8_t *s0, const uint8_t *s1, uint8_t *y0, uint8_t *y1,
                             uint8_t *u, uint8_t *v, int x0, int w) {
	const int bi = rv_swap_rb ? 2 : 0, ri = rv_swap_rb ? 0 : 2;
	for (int x = x0; x < w; x += 2) {
		int sb = 0, sg = 0, sr = 0;
		const uint8_t *px[4] = {s0 + x * 4, s0 + x * 4 + 4, s1 + x * 4, s1 + x * 4 + 4};
		uint8_t *py[4] = {y0 + x, y0 + x + 1, y1 + x, y1 + x + 1};
		for (int k = 0; k < 4; k++) {
			int b = px[k][bi], g = px[k][1], r = px[k][ri];
			*py[k] = ((47 * r + 157 * g + 16 * b + 128) >> 8) + 16;
			sb += b; sg += g; sr += r;
		}
		u[x / 2] = ((-26 * sr - 87 * sg + 113 * sb + 512) >> 10) + 128;
		v[x / 2] = ((112 * sr - 102 * sg - 10 * sb + 512) >> 10) + 128;
	}
}

#ifdef __aarch64__
static inline uint8x16_t luma16(uint8x16_t r, uint8x16_t g, uint8x16_t b) {
	// Y = ((47R + 157G + 16B + 128) >> 8) + 16，中间值最大 56228，u16 放得下
	uint16x8_t lo = vmull_u8(vget_low_u8(r), vdup_n_u8(47));
	lo = vmlal_u8(lo, vget_low_u8(g), vdup_n_u8(157));
	lo = vmlal_u8(lo, vget_low_u8(b), vdup_n_u8(16));
	uint16x8_t hi = vmull_high_u8(r, vdupq_n_u8(47));
	hi = vmlal_high_u8(hi, g, vdupq_n_u8(157));
	hi = vmlal_high_u8(hi, b, vdupq_n_u8(16));
	return vaddq_u8(vcombine_u8(vrshrn_n_u16(lo, 8), vrshrn_n_u16(hi, 8)), vdupq_n_u8(16));
}

// 一次处理两行各 16 个像素
static int i420_rows_neon(const uint8_t *s0, const uint8_t *s1, uint8_t *y0, uint8_t *y1,
                          uint8_t *u, uint8_t *v, int w) {
	const int bi = rv_swap_rb ? 2 : 0, ri = rv_swap_rb ? 0 : 2;
	int x = 0;
	for (; x + 16 <= w; x += 16) {
		uint8x16x4_t a = vld4q_u8(s0 + x * 4), c = vld4q_u8(s1 + x * 4);
		vst1q_u8(y0 + x, luma16(a.val[ri], a.val[1], a.val[bi]));
		vst1q_u8(y1 + x, luma16(c.val[ri], c.val[1], c.val[bi]));
		// 2×2 求平均（≤255），再按有符号 16 位算色度，范围在 ±28815 内不会溢出
		int16x8_t r = vreinterpretq_s16_u16(vrshrq_n_u16(vpadalq_u8(vpaddlq_u8(a.val[ri]), c.val[ri]), 2));
		int16x8_t g = vreinterpretq_s16_u16(vrshrq_n_u16(vpadalq_u8(vpaddlq_u8(a.val[1]), c.val[1]), 2));
		int16x8_t b = vreinterpretq_s16_u16(vrshrq_n_u16(vpadalq_u8(vpaddlq_u8(a.val[bi]), c.val[bi]), 2));
		int16x8_t cu = vmlsq_n_s16(vmlsq_n_s16(vmulq_n_s16(b, 113), g, 87), r, 26);
		int16x8_t cv = vmlsq_n_s16(vmlsq_n_s16(vmulq_n_s16(r, 112), g, 102), b, 10);
		vst1_u8(u + x / 2, vqmovun_s16(vaddq_s16(vrshrq_n_s16(cu, 8), vdupq_n_s16(128))));
		vst1_u8(v + x / 2, vqmovun_s16(vaddq_s16(vrshrq_n_s16(cv, 8), vdupq_n_s16(128))));
	}
	return x;
}
#endif

static void bgrx_to_i420(x264_picture_t *pic, const uint8_t *src, size_t stride) {
	const int w = rv_out_w, h = rv_out_h;
	uint8_t *Y = pic->img.plane[0], *U = pic->img.plane[1], *V = pic->img.plane[2];
	int ys = pic->img.i_stride[0], us = pic->img.i_stride[1], vs = pic->img.i_stride[2];
	#pragma omp parallel for num_threads(rv_threads) schedule(static)
	for (int y = 0; y < h; y += 2) {
		const uint8_t *s0 = src + (size_t)y * stride, *s1 = s0 + stride;
		uint8_t *y0 = Y + (size_t)y * ys, *y1 = y0 + ys;
		uint8_t *u = U + (size_t)(y / 2) * us, *v = V + (size_t)(y / 2) * vs;
		int x0 = 0;
#ifdef __aarch64__
		x0 = i420_rows_neon(s0, s1, y0, y1, u, v, w);
#endif
		i420_rows_scalar(s0, s1, y0, y1, u, v, x0, w);
	}
}

/* 正好缩小一半（4K 屏默认如此）：缩放和转 I420 一步做完。每个输出像素是源 2×2 的平均，色度是源 4×4 的平均 */
// 标量版：处理输出的一对行里 [x0, w) 的像素；s0..s3 是对应的 4 行源
static void half_rows_scalar(const uint8_t *s0, const uint8_t *s1, const uint8_t *s2, const uint8_t *s3,
                             uint8_t *y0, uint8_t *y1, uint8_t *u, uint8_t *v, int x0, int w) {
	const int bi = rv_swap_rb ? 2 : 0, ri = rv_swap_rb ? 0 : 2;
	for (int x = x0; x < w; x += 2) {
		int sb = 0, sg = 0, sr = 0;
		for (int k = 0; k < 4; k++) {
			int ox = x + (k & 1);
			const uint8_t *a = (k < 2 ? s0 : s2) + ox * 8, *c = (k < 2 ? s1 : s3) + ox * 8;
			int b = (a[bi] + a[4 + bi] + c[bi] + c[4 + bi] + 2) >> 2;
			int g = (a[1] + a[5] + c[1] + c[5] + 2) >> 2;
			int r = (a[ri] + a[4 + ri] + c[ri] + c[4 + ri] + 2) >> 2;
			(k < 2 ? y0 : y1)[ox] = ((47 * r + 157 * g + 16 * b + 128) >> 8) + 16;
			sb += b; sg += g; sr += r;
		}
		u[x / 2] = ((-26 * sr - 87 * sg + 113 * sb + 512) >> 10) + 128;
		v[x / 2] = ((112 * sr - 102 * sg - 10 * sb + 512) >> 10) + 128;
	}
}

#ifdef __aarch64__
// 两行源（各 32 个像素）→ 一行输出的 16 个像素，某个通道
static inline uint8x16_t half16(uint8x16_t a_lo, uint8x16_t a_hi, uint8x16_t c_lo, uint8x16_t c_hi) {
	return vcombine_u8(vrshrn_n_u16(vpadalq_u8(vpaddlq_u8(a_lo), c_lo), 2),
	                   vrshrn_n_u16(vpadalq_u8(vpaddlq_u8(a_hi), c_hi), 2));
}

// 一次处理输出两行各 16 个像素（源 4 行各 32 个像素）
static int half_rows_neon(const uint8_t *s0, const uint8_t *s1, const uint8_t *s2, const uint8_t *s3,
                          uint8_t *y0, uint8_t *y1, uint8_t *u, uint8_t *v, int w) {
	const int bi = rv_swap_rb ? 2 : 0, ri = rv_swap_rb ? 0 : 2;
	int x = 0;
	for (; x + 16 <= w; x += 16) {
		const size_t o = (size_t)x * 8;
		uint8x16x4_t a0 = vld4q_u8(s0 + o), a1 = vld4q_u8(s0 + o + 64);
		uint8x16x4_t b0 = vld4q_u8(s1 + o), b1 = vld4q_u8(s1 + o + 64);
		uint8x16x4_t c0 = vld4q_u8(s2 + o), c1 = vld4q_u8(s2 + o + 64);
		uint8x16x4_t d0 = vld4q_u8(s3 + o), d1 = vld4q_u8(s3 + o + 64);
		uint8x16_t r0 = half16(a0.val[ri], a1.val[ri], b0.val[ri], b1.val[ri]);
		uint8x16_t g0 = half16(a0.val[1], a1.val[1], b0.val[1], b1.val[1]);
		uint8x16_t bb0 = half16(a0.val[bi], a1.val[bi], b0.val[bi], b1.val[bi]);
		uint8x16_t r1 = half16(c0.val[ri], c1.val[ri], d0.val[ri], d1.val[ri]);
		uint8x16_t g1 = half16(c0.val[1], c1.val[1], d0.val[1], d1.val[1]);
		uint8x16_t bb1 = half16(c0.val[bi], c1.val[bi], d0.val[bi], d1.val[bi]);
		vst1q_u8(y0 + x, luma16(r0, g0, bb0));
		vst1q_u8(y1 + x, luma16(r1, g1, bb1));
		int16x8_t r = vreinterpretq_s16_u16(vrshrq_n_u16(vpadalq_u8(vpaddlq_u8(r0), r1), 2));
		int16x8_t g = vreinterpretq_s16_u16(vrshrq_n_u16(vpadalq_u8(vpaddlq_u8(g0), g1), 2));
		int16x8_t b = vreinterpretq_s16_u16(vrshrq_n_u16(vpadalq_u8(vpaddlq_u8(bb0), bb1), 2));
		int16x8_t cu = vmlsq_n_s16(vmlsq_n_s16(vmulq_n_s16(b, 113), g, 87), r, 26);
		int16x8_t cv = vmlsq_n_s16(vmlsq_n_s16(vmulq_n_s16(r, 112), g, 102), b, 10);
		vst1_u8(u + x / 2, vqmovun_s16(vaddq_s16(vrshrq_n_s16(cu, 8), vdupq_n_s16(128))));
		vst1_u8(v + x / 2, vqmovun_s16(vaddq_s16(vrshrq_n_s16(cv, 8), vdupq_n_s16(128))));
	}
	return x;
}
#endif

static void half_to_i420(x264_picture_t *pic, const uint8_t *src, size_t stride) {
	const int w = rv_out_w, h = rv_out_h;
	uint8_t *Y = pic->img.plane[0], *U = pic->img.plane[1], *V = pic->img.plane[2];
	int ys = pic->img.i_stride[0], us = pic->img.i_stride[1], vs = pic->img.i_stride[2];
	#pragma omp parallel for num_threads(rv_threads) schedule(static)
	for (int y = 0; y < h; y += 2) {
		const uint8_t *s0 = src + (size_t)y * 2 * stride, *s1 = s0 + stride, *s2 = s1 + stride, *s3 = s2 + stride;
		uint8_t *y0 = Y + (size_t)y * ys, *y1 = y0 + ys;
		uint8_t *u = U + (size_t)(y / 2) * us, *v = V + (size_t)(y / 2) * vs;
		int x0 = 0;
#ifdef __aarch64__
		x0 = half_rows_neon(s0, s1, s2, s3, y0, y1, u, v, w);
#endif
		half_rows_scalar(s0, s1, s2, s3, y0, y1, u, v, x0, w);
	}
}

static bool half;

void rv_cpu_init(void) {
	need_scale = rv_out_w != rv_src_w || rv_out_h != rv_src_h;
	half = rv_out_w * 2 == rv_src_w && rv_out_h * 2 == rv_src_h;
	if (!need_scale || half || taps_x) return;
	taps_x = make_taps(rv_src_w, rv_out_w);
	taps_y = make_taps(rv_src_h, rv_out_h);
	tmp_h = malloc((size_t)rv_src_h * rv_out_w * 3 * sizeof *tmp_h);
	scaled = malloc((size_t)rv_out_w * rv_out_h * 4);
	if (!tmp_h || !scaled) rv_die("内存不够");
}

void rv_cpu_convert(x264_picture_t *pic, const uint8_t *src, size_t stride) {
	if (half) {
		half_to_i420(pic, src, stride);
	} else if (need_scale) {
		scale_bgrx(src, stride);
		bgrx_to_i420(pic, scaled, (size_t)rv_out_w * 4);
	} else {
		bgrx_to_i420(pic, src, stride);
	}
}

/* 编码线程 */
static x264_t *enc;       // x264 编码器；用 VA-API 硬件编码时是 NULL
#ifdef HAVE_VAAPI
static va_enc_t *vaenc;   // VA-API 编码器；用 x264 时是 NULL
#endif
static x264_picture_t pics[2]; // 两种编码器共用：存 I420 图（用 VA-API 时编码线程转成 NV12 传给显卡后就还回来）
static pthread_mutex_t enc_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t enc_cv = PTHREAD_COND_INITIALIZER;
static int enc_pending = -1;  // 等编码的图
static int enc_using = -1;    // 正在编码的图
static int last_filled = -1;  // 最近一次交给编码线程的图
static bool idr_next;
static double st_enc_sum;     // 编码耗时统计（受 enc_mu 保护）
static int st_enc_n;
static double st_va_up, st_va_sub, st_va_wait; // VA-API 编码耗时拆分（受 enc_mu 保护）
static char enc_detail[128];

static bool have_work(void) {
	// 有新图就编新图；画面静止时收到关键帧请求，就把最近一张重编成 IDR
	return enc_pending >= 0 || (idr_next && last_filled >= 0);
}

#ifdef HAVE_VAAPI
// 取出硬件里最早那帧的码流发出去（不拿锁时调用）
static void va_collect_send(void) {
	const uint8_t *bs;
	bool key;
	double t0 = rv_now_ms();
	int n = va_enc_collect(vaenc, &bs, &key);
	if (n < 0) rv_die("VA-API 取码流失败");
	if (n > 0) rv_send_pkt(2, key ? 1 : 0, bs, n);
	double up, sub, wait;
	va_enc_take_timing(vaenc, &up, &sub, &wait); // 在编码线程里取，再在锁里累加，不和主线程抢
	pthread_mutex_lock(&enc_mu);
	st_enc_sum += rv_now_ms() - t0;
	st_enc_n++;
	st_va_up += up;
	st_va_sub += sub;
	st_va_wait += wait;
	pthread_mutex_unlock(&enc_mu);
}
#endif

static void *enc_main(void *arg) {
	(void)arg;
	int64_t pts = 0;
	pthread_mutex_lock(&enc_mu);
	for (;;) {
#ifdef HAVE_VAAPI
		// VA-API：一帧交给显卡后就把图还给主线程。已经有下一张等着时先把它也交上去再取码流（流水线，
		// 显卡不停）；没有就马上取，不为凑流水线多等
		if (vaenc && va_enc_inflight(vaenc) > 0 && (!have_work() || va_enc_inflight(vaenc) >= VA_ENC_DEPTH)) {
			pthread_mutex_unlock(&enc_mu);
			va_collect_send();
			pthread_mutex_lock(&enc_mu);
			continue;
		}
#endif
		while (!have_work())
			pthread_cond_wait(&enc_cv, &enc_mu);
		int idx = enc_pending >= 0 ? enc_pending : last_filled;
		enc_pending = -1;
		enc_using = idx;
		bool idr = idr_next;
		idr_next = false;
		pthread_cond_broadcast(&enc_cv);
		pthread_mutex_unlock(&enc_mu);

		double t0 = rv_now_ms();
		x264_picture_t *pic = &pics[idx];
#ifdef HAVE_VAAPI
		if (vaenc) {
			if (va_enc_submit(vaenc, pic->img.plane[0], pic->img.i_stride[0], pic->img.plane[1], pic->img.i_stride[1],
			                  pic->img.plane[2], pic->img.i_stride[2], idr) < 0)
				rv_die("VA-API 编码失败");
			pthread_mutex_lock(&enc_mu);
			enc_using = -1;
			st_enc_sum += rv_now_ms() - t0; // 编码耗时 = 交给显卡 + 取码流（见 va_collect_send）
			pthread_cond_broadcast(&enc_cv);
			continue;
		}
#endif
		x264_picture_t out;
		x264_nal_t *nals;
		int nnal;
		pic->i_pts = pts++;
		pic->i_type = idr ? X264_TYPE_IDR : X264_TYPE_AUTO;
		int n = x264_encoder_encode(enc, &nals, &nnal, pic, &out);
		if (n < 0) rv_die("x264_encoder_encode 失败");
		if (n > 0) rv_send_pkt(2, out.b_keyframe ? 1 : 0, nals[0].p_payload, n); // 同一次调用的 NAL 在内存里连续
		double t1 = rv_now_ms();

		pthread_mutex_lock(&enc_mu);
		enc_using = -1;
		st_enc_sum += t1 - t0;
		st_enc_n++;
		pthread_cond_broadcast(&enc_cv);
	}
	return NULL;
}

int rv_acquire_pic(void) {
	pthread_mutex_lock(&enc_mu);
	int idx = last_filled < 0 ? 0 : 1 - last_filled;
	while (enc_using == idx || enc_pending == idx)
		pthread_cond_wait(&enc_cv, &enc_mu);
	pthread_mutex_unlock(&enc_mu);
	return idx;
}

x264_picture_t *rv_pic(int idx) {
	return &pics[idx];
}

void rv_submit_pic(int idx) {
	pthread_mutex_lock(&enc_mu);
	while (enc_pending >= 0) // 上一张还没被取走就等，保证顺序，也是对编码速度的背压
		pthread_cond_wait(&enc_cv, &enc_mu);
	enc_pending = idx;
	last_filled = idx;
	pthread_cond_broadcast(&enc_cv);
	pthread_mutex_unlock(&enc_mu);
}

void rv_request_idr(void) {
	pthread_mutex_lock(&enc_mu);
	idr_next = true;
	pthread_cond_broadcast(&enc_cv);
	pthread_mutex_unlock(&enc_mu);
}

double rv_take_enc_avg(void) {
	pthread_mutex_lock(&enc_mu);
	double avg = st_enc_n ? st_enc_sum / st_enc_n : 0;
	enc_detail[0] = 0;
#ifdef HAVE_VAAPI
	if (vaenc && st_enc_n)
		snprintf(enc_detail, sizeof enc_detail, "（显卡：转 NV12 上传 %.1f / 提交 %.1f / 等硬件出码流 %.1f ms）",
		         st_va_up / st_enc_n, st_va_sub / st_enc_n, st_va_wait / st_enc_n);
#endif
	st_enc_sum = st_va_up = st_va_sub = st_va_wait = 0;
	st_enc_n = 0;
	pthread_mutex_unlock(&enc_mu);
	return avg;
}

const char *rv_enc_detail(void) {
	return enc_detail;
}

// 打开 x264，从它的 SPS 取 profile/constraint/level，拼成 WebCodecs 的 codec 串
static void open_x264(char codec[32]) {
	x264_param_t p;
	if (x264_param_default_preset(&p, "ultrafast", "zerolatency") < 0) rv_die("x264 preset 失败");
	p.i_width = rv_out_w;
	p.i_height = rv_out_h;
	p.i_csp = X264_CSP_I420;
	p.i_fps_num = rv_max_fps;
	p.i_fps_den = 1;
	p.i_threads = rv_threads;
	p.i_keyint_max = X264_KEYINT_MAX_INFINITE; // 走 TCP 不丢包；新连接重启进程，解码出错时浏览器发 'k'
	p.b_annexb = 1;
	p.b_repeat_headers = 1;
	p.rc.i_rc_method = X264_RC_CRF;
	p.rc.f_rf_constant = rv_crf;
	p.vui.i_colorprim = 1;  // BT.709
	p.vui.i_transfer = 1;
	p.vui.i_colmatrix = 1;
	p.vui.b_fullrange = 0;
	p.i_log_level = X264_LOG_WARNING;
	enc = x264_encoder_open(&p);
	if (!enc) rv_die("x264_encoder_open 失败");

	x264_nal_t *nals;
	int nnal;
	snprintf(codec, 32, "avc1.42E028");
	x264_encoder_headers(enc, &nals, &nnal);
	for (int i = 0; i < nnal; i++) {
		if (nals[i].i_type != NAL_SPS) continue;
		const uint8_t *s = nals[i].p_payload;
		int k = 0;
		while (k < nals[i].i_payload && s[k] == 0) k++; // 跳过起始码
		k++;                                             // 0x01
		if (k + 3 < nals[i].i_payload)
			snprintf(codec, 32, "avc1.%02X%02X%02X", s[k + 1], s[k + 2], s[k + 3]);
	}
}

void rv_encoder_start(void) {
	// 两张 I420 图两种编码器共用（用 VA-API 时在编码线程里转成 NV12 再传给显卡）
	for (int i = 0; i < 2; i++)
		if (x264_picture_alloc(&pics[i], X264_CSP_I420, rv_out_w, rv_out_h) < 0) rv_die("x264_picture_alloc 失败");

	char codec[32];
	char encdesc[160] = "x264（CPU）";
	const char *encid = "x264";
	bool use_va = false;
#ifdef HAVE_VAAPI
	if (strcmp(rv_encoder_pref, "x264") != 0) {
		// 固定量化取 crf-3：Kylin RX550（Mesa VCE）上同一桌面帧对比，qp 20 的清晰度才和 x264 crf 23 相当
		// （x264 的 I 帧本来就比 crf 低约 3 个量化级），码流仍只有 x264 的一半左右；crf+3 文字明显发糊
		int qp = rv_crf - 3;
		if (qp < 1) qp = 1;
		if (qp > 51) qp = 51;
		vaenc = va_enc_open(rv_out_w, rv_out_h, rv_max_fps, qp, getenv("RV_VA_DEVICE"));
		if (vaenc) {
			use_va = true;
			snprintf(codec, sizeof codec, "%s", va_enc_codec(vaenc));
			snprintf(encdesc, sizeof encdesc, "VA-API 硬件编码（%s，qp=%d）", va_enc_driver(vaenc), qp);
			encid = "va";
		} else if (!strcmp(rv_encoder_pref, "va")) {
			rv_die("指定了 -E va，但 VA-API 硬件编码用不了（原因见上面）");
		} else {
			LOG("VA-API 硬件编码用不了，改用 x264\n");
		}
	}
#else
	if (!strcmp(rv_encoder_pref, "va")) rv_die("这个 rv-cap 编译时没带 VA-API（缺 libva 开发包）");
#endif
	if (!use_va) open_x264(codec);

	char js[256];
	int n = snprintf(js, sizeof js,
	                 "{\"type\":\"config\",\"codec\":\"%s\",\"w\":%d,\"h\":%d,\"srcw\":%d,\"srch\":%d,\"enc\":\"%s\"}",
	                 codec, rv_out_w, rv_out_h, rv_src_w, rv_src_h, encid);
	rv_send_pkt(1, 0, js, n);
	LOG("编码 %dx%d（源 %dx%d）codec=%s 最大 %d 帧/秒 crf=%d 线程=%d 编码器=%s\n",
	    rv_out_w, rv_out_h, rv_src_w, rv_src_h, codec, rv_max_fps, rv_crf, rv_threads, encdesc);

	pthread_t th;
	if (pthread_create(&th, NULL, enc_main, NULL)) rv_die("建编码线程失败");
	pthread_detach(th);
}

/* stdin 命令 */
bool rv_handle_stdin(void) {
	char buf[64];
	ssize_t n = read(0, buf, sizeof buf);
	if (n < 0 && (errno == EINTR || errno == EAGAIN)) return false;
	if (n <= 0) exit(0);
	bool activity = false;
	for (ssize_t i = 0; i < n; i++) {
		if (buf[i] == 'k')
			rv_request_idr(); // 画面静止时编码线程会把最近一张重编成 IDR
		else if (buf[i] == 'a')
			activity = true;
		else if (buf[i] == 'q')
			exit(0);
	}
	return activity;
}
