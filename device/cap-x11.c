// cap-x11：X11 屏幕采集（Kylin / UOS / deepin 的 X11 会话），编码见 rv-enc.c
//
// 用 MIT-SHM 读整个 root 窗口（所有显示器拼起来的整块桌面），XFixes 取光标图像叠加上去。
// 不能走 dmabuf：那是 Wayland wlr-screencopy 的路子，X11 没有对应协议。
//
// X11 没有可靠的“画面变了”通知：开着合成器（比如 ukui-kwin）时 root 窗口每一帧都是整屏 damage。
// 所以定时读，和上一帧逐字节比较，没变就不编码。画面持续不变时降到低频读（省 X 服务器的 CPU，
// 4K 读一帧要 25–35ms），页面有键鼠操作（rv-server 往 stdin 写 'a'）或者画面一变就马上回到全速。
//
// 用法：rv-cap-x11 [-w 宽] [-h 高] [-r 最大帧率] [-q crf] [-t 线程] [-n 不叠加光标]
//       rv-cap-x11 -c：只检查能不能连上 X 服务器并采集（0 能）
#define _GNU_SOURCE
#include <errno.h>
#include <math.h>
#include <poll.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ipc.h>
#include <sys/shm.h>
#include <unistd.h>
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/extensions/XShm.h>
#include <X11/extensions/Xfixes.h>
#include "rv-enc.h"

#define IDLE_FPS 5          // 画面不变时每秒读几次
#define ACTIVE_MS 1500      // 画面变化 / 有输入之后保持全速多久

static Display *dpy;
static Window root;
static XImage *img[2];
static XShmSegmentInfo shm[2];
static size_t img_bytes;
static int x_err;           // 最近一次 X 错误码（同步调用之后检查）

static int on_x_io_error(Display *d) {
	(void)d;
	LOG("X 连接断开（注销了，或者 X 服务器重启了）\n");
	exit(2);
	return 0;
}

static int on_x_error(Display *d, XErrorEvent *e) {
	char buf[128];
	XGetErrorText(d, e->error_code, buf, sizeof buf);
	LOG("X 错误：%s（请求 %d.%d）\n", buf, e->request_code, e->minor_code);
	x_err = e->error_code;
	return 0;
}

static void alloc_img(int i, Visual *vis, int depth) {
	img[i] = XShmCreateImage(dpy, vis, depth, ZPixmap, NULL, &shm[i], rv_src_w, rv_src_h);
	if (!img[i]) rv_die("XShmCreateImage 失败");
	if (img[i]->bits_per_pixel != 32) rv_die("只支持 32 位色深的屏幕");
	img_bytes = (size_t)img[i]->bytes_per_line * img[i]->height;
	shm[i].shmid = shmget(IPC_PRIVATE, img_bytes, IPC_CREAT | 0600);
	if (shm[i].shmid < 0) rv_die("shmget 失败（共享内存上限太小？）");
	shm[i].shmaddr = img[i]->data = shmat(shm[i].shmid, NULL, 0);
	if (shm[i].shmaddr == (void *)-1) rv_die("shmat 失败");
	shm[i].readOnly = False;
	x_err = 0;
	XShmAttach(dpy, &shm[i]);
	XSync(dpy, False);
	shmctl(shm[i].shmid, IPC_RMID, NULL); // 两边都 attach 了，标记删除，进程退出后自动释放
	if (x_err) rv_die("MIT-SHM attach 失败（X 服务器不在本机？）");
}

/* 光标：XFixes 给的是预乘 alpha 的 ARGB，坐标是热点位置 */
static bool have_xfixes;
static struct {
	int x, y, w, h;           // 左上角（已减热点）和尺寸
	unsigned long serial;
	uint32_t *argb;
	size_t cap;
	bool valid;
} cur;
static uint32_t *under;       // 画光标前被盖住的像素，编码完还原
static size_t under_cap;

