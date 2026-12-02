// cap-wlr：treeland（deepin 25，L540 这类 Mali GPU 机器）屏幕采集，编码见 rv-enc.c
//
// 采集走 wlr-screencopy 的 dmabuf 路径（shm 路径在 L540 上每帧约 750ms，见 README）：
//   1. 在 /dev/dri/card0 上建 dumb buffer（L540 的 renderD128 只是显示控制器）
//   2. 5.4 内核导出 PRIME 需要 DRM 认证：drmGetMagic 后经 mali_buffer_sharing.auth 让 treeland 代为 drmAuthMagic
//   3. 用隐式 modifier（INVALID）建 wl_buffer；treeland 不宣告 LINEAR
// 之后用 copy_with_damage，画面不变就不出帧。每帧：
//   默认：GPU 缩放 + 转 I420（gpu-conv.c）→ CPU 读回 I420 → x264 zerolatency
//   -C 或 GPU 初始化失败：CPU 读回 XRGB → CPU 缩放 + 转 I420 → x264
//
// 用法：rv-cap-wlr [-w 宽] [-h 高] [-r 最大帧率] [-q crf] [-t 线程] [-n 不叠加光标] [-C 不用 GPU 转换]
//       rv-cap-wlr -c：只检查合成器支不支持（0 支持，5 不支持）
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <poll.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>
#include <linux/dma-buf.h>
#include <wayland-client.h>
#include <xf86drm.h>
#include <drm_fourcc.h>
#include "rv-enc.h"
#include "wlr-screencopy-unstable-v1-client-protocol.h"
#include "linux-dmabuf-unstable-v1-client-protocol.h"
#include "gpu-conv.h"

#define EXIT_UNSUPPORTED 5

/* Wayland */
static struct wl_display *dpy;
static struct wl_output *output;
static struct zwlr_screencopy_manager_v1 *scm;
static struct zwp_linux_dmabuf_v1 *dmabuf;

// mali_buffer_sharing（treeland 由 libtl-malibuf 提供）：只用 auth 请求（opcode 1）
static const struct wl_interface *mbs_types[] = {&wl_buffer_interface, NULL, NULL, NULL, NULL, NULL, NULL, NULL};
static const struct wl_message mbs_requests[] = {{"create_buffer", "niiuuuuh", mbs_types}, {"auth", "u", mbs_types + 1}};
static const struct wl_message mbs_events[] = {{"alloc_device", "s", mbs_types + 1}};
static const struct wl_interface mbs_interface = {"mali_buffer_sharing", 5, 2, mbs_requests, 1, mbs_events};
static struct wl_proxy *mbs;

static void reg_global(void *d, struct wl_registry *r, uint32_t name, const char *iface, uint32_t ver) {
	if (!strcmp(iface, wl_output_interface.name) && !output)
		output = wl_registry_bind(r, name, &wl_output_interface, 1);
	else if (!strcmp(iface, zwlr_screencopy_manager_v1_interface.name))
		scm = wl_registry_bind(r, name, &zwlr_screencopy_manager_v1_interface, ver < 3 ? ver : 3);
	else if (!strcmp(iface, zwp_linux_dmabuf_v1_interface.name))
		dmabuf = wl_registry_bind(r, name, &zwp_linux_dmabuf_v1_interface, 3);
	else if (!strcmp(iface, "mali_buffer_sharing"))
		mbs = wl_registry_bind(r, name, &mbs_interface, ver < 5 ? ver : 5);
}
static void reg_remove(void *d, struct wl_registry *r, uint32_t name) {}
static const struct wl_registry_listener reg_l = {reg_global, reg_remove};

static struct {
	uint32_t dma_fmt, dma_w, dma_h;
	bool has_dma, done, ready, failed;
} fs;

static void f_buffer(void *d, struct zwlr_screencopy_frame_v1 *f, uint32_t fmt, uint32_t w, uint32_t h, uint32_t s) {}
static void f_flags(void *d, struct zwlr_screencopy_frame_v1 *f, uint32_t fl) {}
static void f_ready(void *d, struct zwlr_screencopy_frame_v1 *f, uint32_t a, uint32_t b, uint32_t c) { fs.ready = true; }
static void f_failed(void *d, struct zwlr_screencopy_frame_v1 *f) { fs.failed = true; }
static void f_damage(void *d, struct zwlr_screencopy_frame_v1 *f, uint32_t x, uint32_t y, uint32_t w, uint32_t h) {}
static void f_dmabuf(void *d, struct zwlr_screencopy_frame_v1 *f, uint32_t fmt, uint32_t w, uint32_t h) {
	fs.has_dma = true; fs.dma_fmt = fmt; fs.dma_w = w; fs.dma_h = h;
}
static void f_done(void *d, struct zwlr_screencopy_frame_v1 *f) { fs.done = true; }
static const struct zwlr_screencopy_frame_v1_listener f_l = {
	f_buffer, f_flags, f_ready, f_failed, f_damage, f_dmabuf, f_done};

/* 采集缓冲区 */
static bool use_gpu;          // GPU 转换初始化成功
static int drm_fd = -1;
static struct wl_buffer *wlbuf;
static uint8_t *map;          // dumb buffer 映射（写合并内存，读一遍约 13ms）
static size_t map_size;
static uint32_t map_stride;
static int prime_fd = -1;
static uint8_t *frame;        // CPU 路径：读回到普通内存的 BGRX

static void setup_buffer(void) {
	drm_fd = open("/dev/dri/card0", O_RDWR | O_CLOEXEC);
	if (drm_fd < 0) rv_die("打不开 /dev/dri/card0（用户要在 video 组）");
	drm_magic_t magic;
	if (drmGetMagic(drm_fd, &magic)) rv_die("drmGetMagic 失败");
	wl_proxy_marshal(mbs, 1, magic);
	wl_display_roundtrip(dpy);

	struct drm_mode_create_dumb c = {.width = rv_src_w, .height = rv_src_h, .bpp = 32};
	if (drmIoctl(drm_fd, DRM_IOCTL_MODE_CREATE_DUMB, &c)) rv_die("CREATE_DUMB 失败");
	if (drmPrimeHandleToFD(drm_fd, c.handle, DRM_CLOEXEC | DRM_RDWR, &prime_fd))
		rv_die("PRIME 导出失败（DRM 认证没通过？）");
	struct drm_mode_map_dumb m = {.handle = c.handle};
	if (drmIoctl(drm_fd, DRM_IOCTL_MODE_MAP_DUMB, &m)) rv_die("MAP_DUMB 失败");
	map_size = c.size;
	map_stride = c.pitch;
	map = mmap(NULL, map_size, PROT_READ, MAP_SHARED, drm_fd, m.offset);
	if (map == MAP_FAILED) rv_die("mmap dumb buffer 失败");

	struct zwp_linux_buffer_params_v1 *p = zwp_linux_dmabuf_v1_create_params(dmabuf);
	uint64_t mod = DRM_FORMAT_MOD_INVALID;
	zwp_linux_buffer_params_v1_add(p, prime_fd, 0, 0, map_stride, mod >> 32, mod & 0xffffffff);
	wlbuf = zwp_linux_buffer_params_v1_create_immed(p, rv_src_w, rv_src_h, fs.dma_fmt, 0);
	zwp_linux_buffer_params_v1_destroy(p);

	if (!rv_force_cpu)
		use_gpu = gpu_init(drm_fd, prime_fd, fs.dma_fmt, rv_src_w, rv_src_h, map_stride, rv_out_w, rv_out_h) == 0;
	if (use_gpu) return;
	frame = malloc((size_t)rv_src_w * rv_src_h * 4);
	if (!frame) rv_die("内存不够");
	rv_cpu_init();
}

/* 每帧处理 */
static double st_t0, st_copy, st_read, st_wait, st_conv;
static int st_n;

// 从 dumb buffer 读回普通内存。写合并内存只有大块顺序拷贝快，单线程 memcpy 比多线程分行拷还快
static void readout(void) {
	struct dma_buf_sync s = {.flags = DMA_BUF_SYNC_START | DMA_BUF_SYNC_READ};
	ioctl(prime_fd, DMA_BUF_IOCTL_SYNC, &s);
	if (map_stride == (uint32_t)rv_src_w * 4) {
		memcpy(frame, map, (size_t)map_stride * rv_src_h);
	} else {
		for (int y = 0; y < rv_src_h; y++)
			memcpy(frame + (size_t)y * rv_src_w * 4, map + (size_t)y * map_stride, (size_t)rv_src_w * 4);
	}
	s.flags = DMA_BUF_SYNC_END | DMA_BUF_SYNC_READ;
	ioctl(prime_fd, DMA_BUF_IOCTL_SYNC, &s);
}