// 取当前光标，返回位置或形状是否变了
static bool fetch_cursor(void) {
	XFixesCursorImage *ci = XFixesGetCursorImage(dpy);
	if (!ci) return false;
	int x = ci->x - ci->xhot, y = ci->y - ci->yhot;
	bool shape = !cur.valid || ci->cursor_serial != cur.serial || ci->width != cur.w || ci->height != cur.h;
	bool changed = shape || x != cur.x || y != cur.y;
	if (shape) {
		size_t n = (size_t)ci->width * ci->height;
		if (n > cur.cap) {
			free(cur.argb);
			cur.argb = malloc(n * sizeof *cur.argb);
			cur.cap = cur.argb ? n : 0;
		}
		if (cur.argb)
			for (size_t i = 0; i < n; i++) cur.argb[i] = (uint32_t)ci->pixels[i]; // pixels 是 unsigned long 数组
		if (n > under_cap) {
			free(under);
			under = malloc(n * sizeof *under);
			under_cap = under ? n : 0;
		}
		cur.w = ci->width;
		cur.h = ci->height;
		cur.serial = ci->cursor_serial;
	}
	cur.x = x;
	cur.y = y;
	cur.valid = cur.argb && under && (size_t)cur.w * cur.h <= cur.cap;
	XFree(ci);
	return changed;
}

// 光标在屏幕内的部分
static bool cursor_clip(int *x0, int *y0, int *x1, int *y1) {
	if (!cur.valid) return false;
	*x0 = cur.x < 0 ? 0 : cur.x;
	*y0 = cur.y < 0 ? 0 : cur.y;
	*x1 = cur.x + cur.w > rv_src_w ? rv_src_w : cur.x + cur.w;
	*y1 = cur.y + cur.h > rv_src_h ? rv_src_h : cur.y + cur.h;
	return *x0 < *x1 && *y0 < *y1;
}

static void draw_cursor(uint8_t *data, size_t stride) {
	int x0, y0, x1, y1;
	if (!cursor_clip(&x0, &y0, &x1, &y1)) return;
	const int ri = rv_swap_rb ? 0 : 2, bi = rv_swap_rb ? 2 : 0;
	uint32_t *u = under;
	for (int y = y0; y < y1; y++) {
		uint8_t *row = data + (size_t)y * stride;
		const uint32_t *src = cur.argb + (size_t)(y - cur.y) * cur.w;
		for (int x = x0; x < x1; x++) {
			uint8_t *p = row + (size_t)x * 4;
			memcpy(u++, p, 4);
			uint32_t c = src[x - cur.x];
			unsigned a = c >> 24;
			if (!a) continue;
			unsigned k = 255 - a;
			p[ri] = (uint8_t)(((c >> 16) & 0xff) + (p[ri] * k + 127) / 255);
			p[1] = (uint8_t)(((c >> 8) & 0xff) + (p[1] * k + 127) / 255);
			p[bi] = (uint8_t)((c & 0xff) + (p[bi] * k + 127) / 255);
		}
	}
}

static void restore_cursor(uint8_t *data, size_t stride) {
	int x0, y0, x1, y1;
	if (!cursor_clip(&x0, &y0, &x1, &y1)) return;
	const uint32_t *u = under;
	for (int y = y0; y < y1; y++) {
		memcpy(data + (size_t)y * stride + (size_t)x0 * 4, u, (size_t)(x1 - x0) * 4);
		u += x1 - x0;
	}
}

static void check_size(void) {
	XWindowAttributes wa;
	if (XGetWindowAttributes(dpy, root, &wa) && (wa.width != rv_src_w || wa.height != rv_src_h)) {
		LOG("屏幕尺寸变了（%dx%d → %dx%d），退出由上层重启\n", rv_src_w, rv_src_h, wa.width, wa.height);
		exit(0);
	}
}