// t1→t2 是 readout()（CPU 路径）或 gpu_convert()（GPU 路径）
static void convert_encode(double t_req, double t1, double t2) {
	int idx = rv_acquire_pic();
	double t3 = rv_now_ms();
	x264_image_t *im = &rv_pic(idx)->img;
	if (use_gpu)
		gpu_readout(im->plane[0], im->i_stride[0], im->plane[1], im->i_stride[1], im->plane[2], im->i_stride[2]);
	else
		rv_cpu_convert(rv_pic(idx), frame, (size_t)rv_src_w * 4);
	double t4 = rv_now_ms();
	rv_submit_pic(idx);

	st_copy += t1 - t_req; st_read += t2 - t1; st_wait += t3 - t2; st_conv += t4 - t3; st_n++;
	if (t4 - st_t0 >= 10000) {
		const char *fmt = use_gpu
			? "rv-cap: %.1f 帧/秒；每帧 请求→就绪 %.1f / GPU 转换 %.1f / 等编码线程 %.1f / 读出 I420 %.1f / 编码 %.1f ms%s\n"
			: "rv-cap: %.1f 帧/秒；每帧 请求→就绪 %.1f / 读出 %.1f / 等编码线程 %.1f / 缩放转换 %.1f / 编码 %.1f ms%s\n";
		double enc_ms = rv_take_enc_avg();
		fprintf(stderr, fmt, st_n * 1000.0 / (t4 - st_t0), st_copy / st_n, st_read / st_n, st_wait / st_n,
		        st_conv / st_n, enc_ms, rv_enc_detail());
		st_t0 = t4; st_copy = st_read = st_wait = st_conv = 0; st_n = 0;
	}
}

static struct zwlr_screencopy_frame_v1 *request_frame(bool with_damage) {
	memset(&fs, 0, sizeof fs);
	struct zwlr_screencopy_frame_v1 *fr = zwlr_screencopy_manager_v1_capture_output(scm, rv_cursor, output);
	zwlr_screencopy_frame_v1_add_listener(fr, &f_l, NULL);
	if (with_damage) zwlr_screencopy_frame_v1_copy_with_damage(fr, wlbuf);
	return fr;
}