int main(int argc, char **argv) {
	rv_parse_args(argc, argv);
	XSetIOErrorHandler(on_x_io_error);
	XSetErrorHandler(on_x_error);

	dpy = XOpenDisplay(NULL);
	if (!dpy) rv_die("连不上 X 服务器（DISPLAY / XAUTHORITY 对吗？）");
	int scr = DefaultScreen(dpy);
	root = RootWindow(dpy, scr);
	if (!XShmQueryExtension(dpy)) rv_die("X 服务器没有 MIT-SHM 扩展");
	Visual *vis = DefaultVisual(dpy, scr);
	int depth = DefaultDepth(dpy, scr);
	if (vis->red_mask == 0xff0000 && vis->green_mask == 0xff00 && vis->blue_mask == 0xff)
		rv_swap_rb = false;
	else if (vis->red_mask == 0xff && vis->green_mask == 0xff00 && vis->blue_mask == 0xff0000)
		rv_swap_rb = true;
	else
		rv_die("不认识的像素格式（只支持 24/32 位真彩色）");
	if (rv_check_only) return 0;

	int ev_base, er_base;
	have_xfixes = rv_cursor && XFixesQueryExtension(dpy, &ev_base, &er_base);
	if (rv_cursor && !have_xfixes) LOG("X 服务器没有 XFixes，画面里不画光标\n");

	XWindowAttributes wa;
	XGetWindowAttributes(dpy, root, &wa); // 用 root 的实际尺寸：DisplayWidth 在 xrandr 改分辨率后不更新
	rv_set_size(wa.width, wa.height, 2);
	alloc_img(0, vis, depth);
	alloc_img(1, vis, depth);
	const size_t stride = img[0]->bytes_per_line;
	XSelectInput(dpy, root, StructureNotifyMask);
	rv_cpu_init();
	rv_encoder_start();

	const double interval = 1000.0 / rv_max_fps;
	const double idle_interval = interval > 1000.0 / IDLE_FPS ? interval : 1000.0 / IDLE_FPS;
	int fill = 0, last = -1;  // fill：这次读到哪张；last：上一次编码的画面在哪张（不带光标）
	double now = rv_now_ms(), next_due = now, active_until = now + ACTIVE_MS, last_grab = now;
	double st_t0 = now, st_grab = 0, st_cmp = 0, st_wait = 0, st_conv = 0;
	int st_n = 0, st_reads = 0;

	struct pollfd pfd[2] = {{.fd = ConnectionNumber(dpy), .events = POLLIN}, {.fd = 0, .events = POLLIN}};
	for (;;) {
		while (XPending(dpy)) {
			XEvent e;
			XNextEvent(dpy, &e);
			if (e.type == ConfigureNotify && e.xconfigure.window == root &&
			    (e.xconfigure.width != rv_src_w || e.xconfigure.height != rv_src_h))
				check_size();
		}
		now = rv_now_ms();
		if (now < next_due) {
			int timeout = (int)ceil(next_due - now);
			if (poll(pfd, 2, timeout) < 0 && errno != EINTR) rv_die("poll 失败");
			if (pfd[1].revents && rv_handle_stdin()) {
				// 页面有操作：马上回到全速，下一次读不用等完低频的间隔
				active_until = rv_now_ms() + ACTIVE_MS;
				if (next_due > last_grab + interval) next_due = last_grab + interval;
			}
			continue;
		}

		double t0 = rv_now_ms();
		x_err = 0;
		if (!XShmGetImage(dpy, root, img[fill], 0, 0, AllPlanes)) {
			check_size(); // 尺寸变了会 BadMatch
			rv_die("XShmGetImage 失败");
		}
		double t1 = rv_now_ms();
		bool changed = last < 0 || memcmp(img[fill]->data, img[last]->data, img_bytes) != 0;
		bool cursor_changed = have_xfixes && fetch_cursor();
		double t2 = rv_now_ms();
		last_grab = t0;
		st_reads++;

		if (changed || cursor_changed) {
			if (changed) {
				last = fill;
				fill = 1 - fill;
			}
			// 只是光标动了时 img[last] 和刚读到的一样，直接用它，下次接着往 img[fill] 读
			uint8_t *data = (uint8_t *)img[last]->data;
			int idx = rv_acquire_pic();
			double t3 = rv_now_ms();
			if (have_xfixes) draw_cursor(data, stride);
			rv_cpu_convert(rv_pic(idx), data, stride);
			if (have_xfixes) restore_cursor(data, stride); // 下次比较用的是不带光标的画面
			double t4 = rv_now_ms();
			rv_submit_pic(idx);
			active_until = t4 + ACTIVE_MS;
			st_grab += t1 - t0; st_cmp += t2 - t1; st_wait += t3 - t2; st_conv += t4 - t3; st_n++;
		}

		now = rv_now_ms();
		next_due = t0 + (now < active_until ? interval : idle_interval);
		if (now - st_t0 >= 10000) {
			double enc_ms = rv_take_enc_avg();
			if (st_n)
				LOG("%.1f 帧/秒（读屏 %d 次）；每帧 读屏 %.1f / 比较 %.1f / 等编码线程 %.1f / 转换 %.1f / 编码 %.1f ms%s\n",
				    st_n * 1000.0 / (now - st_t0), st_reads, st_grab / st_n, st_cmp / st_n, st_wait / st_n,
				    st_conv / st_n, enc_ms, rv_enc_detail());
			st_t0 = now; st_grab = st_cmp = st_wait = st_conv = 0; st_n = st_reads = 0;
		}
	}
}