int main(int argc, char **argv) {
	rv_parse_args(argc, argv);

	dpy = wl_display_connect(NULL);
	if (!dpy) rv_die("连不上 Wayland（WAYLAND_DISPLAY/XDG_RUNTIME_DIR 对吗？）");
	struct wl_registry *reg = wl_display_get_registry(dpy);
	wl_registry_add_listener(reg, &reg_l, NULL);
	wl_display_roundtrip(dpy);
	if (!output || !scm || !dmabuf || !mbs) {
		LOG("合成器缺 %s%s%s%s，这个后端只支持装了 libtl-malibuf 的 treeland\n",
		    output ? "" : "wl_output ", scm ? "" : "wlr-screencopy ", dmabuf ? "" : "linux-dmabuf ",
		    mbs ? "" : "mali_buffer_sharing");
		exit(EXIT_UNSUPPORTED);
	}
	if (rv_check_only) return 0;

	// 第一帧：协商尺寸、建缓冲区和编码器，用不带 damage 的 copy 立刻拿到画面
	// 如果刚亮屏，合成器可能还没把 dmabuf 能力加上，最多重试几次，别让页面反复重连。
	struct zwlr_screencopy_frame_v1 *fr;
	int retry;
	for (retry = 0; retry < 30; retry++) {
		fr = request_frame(false);
		while (!fs.done && !fs.failed)
			if (wl_display_dispatch(dpy) < 0) rv_die("Wayland 连接断开");
		if (fs.failed || !fs.has_dma) {
			const char *msg = "合成器暂时不能采集（屏幕可能在休眠），等亮屏 ...";
			if (retry == 0) rv_notice(msg, true); else LOG("%s\n", msg);
			zwlr_screencopy_frame_v1_destroy(fr);
			poll(NULL, 0, 1000);
			wl_display_dispatch_pending(dpy);
			continue;
		}
		break;
	}
	if (retry >= 30) {
		rv_notice("屏幕一直不能采集，唤醒屏幕后会自动恢复。", true);
		exit(2);
	}
	if (fs.dma_fmt == DRM_FORMAT_XBGR8888 || fs.dma_fmt == DRM_FORMAT_ABGR8888)
		rv_swap_rb = true;
	else if (fs.dma_fmt != DRM_FORMAT_XRGB8888 && fs.dma_fmt != DRM_FORMAT_ARGB8888)
		rv_die("不认识的像素格式（只支持 XRGB/ARGB/XBGR/ABGR 8888）");
	// GPU 转换一个像素装 4 个字节、色度再减半，宽要是 8 的倍数
	rv_set_size(fs.dma_w, fs.dma_h, rv_force_cpu ? 2 : 8);
	setup_buffer();
	rv_encoder_start();
	st_t0 = rv_now_ms();

	double t_req = rv_now_ms();
	zwlr_screencopy_frame_v1_copy(fr, wlbuf);
	bool copying = true, first_frame = true;
	double next_due = 0;
	double interval = 1000.0 / rv_max_fps;

	struct pollfd pfd[2] = {{.fd = wl_display_get_fd(dpy), .events = POLLIN}, {.fd = 0, .events = POLLIN}};
	for (;;) {
		wl_display_dispatch_pending(dpy);
		if (copying && fs.failed) rv_die("采集失败（输出变化？）");
		if (copying && fs.done && !fs.has_dma) rv_die("合成器没有提供 dmabuf 采集");
		if (copying && fs.done && (fs.dma_w != (uint32_t)rv_src_w || fs.dma_h != (uint32_t)rv_src_h))
			rv_die("输出尺寸变了，退出由上层重启");
		if (copying && fs.ready) {
			if (!use_gpu && first_frame) {
				// treeland 发 ready 时它的 GPU 拷贝可能还没写完，Mali 也没挂 dma-buf fence，DMA_BUF_IOCTL_SYNC
				// 等不到；CPU 从上往下读会先读到缓冲区里的旧内容。之后的帧旧内容就是上一帧，看不出来，
				// 第一帧却是缓冲区里原有的别的画面（顶部一条错位的杂色带），丢掉。GPU 路径在 GPU 上排好了序，没这问题。
				first_frame = false;
				zwlr_screencopy_frame_v1_destroy(fr);
				copying = false;
				continue;
			}
			first_frame = false;
			double t1 = rv_now_ms();
			if (use_gpu)
				gpu_convert(); // 返回时 GPU 已读完源缓冲区
			else
				readout();
			double t2 = rv_now_ms();
			zwlr_screencopy_frame_v1_destroy(fr);
			copying = false;
			next_due = t_req + interval;
			bool start_now = rv_now_ms() >= next_due;
			if (start_now) {
				// 帧已读出，缓冲区可以复用：马上发下一帧请求，让合成器的 GPU 拷贝和下面的转换、编码并行。
				// wlroots 在 capture_output 时就已确定 buffer 参数，不等 buffer_done 直接 copy 没问题；
				// 尺寸若变了，后面收到 buffer_done 时会发现并退出。
				fr = request_frame(true);
				wl_display_flush(dpy);
				copying = true;
			}
			double t_prev = t_req;
			if (start_now) t_req = rv_now_ms();
			convert_encode(t_prev, t1, t2);
			continue;
		}
		if (!copying && rv_now_ms() >= next_due) {
			fr = request_frame(true);
			copying = true;
			t_req = rv_now_ms();
		}

		if (wl_display_prepare_read(dpy) != 0) continue;
		wl_display_flush(dpy);
		int timeout = -1;
		if (!copying) {
			timeout = (int)ceil(next_due - rv_now_ms());
			if (timeout < 0) timeout = 0;
		}
		if (poll(pfd, 2, timeout) < 0 && errno != EINTR) {
			wl_display_cancel_read(dpy);
			rv_die("poll 失败");
		}
		if (pfd[0].revents & POLLIN) {
			if (wl_display_read_events(dpy) < 0) rv_die("Wayland 连接断开");
		} else {
			wl_display_cancel_read(dpy);
		}
		if (pfd[0].revents & (POLLERR | POLLHUP)) rv_die("Wayland 连接断开");
		if (pfd[1].revents) rv_handle_stdin();
	}
}
