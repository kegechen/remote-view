// venc-va：VA-API 的 H.264 硬件编码。接口说明见 venc-va.h。
//
// 照 Mesa（radeonsi / VCE）的行为写的，别的 VA-API 驱动（Intel iHD 等）按标准用法也应该能跑：
//   · 驱动自己写 SPS/PPS，只在 frame_num == 0 的 IDR 前面写，所以 IDR 的 frame_num 必须是 0
//   · Mesa 靠第一次收到的序列参数才创建编码器，且拿 intra_idr_period 做除数，不能填 0
//   · CQP 模式下量化值只看 pic_init_qp，slice_qp_delta 会被忽略
//   · 参考帧由驱动自己管，参考帧表里只要给出上一帧 CurrPic 的 surface id
#define _GNU_SOURCE
#include "venc-va.h"
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <va/va.h>
#include <va/va_drm.h>
#include <va/va_enc_h264.h>
#if defined(__ARM_NEON)
#include <arm_neon.h>
#endif

#define VLOG(...) fprintf(stderr, "rv-cap: VA-API: " __VA_ARGS__)

static double now_ms(void) {
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec * 1e3 + ts.tv_nsec / 1e6;
}

// 最多同时有几帧交给了硬件还没取码流。Mesa 的 VCE（Tonga 之后、单参考帧）是“双实例”：
// 两帧一起提交时两个实例并行编，连着交两帧再取，吞吐比一帧一帧来高
#define VA_DEPTH VA_ENC_DEPTH
#define VA_NREC (VA_DEPTH + 1) // 重建面：在编的每帧一张，再加上它们参考的上一帧

struct va_enc {
	int fd;
	VADisplay dpy;
	VAConfigID cfg;
	VAContextID ctx;
	int w, h, aw, ah, mbw, mbh; // aw/ah：对齐到 16 的编码尺寸（surface 和 context 用它），多出来的靠 SPS 裁剪
	int fps, qp, level;
	VASurfaceID in[VA_DEPTH], rec[VA_NREC];
	VABufferID coded[VA_DEPTH]; // 和 in[] 一一对应
	VAImage img;     // NV12 暂存图（vaDeriveImage 不能用时）
	void *img_ptr;   // 暂存图的映射，一直保持映射
	int derive;      // vaDeriveImage 能不能用：-1 还没试过，0 不能，1 能
	// 状态
	int max_fn;    // frame_num 回绕的上限（2^log2_max_frame_num，从驱动写的 SPS 里读）
	int frame_num; // 上一帧的 frame_num
	int prev_rec;  // 上一帧用的重建面下标，-1 = 还没编过
	// 已提交、还没取码流的帧（按提交顺序），槽位 = in[] / coded[] 的下标
	int q_head, q_n;
	bool q_idr[VA_DEPTH];
	char codec[16];
	char driver[96];
	uint8_t *out;
	size_t out_cap;
	// 驱动写的 SPS（NAL，不含起始码）和补了 VUI 的版本；sps_new_n == 0 表示不用换
	uint8_t sps_orig[64], sps_new[128];
	size_t sps_orig_n, sps_new_n;
	// 耗时统计
	double t_up, t_sub, t_wait;
	int t_n;
};

static void err_cb(void *ctx, const char *msg) {
	(void)ctx;
	fprintf(stderr, "rv-cap: libva：%s", msg); // msg 自带换行
}
static void info_cb(void *ctx, const char *msg) {
	(void)ctx;
	(void)msg;
}

// 按帧尺寸和帧率选最小的 H.264 level
static int pick_level(int mbs, int fps) {
	static const struct { int level, max_fs; long max_mbps; } t[] = {
		{30, 1620, 40500},    {31, 3600, 108000},  {32, 5120, 216000},  {40, 8192, 245760},
		{42, 8704, 522240},   {50, 22080, 589824}, {51, 36864, 983040}, {52, 36864, 2073600},
	};
	for (size_t i = 0; i < sizeof t / sizeof t[0]; i++)
		if (mbs <= t[i].max_fs && (long)mbs * fps <= t[i].max_mbps) return t[i].level;
	return 52;
}

/* ---- 从驱动写的 SPS 里读 profile / level / frame_num 位数 ---- */
typedef struct { const uint8_t *p; size_t nbits, pos; } br_t;
static int br_bit(br_t *b) {
	if (b->pos >= b->nbits) return 0;
	int v = (b->p[b->pos >> 3] >> (7 - (b->pos & 7))) & 1;
	b->pos++;
	return v;
}
static uint32_t br_bits(br_t *b, int n) {
	uint32_t v = 0;
	while (n-- > 0) v = v << 1 | br_bit(b);
	return v;
}
static uint32_t br_ue(br_t *b) {
	int z = 0;
	while (!br_bit(b) && z < 32 && b->pos < b->nbits) z++;
	return (uint32_t)((1ull << z) - 1 + br_bits(b, z));
}

// 在 Annex B 码流里找第一个 type 类型的 NAL：*hdr 是 NAL 头那个字节的下标，*end 是下一个起始码的开头（或码流末尾）
static bool find_nal(const uint8_t *s, size_t n, int type, size_t *hdr, size_t *end) {
	for (size_t i = 0; i + 3 < n; i++) {
		if (s[i] || s[i + 1] || s[i + 2] != 1 || (s[i + 3] & 0x1f) != type) continue;
		size_t k = i + 3;
		while (k + 2 < n && !(s[k] == 0 && s[k + 1] == 0 && s[k + 2] == 1)) k++;
		if (k + 2 >= n) k = n;
		else if (k > i + 3 && s[k - 1] == 0) k--; // 4 字节起始码的第一个 0
		*hdr = i + 3;
		*end = k;
		return true;
	}
	return false;
}

// NAL 负载（不含头字节）去掉防竞争字节，得到 RBSP。返回长度，放不下返回 0
static size_t unescape(const uint8_t *s, size_t n, uint8_t *dst, size_t cap) {
	size_t m = 0;
	for (size_t k = 0; k < n; k++) {
		if (m >= 2 && dst[m - 1] == 0 && dst[m - 2] == 0 && s[k] == 3) continue;
		if (m >= cap) return 0;
		dst[m++] = s[k];
	}
	return m;
}

typedef struct {
	int profile, cons, level, log2_fn, max_ref;
	size_t vui_bit; // vui_parameters_present_flag 在 RBSP 里的位置（第几位）
	bool has_vui;
} sps_info_t;

// 解析 SPS 的 RBSP（不含 NAL 头）。只认 Baseline/Main 这类没有色度格式字段的 profile
static bool parse_sps_rbsp(const uint8_t *raw, size_t m, sps_info_t *si) {
	br_t b = {raw, m * 8, 0};
	si->profile = (int)br_bits(&b, 8);
	si->cons = (int)br_bits(&b, 8);
	si->level = (int)br_bits(&b, 8);
	br_ue(&b); // seq_parameter_set_id
	switch (si->profile) {
	case 100: case 110: case 122: case 244: case 44: case 83: case 86: case 118: case 128: case 138: case 139: case 134: case 135:
		return false; // High 系列在这里多一串字段，我们只出 Baseline，用不到
	}
	si->log2_fn = (int)br_ue(&b) + 4;
	int poc_type = (int)br_ue(&b);
	if (poc_type == 0) br_ue(&b); // log2_max_pic_order_cnt_lsb_minus4
	else if (poc_type != 2) return false;
	si->max_ref = (int)br_ue(&b);
	br_bit(&b); // gaps_in_frame_num_value_allowed_flag
	br_ue(&b);  // pic_width_in_mbs_minus1
	br_ue(&b);  // pic_height_in_map_units_minus1
	if (!br_bit(&b)) br_bit(&b); // frame_mbs_only_flag；为 0 时还有 mb_adaptive_frame_field_flag
	br_bit(&b); // direct_8x8_inference_flag
	if (br_bit(&b)) // frame_cropping_flag
		for (int i = 0; i < 4; i++) br_ue(&b);
	si->vui_bit = b.pos;
	si->has_vui = br_bit(&b);
	// br_bit 读过头只会返回 0、不前进：VUI 标志后面至少还有停止位，借此判断 SPS 没被截断
	return si->vui_bit + 2 <= b.nbits && si->log2_fn >= 4 && si->log2_fn <= 16;
}

// 在 Annex B 码流里找 SPS 并解析
static bool parse_sps(const uint8_t *s, size_t n, sps_info_t *si) {
	size_t h, end;
	uint8_t raw[64];
	if (!find_nal(s, n, 7, &h, &end)) return false;
	size_t m = unescape(s + h + 1, end - h - 1, raw, sizeof raw);
	return m >= 4 && parse_sps_rbsp(raw, m, si);
}

/* ---- 给驱动写的 SPS 补 VUI ----
 * Mesa 20 的 VCE 写的 SPS 完全没有 VUI。没有 bitstream_restriction 时，浏览器（Chromium 的 H.264 解码器）
 * 按 DPB 大小预留重排，要攒 4 帧才出第一帧——画面静止时页面一直黑着。所以照 x264 的做法补上：
 * max_num_reorder_frames = 0（马上出帧），颜色写明 BT.709 有限范围（和 rv-enc 的 RGB→YUV 转换一致）。 */
typedef struct { uint8_t *p; size_t cap, pos; } bw_t; // pos 以位计
static void bw_bit(bw_t *w, int v) {
	if ((w->pos >> 3) >= w->cap) { w->pos++; return; }
	uint8_t m = 0x80 >> (w->pos & 7);
	w->p[w->pos >> 3] = v ? w->p[w->pos >> 3] | m : w->p[w->pos >> 3] & ~m;
	w->pos++;
}
static void bw_bits(bw_t *w, uint32_t v, int n) {
	while (n-- > 0) bw_bit(w, (v >> n) & 1);
}
static void bw_ue(bw_t *w, uint32_t v) {
	v++;
	int len = 0;
	for (uint32_t t = v; t > 1; t >>= 1) len++;
	bw_bits(w, 0, len);
	bw_bits(w, v, len + 1);
}

// nal 指向 SPS 的 NAL 头字节，n 是 NAL 长度。成功时 dst 里是加了 VUI 的新 NAL（含头字节、已加防竞争字节）
static bool sps_add_vui(const uint8_t *nal, size_t n, uint8_t *dst, size_t cap, size_t *dn) {
	uint8_t raw[64], rb[96];
	size_t m = n > 1 ? unescape(nal + 1, n - 1, raw, sizeof raw) : 0;
	sps_info_t si;
	if (m < 4 || !parse_sps_rbsp(raw, m, &si) || si.has_vui) return false;
	memset(rb, 0, sizeof rb);
	bw_t w = {rb, sizeof rb, 0};
	for (size_t i = 0; i < si.vui_bit; i++) bw_bit(&w, (raw[i >> 3] >> (7 - (i & 7))) & 1); // 原样抄到 VUI 标志之前
	bw_bit(&w, 1);     // vui_parameters_present_flag
	bw_bit(&w, 0);     // aspect_ratio_info_present_flag
	bw_bit(&w, 0);     // overscan_info_present_flag
	bw_bit(&w, 1);     // video_signal_type_present_flag
	bw_bits(&w, 5, 3); //   video_format：未指定
	bw_bit(&w, 0);     //   video_full_range_flag：有限范围
	bw_bit(&w, 1);     //   colour_description_present_flag
	bw_bits(&w, 1, 8); //     colour_primaries：BT.709
	bw_bits(&w, 1, 8); //     transfer_characteristics：BT.709
	bw_bits(&w, 1, 8); //     matrix_coefficients：BT.709
	bw_bit(&w, 0);     // chroma_loc_info_present_flag
	bw_bit(&w, 0);     // timing_info_present_flag
	bw_bit(&w, 0);     // nal_hrd_parameters_present_flag
	bw_bit(&w, 0);     // vcl_hrd_parameters_present_flag
	bw_bit(&w, 0);     // pic_struct_present_flag
	bw_bit(&w, 1);     // bitstream_restriction_flag
	bw_bit(&w, 1);     //   motion_vectors_over_pic_boundaries_flag
	bw_ue(&w, 0);      //   max_bytes_per_pic_denom：不限
	bw_ue(&w, 0);      //   max_bits_per_mb_denom：不限
	bw_ue(&w, 15);     //   log2_max_mv_length_horizontal
	bw_ue(&w, 15);     //   log2_max_mv_length_vertical
	bw_ue(&w, 0);      //   max_num_reorder_frames：不重排
	bw_ue(&w, si.max_ref > 1 ? si.max_ref : 1); // max_dec_frame_buffering
	bw_bit(&w, 1);     // rbsp_stop_one_bit
	while (w.pos & 7) bw_bit(&w, 0);
	if (w.pos > sizeof rb * 8) return false;
	size_t rn = w.pos >> 3, o = 0;
	if (cap < 1 + rn * 3 / 2 + 1) return false;
	dst[o++] = nal[0];
	int zeros = 0;
	for (size_t i = 0; i < rn; i++) { // 加防竞争字节：连续两个 0 后面跟 0~3 时插一个 3
		if (zeros >= 2 && rb[i] <= 3) {
			dst[o++] = 3;
			zeros = 0;
		}
		dst[o++] = rb[i];
		zeros = rb[i] ? 0 : zeros + 1;
	}
	*dn = o;
	return true;
}

/* ---- I420 → NV12，写进 surface ---- */
static void uv_interleave(uint8_t *dst, const uint8_t *u, const uint8_t *v, int n) {
	int i = 0;
#if defined(__ARM_NEON)
	for (; i + 16 <= n; i += 16) {
		uint8x16x2_t t = {{vld1q_u8(u + i), vld1q_u8(v + i)}};
		vst2q_u8(dst + 2 * i, t);
	}
#endif
	for (; i < n; i++) {
		dst[2 * i] = u[i];
		dst[2 * i + 1] = v[i];
	}
}

// 建一张常驻的 NV12 暂存图（系统内存），vaDeriveImage 不能用时靠 vaPutImage 传给显卡
static bool make_staging(va_enc_t *e) {
	int nf = vaMaxNumImageFormats(e->dpy);
	VAImageFormat *fmts = calloc(nf, sizeof *fmts);
	if (!fmts) return false;
	bool ok = false;
	if (vaQueryImageFormats(e->dpy, fmts, &nf) == VA_STATUS_SUCCESS) {
		for (int i = 0; i < nf && !ok; i++) {
			if (fmts[i].fourcc != VA_FOURCC_NV12) continue;
			ok = vaCreateImage(e->dpy, &fmts[i], e->aw, e->ah, &e->img) == VA_STATUS_SUCCESS &&
			     vaMapBuffer(e->dpy, e->img.buf, &e->img_ptr) == VA_STATUS_SUCCESS;
		}
	}
	free(fmts);
	if (!ok) VLOG("建 NV12 暂存图失败\n");
	return ok;
}

static bool put_nv12(va_enc_t *e, VASurfaceID s, const uint8_t *y, size_t ys, const uint8_t *u, size_t us,
                     const uint8_t *v, size_t vs) {
	VAImage dimg, *img = NULL;
	void *p = NULL;
	bool derived = false;
	if (e->derive != 0) {
		VAStatus st = vaDeriveImage(e->dpy, s, &dimg);
		if (st == VA_STATUS_SUCCESS) {
			if (dimg.format.fourcc == VA_FOURCC_NV12 && vaMapBuffer(e->dpy, dimg.buf, &p) == VA_STATUS_SUCCESS) {
				derived = true;
				img = &dimg;
			} else {
				vaDestroyImage(e->dpy, dimg.image_id);
			}
		} else if (e->derive < 0) {
			VLOG("vaDeriveImage 不能用（%s），改用 vaPutImage\n", vaErrorStr(st));
		}
		e->derive = derived;
	}
	if (!derived) {
		if (!e->img_ptr && !make_staging(e)) return false;
		img = &e->img;
		p = e->img_ptr;
	}
	uint8_t *d0 = (uint8_t *)p + img->offsets[0], *d1 = (uint8_t *)p + img->offsets[1];
	int cw = e->w / 2, ch = e->h / 2, acw = e->aw / 2, ach = e->ah / 2;
	for (int r = 0; r < e->ah; r++) {
		const uint8_t *src = y + (size_t)(r < e->h ? r : e->h - 1) * ys; // 对齐多出来的行重复最后一行
		uint8_t *dst = d0 + (size_t)r * img->pitches[0];
		memcpy(dst, src, e->w);
		for (int c = e->w; c < e->aw; c++) dst[c] = src[e->w - 1];
	}
	for (int r = 0; r < ach; r++) {
		int sr = r < ch ? r : ch - 1;
		uint8_t *dst = d1 + (size_t)r * img->pitches[1];
		uv_interleave(dst, u + (size_t)sr * us, v + (size_t)sr * vs, cw);
		for (int c = cw; c < acw; c++) {
			dst[2 * c] = u[(size_t)sr * us + cw - 1];
			dst[2 * c + 1] = v[(size_t)sr * vs + cw - 1];
		}
	}
	if (derived) {
		vaUnmapBuffer(e->dpy, dimg.buf);
		vaDestroyImage(e->dpy, dimg.image_id);
		return true;
	}
	VAStatus st = vaPutImage(e->dpy, s, e->img.image_id, 0, 0, e->aw, e->ah, 0, 0, e->aw, e->ah);
	if (st != VA_STATUS_SUCCESS) {
		VLOG("vaPutImage 失败：%s\n", vaErrorStr(st));
		return false;
	}
	return true;
}

static void pic_invalid(VAPictureH264 *p) {
	memset(p, 0, sizeof *p);
	p->picture_id = VA_INVALID_SURFACE;
	p->flags = VA_PICTURE_H264_INVALID;
}

static VABufferID mkbuf(va_enc_t *e, VABufferType t, unsigned size, void *data) {
	VABufferID id;
	return vaCreateBuffer(e->dpy, e->ctx, t, size, 1, data, &id) == VA_STATUS_SUCCESS ? id : VA_INVALID_ID;
}

int va_enc_inflight(const va_enc_t *e) { return e->q_n; }

int va_enc_submit(va_enc_t *e, const uint8_t *y, size_t ys, const uint8_t *u, size_t us, const uint8_t *v,
                  size_t vs, bool idr) {
	if (e->q_n >= VA_DEPTH) {
		VLOG("已经有 %d 帧在编，先取码流再交新的\n", e->q_n);
		return -1;
	}
	double t0 = now_ms();
	bool first = e->prev_rec < 0;
	if (first) idr = true;
	int slot = (e->q_head + e->q_n) % VA_DEPTH;
	VASurfaceID in = e->in[slot];
	if (!put_nv12(e, in, y, ys, u, us, v, vs)) return -1;
	double t1 = now_ms();

	int fn = idr ? 0 : (e->frame_num + 1) % e->max_fn;
	int cur_rec = first ? 0 : (e->prev_rec + 1) % VA_NREC;
	int poc = 2 * fn;

	VAEncSequenceParameterBufferH264 seq;
	memset(&seq, 0, sizeof seq);
	seq.seq_parameter_set_id = 0;
	seq.level_idc = e->level;
	seq.intra_period = 1024; // 不能是 0：Mesa 拿它做除数。实际只在要求时才出 IDR
	seq.intra_idr_period = 1024;
	seq.ip_period = 1; // 没有 B 帧
	seq.max_num_ref_frames = 1;
	seq.picture_width_in_mbs = e->mbw;
	seq.picture_height_in_mbs = e->mbh;
	seq.seq_fields.bits.chroma_format_idc = 1;
	seq.seq_fields.bits.frame_mbs_only_flag = 1;
	seq.seq_fields.bits.direct_8x8_inference_flag = 1;
	seq.seq_fields.bits.log2_max_frame_num_minus4 = 4;
	seq.seq_fields.bits.pic_order_cnt_type = 2; // 输出顺序 = 解码顺序，不用写 POC
	if (e->aw != e->w || e->ah != e->h) {
		seq.frame_cropping_flag = 1;
		seq.frame_crop_right_offset = (e->aw - e->w) / 2;
		seq.frame_crop_bottom_offset = (e->ah - e->h) / 2;
	}
	seq.num_units_in_tick = 1;
	seq.time_scale = 2 * e->fps; // Mesa 取 time_scale/2 作帧率

	VAEncPictureParameterBufferH264 pic;
	memset(&pic, 0, sizeof pic);
	pic.CurrPic.picture_id = e->rec[cur_rec];
	pic.CurrPic.frame_idx = fn;
	pic.CurrPic.TopFieldOrderCnt = pic.CurrPic.BottomFieldOrderCnt = poc;
	for (int i = 0; i < 16; i++) pic_invalid(&pic.ReferenceFrames[i]);
	if (!idr) {
		VAPictureH264 *r = &pic.ReferenceFrames[0];
		r->picture_id = e->rec[e->prev_rec];
		r->frame_idx = e->frame_num;
		r->flags = VA_PICTURE_H264_SHORT_TERM_REFERENCE;
		r->TopFieldOrderCnt = r->BottomFieldOrderCnt = 2 * e->frame_num;
	}
	pic.coded_buf = e->coded[slot];
	pic.frame_num = fn;
	pic.pic_init_qp = e->qp;
	pic.pic_fields.bits.idr_pic_flag = idr;
	pic.pic_fields.bits.reference_pic_flag = 1;
	pic.pic_fields.bits.deblocking_filter_control_present_flag = 1;

	VAEncSliceParameterBufferH264 sl;
	memset(&sl, 0, sizeof sl);
	sl.macroblock_address = 0;
	sl.num_macroblocks = e->mbw * e->mbh;
	sl.macroblock_info = VA_INVALID_ID;
	sl.slice_type = idr ? 2 : 0; // I / P
	sl.pic_order_cnt_lsb = poc;
	for (int i = 0; i < 32; i++) {
		pic_invalid(&sl.RefPicList0[i]);
		pic_invalid(&sl.RefPicList1[i]);
	}
	if (!idr) sl.RefPicList0[0] = pic.ReferenceFrames[0];

	VABufferID bufs[3];
	int nb = 0;
	bool ok = true;
	if (idr) {
		bufs[nb] = mkbuf(e, VAEncSequenceParameterBufferType, sizeof seq, &seq);
		ok &= bufs[nb++] != VA_INVALID_ID;
	}
	bufs[nb] = mkbuf(e, VAEncPictureParameterBufferType, sizeof pic, &pic);
	ok &= bufs[nb++] != VA_INVALID_ID;
	bufs[nb] = mkbuf(e, VAEncSliceParameterBufferType, sizeof sl, &sl);
	ok &= bufs[nb++] != VA_INVALID_ID;

	VAStatus st = VA_STATUS_ERROR_OPERATION_FAILED;
	if (ok) {
		st = vaBeginPicture(e->dpy, e->ctx, in);
		if (st == VA_STATUS_SUCCESS) {
			st = vaRenderPicture(e->dpy, e->ctx, bufs, nb);
			if (st == VA_STATUS_SUCCESS) st = vaEndPicture(e->dpy, e->ctx);
		}
	}
	for (int i = 0; i < nb; i++)
		if (bufs[i] != VA_INVALID_ID) vaDestroyBuffer(e->dpy, bufs[i]);
	if (st != VA_STATUS_SUCCESS) {
		VLOG("提交一帧失败：%s\n", vaErrorStr(st));
		return -1;
	}
	double t2 = now_ms();

	e->prev_rec = cur_rec;
	e->frame_num = fn;
	e->q_idr[slot] = idr;
	e->q_n++;
	e->t_up += t1 - t0;
	e->t_sub += t2 - t1;
	return 0;
}

int va_enc_collect(va_enc_t *e, const uint8_t **out, bool *key) {
	if (!e->q_n) {
		VLOG("没有在编的帧\n");
		return -1;
	}
	double t0 = now_ms();
	int slot = e->q_head;
	VAStatus st = vaSyncSurface(e->dpy, e->in[slot]);
	VACodedBufferSegment *seg = NULL;
	if (st == VA_STATUS_SUCCESS) st = vaMapBuffer(e->dpy, e->coded[slot], (void **)&seg);
	if (st != VA_STATUS_SUCCESS) {
		VLOG("取码流失败：%s\n", vaErrorStr(st));
		return -1;
	}
	size_t total = 0;
	for (VACodedBufferSegment *s = seg; s; s = s->next) total += s->size;
	if (total + sizeof e->sps_new > e->out_cap) { // 留出换 SPS 多出来的地方
		uint8_t *nb2 = realloc(e->out, total + sizeof e->sps_new + 4096);
		if (!nb2) {
			vaUnmapBuffer(e->dpy, e->coded[slot]);
			return -1;
		}
		e->out = nb2;
		e->out_cap = total + sizeof e->sps_new + 4096;
	}
	size_t off = 0;
	for (VACodedBufferSegment *s = seg; s; s = s->next) {
		memcpy(e->out + off, s->buf, s->size);
		off += s->size;
	}
	vaUnmapBuffer(e->dpy, e->coded[slot]);
	// IDR 前面驱动写的 SPS 换成补了 VUI 的（见 sps_add_vui）
	size_t h, end;
	if (e->q_idr[slot] && e->sps_new_n && find_nal(e->out, total, 7, &h, &end) && end - h == e->sps_orig_n &&
	    !memcmp(e->out + h, e->sps_orig, e->sps_orig_n)) {
		memmove(e->out + h + e->sps_new_n, e->out + end, total - end);
		memcpy(e->out + h, e->sps_new, e->sps_new_n);
		total = total - e->sps_orig_n + e->sps_new_n;
	}
	e->q_head = (e->q_head + 1) % VA_DEPTH;
	e->q_n--;
	e->t_wait += now_ms() - t0;
	e->t_n++;
	*out = e->out;
	*key = e->q_idr[slot];
	return (int)total;
}

int va_enc_encode(va_enc_t *e, const uint8_t *y, size_t ys, const uint8_t *u, size_t us, const uint8_t *v,
                  size_t vs, bool idr, const uint8_t **out, bool *key) {
	if (e->q_n) {
		VLOG("还有帧没取码流，不能用 va_enc_encode\n");
		return -1;
	}
	if (va_enc_submit(e, y, ys, u, us, v, vs, idr) < 0) return -1;
	return va_enc_collect(e, out, key);
}

void va_enc_take_timing(va_enc_t *e, double *upload_ms, double *submit_ms, double *wait_ms) {
	int n = e->t_n ? e->t_n : 1;
	*upload_ms = e->t_up / n;
	*submit_ms = e->t_sub / n;
	*wait_ms = e->t_wait / n;
	e->t_up = e->t_sub = e->t_wait = 0;
	e->t_n = 0;
}

const char *va_enc_codec(const va_enc_t *e) { return e->codec; }
const char *va_enc_driver(const va_enc_t *e) { return e->driver; }

void va_enc_close(va_enc_t *e) {
	if (!e) return;
	if (e->dpy) {
		if (e->img_ptr) {
			vaUnmapBuffer(e->dpy, e->img.buf);
			vaDestroyImage(e->dpy, e->img.image_id);
		}
		for (int i = 0; i < VA_DEPTH; i++)
			if (e->coded[i]) vaDestroyBuffer(e->dpy, e->coded[i]);
		if (e->ctx) vaDestroyContext(e->dpy, e->ctx);
		if (e->in[0]) vaDestroySurfaces(e->dpy, e->in, VA_DEPTH);
		if (e->rec[0]) vaDestroySurfaces(e->dpy, e->rec, VA_NREC);
		if (e->cfg) vaDestroyConfig(e->dpy, e->cfg);
		vaTerminate(e->dpy);
	}
	if (e->fd >= 0) close(e->fd);
	free(e->out);
	free(e);
}

// 在 node 上初始化 VA-API，找一个支持 H.264 编码的 profile。成功返回 true
static bool try_node(va_enc_t *e, const char *node, VAProfile *prof_out) {
	e->fd = open(node, O_RDWR | O_CLOEXEC);
	if (e->fd < 0) return false;
	e->dpy = vaGetDisplayDRM(e->fd);
	if (!e->dpy || !vaDisplayIsValid(e->dpy)) goto fail;
	vaSetErrorCallback(e->dpy, err_cb, NULL);
	vaSetInfoCallback(e->dpy, info_cb, NULL);
	int major, minor;
	if (vaInitialize(e->dpy, &major, &minor) != VA_STATUS_SUCCESS) {
		VLOG("%s：vaInitialize 失败（没有这块显卡的 VA-API 驱动？）\n", node);
		e->dpy = NULL;
		goto fail;
	}
	const char *vendor = vaQueryVendorString(e->dpy);
	snprintf(e->driver, sizeof e->driver, "%s", vendor ? vendor : "?");
	// Mesa 的串后面跟着一长串括号（芯片代号、DRM、内核版本），日志里只留前半截
	char *paren = strstr(e->driver, " (");
	if (paren && paren > e->driver) *paren = 0;
	static const VAProfile profs[] = {VAProfileH264ConstrainedBaseline, VAProfileH264Main};
	for (size_t i = 0; i < sizeof profs / sizeof profs[0]; i++) {
		VAEntrypoint eps[16];
		int ne = 0;
		if (vaQueryConfigEntrypoints(e->dpy, profs[i], eps, &ne) != VA_STATUS_SUCCESS) continue;
		for (int k = 0; k < ne; k++) {
			if (eps[k] == VAEntrypointEncSlice) {
				*prof_out = profs[i];
				return true;
			}
		}
	}
	VLOG("%s（%s）不支持 H.264 编码\n", node, e->driver);
	vaTerminate(e->dpy);
	e->dpy = NULL;
fail:
	close(e->fd);
	e->fd = -1;
	return false;
}

va_enc_t *va_enc_open(int w, int h, int fps, int qp, const char *dev) {
	va_enc_t *e = calloc(1, sizeof *e);
	if (!e) return NULL;
	e->fd = -1;
	e->derive = -1;
	e->w = w & ~1;
	e->h = h & ~1;
	e->aw = (e->w + 15) & ~15;
	e->ah = (e->h + 15) & ~15;
	e->mbw = e->aw / 16;
	e->mbh = e->ah / 16;
	e->fps = fps;
	e->qp = qp < 1 ? 1 : qp > 51 ? 51 : qp;
	e->level = pick_level(e->mbw * e->mbh, fps);
	e->prev_rec = -1;

	VAProfile prof = VAProfileNone;
	bool found = false;
	if (dev) {
		found = try_node(e, dev, &prof);
	} else {
		char node[32];
		for (int i = 128; i < 136 && !found; i++) {
			snprintf(node, sizeof node, "/dev/dri/renderD%d", i);
			found = try_node(e, node, &prof);
		}
	}
	if (!found) {
		VLOG("没找到能做 H.264 编码的显卡\n");
		goto fail;
	}

	VAConfigAttrib at[2] = {{VAConfigAttribRTFormat, VA_RT_FORMAT_YUV420}, {VAConfigAttribRateControl, VA_RC_CQP}};
	VAConfigAttrib want = {VAConfigAttribRateControl, 0};
	vaGetConfigAttributes(e->dpy, prof, VAEntrypointEncSlice, &want, 1);
	if (!(want.value & VA_RC_CQP)) {
		VLOG("%s 不支持固定量化（CQP）\n", e->driver);
		goto fail;
	}
	if (vaCreateConfig(e->dpy, prof, VAEntrypointEncSlice, at, 2, &e->cfg) != VA_STATUS_SUCCESS) {
		VLOG("vaCreateConfig 失败\n");
		goto fail;
	}
	VASurfaceID all[VA_DEPTH + VA_NREC];
	if (vaCreateSurfaces(e->dpy, VA_RT_FORMAT_YUV420, e->aw, e->ah, all, VA_DEPTH, NULL, 0) != VA_STATUS_SUCCESS)
		goto no_surface;
	memcpy(e->in, all, sizeof e->in);
	if (vaCreateSurfaces(e->dpy, VA_RT_FORMAT_YUV420, e->aw, e->ah, all + VA_DEPTH, VA_NREC, NULL, 0) !=
	    VA_STATUS_SUCCESS)
		goto no_surface;
	memcpy(e->rec, all + VA_DEPTH, sizeof e->rec);
	if (vaCreateContext(e->dpy, e->cfg, e->aw, e->ah, VA_PROGRESSIVE, all, VA_DEPTH + VA_NREC, &e->ctx) !=
	    VA_STATUS_SUCCESS) {
		VLOG("vaCreateContext 失败\n");
		goto fail;
	}
	for (int i = 0; i < VA_DEPTH; i++) {
		if (vaCreateBuffer(e->dpy, e->ctx, VAEncCodedBufferType, (unsigned)e->aw * e->ah * 3 / 2, 1, NULL,
		                   &e->coded[i]) != VA_STATUS_SUCCESS) {
			e->coded[i] = 0;
			VLOG("建码流缓冲失败\n");
			goto fail;
		}
	}

	// 先编一张灰帧（IDR）：从驱动写的 SPS 里读出 codec 串和 frame_num 的位数，再把状态复位
	size_t ysz = (size_t)e->w * e->h, csz = ysz / 4;
	uint8_t *grey = malloc(ysz + 2 * csz);
	if (!grey) goto fail;
	memset(grey, 128, ysz + 2 * csz);
	const uint8_t *bs = NULL;
	bool key = false;
	e->max_fn = 16;
	int n = va_enc_encode(e, grey, e->w, grey + ysz, e->w / 2, grey + ysz + csz, e->w / 2, true, &bs, &key);
	free(grey);
	sps_info_t si;
	size_t sh, se;
	if (n <= 0 || !parse_sps(bs, n, &si) || !find_nal(bs, n, 7, &sh, &se)) {
		VLOG("%s 的码流里没有可用的 SPS\n", e->driver);
		goto fail;
	}
	snprintf(e->codec, sizeof e->codec, "avc1.%02X%02X%02X", si.profile, si.cons, si.level);
	e->max_fn = 1 << si.log2_fn;
	// 驱动没写 VUI 就补上；写了的（比如 Intel 的驱动）原样用
	if (!si.has_vui && se - sh <= sizeof e->sps_orig &&
	    sps_add_vui(bs + sh, se - sh, e->sps_new, sizeof e->sps_new, &e->sps_new_n)) {
		memcpy(e->sps_orig, bs + sh, se - sh);
		e->sps_orig_n = se - sh;
	} else {
		e->sps_new_n = 0;
	}
	e->prev_rec = -1;
	e->frame_num = 0;
	e->t_up = e->t_sub = e->t_wait = 0;
	e->t_n = 0;
	return e;
no_surface:
	VLOG("建 surface 失败\n");
fail:
	va_enc_close(e);
	return NULL;
}

#ifdef VENC_BENCH
// 测试：cc -O2 -DVENC_BENCH venc-va.c -o va-bench -l:libva.so.2 -l:libva-drm.so.2
// 用法：va-bench 宽 高 帧数 qp 输出.h264 [每多少帧一个 IDR，0 = 只有第一帧]
int main(int argc, char **argv) {
	if (argc < 6) {
		fprintf(stderr, "用法: %s 宽 高 帧数 qp 输出.h264 [idr 间隔]\n", argv[0]);
		return 1;
	}
	int w = atoi(argv[1]), h = atoi(argv[2]), frames = atoi(argv[3]), qp = atoi(argv[4]);
	int idr_every = argc > 6 ? atoi(argv[6]) : 0;
	va_enc_t *e = va_enc_open(w, h, 60, qp, getenv("RV_VA_DEVICE"));
	if (!e) return 2;
	printf("驱动：%s  codec=%s\n", va_enc_driver(e), va_enc_codec(e));
	// 造 8 张不同的 I420 图：条纹 + 一块随机噪声，每张错开，P 帧才有东西可编
	enum { NV = 8 };
	size_t ysz = (size_t)w * h, csz = ysz / 4;
	uint8_t *img[64];
	int nimg = NV;
	const char *yuv = getenv("RV_BENCH_YUV"); // 给了真实画面（I420 原始帧连在一起）就用它
	if (yuv) {
		FILE *yf = fopen(yuv, "rb");
		if (!yf) return 4;
		for (nimg = 0; nimg < 64; nimg++) {
			img[nimg] = malloc(ysz + 2 * csz);
			if (fread(img[nimg], 1, ysz + 2 * csz, yf) != ysz + 2 * csz) break;
		}
		fclose(yf);
		printf("用 %s 里的 %d 帧真实画面\n", yuv, nimg);
		if (!nimg) return 4;
	}
	for (int k = 0; k < NV && !yuv; k++) {
		img[k] = malloc(ysz + 2 * csz);
		for (int y = 0; y < h; y++)
			for (int x = 0; x < w; x++)
				img[k][(size_t)y * w + x] = (uint8_t)((x + y / 2 + k * 5) * 3 + ((x / 64 + y / 64) & 1) * 40);
		for (size_t i = 0; i < 2 * csz; i++) img[k][ysz + i] = (uint8_t)(100 + ((i / 97 + k) & 31));
		uint32_t r = 12345 + k;
		for (int y = h / 4; y < h / 2; y++)
			for (int x = w / 4; x < w / 2; x++) {
				r = r * 1103515245 + 12345;
				img[k][(size_t)y * w + x] = (uint8_t)(r >> 16);
			}
	}
	// RV_BENCH_DEPTH=2：攒两帧在硬件里再取（流水线），默认 1 帧一帧来
	int depth = getenv("RV_BENCH_DEPTH") ? atoi(getenv("RV_BENCH_DEPTH")) : 1;
	if (depth < 1) depth = 1;
	if (depth > VA_ENC_DEPTH) depth = VA_ENC_DEPTH;
	// RV_BENCH_GAP_MS：每帧之间停一会儿（模拟偶尔才变一下的桌面，看显卡空闲后再编一帧要多久）
	int gap = getenv("RV_BENCH_GAP_MS") ? atoi(getenv("RV_BENCH_GAP_MS")) : 0;
	if (gap > 0) depth = 1;
	FILE *f = fopen(argv[5], "wb");
	double t0 = now_ms(), sum_idr = 0, sum_p = 0, t_sub[VA_ENC_DEPTH];
	size_t bytes = 0, bytes_idr = 0;
	int n_idr = 0, n_p = 0, done = 0;
	for (int i = 0; i < frames || va_enc_inflight(e); ) {
		if (i < frames && va_enc_inflight(e) < depth) {
			uint8_t *p = img[i % nimg];
			t_sub[i % VA_ENC_DEPTH] = now_ms();
			if (va_enc_submit(e, p, w, p + ysz, w / 2, p + ysz + csz, w / 2, idr_every && i && i % idr_every == 0) < 0)
				return 3;
			i++;
			if (i < frames && va_enc_inflight(e) < depth) continue;
		}
		const uint8_t *bs;
		bool key;
		int n = va_enc_collect(e, &bs, &key);
		if (n < 0) return 3;
		double d = now_ms() - t_sub[done++ % VA_ENC_DEPTH]; // 从交出去到拿到码流
		if (f) fwrite(bs, 1, n, f);
		bytes += n;
		if (key) { sum_idr += d; bytes_idr += n; n_idr++; }
		else { sum_p += d; n_p++; }
		if (gap > 0) usleep(gap * 1000);
	}
	double el = now_ms() - t0, up, sub, wait;
	va_enc_take_timing(e, &up, &sub, &wait);
	printf("流水线深度 %d：%d 帧 %.0f ms，%.1f 帧/秒；平均每帧 转换上传 %.1f + 提交 %.1f + 取码流 %.1f ms\n", depth,
	       frames, el, frames * 1000.0 / el, up, sub, wait);
	if (n_idr) printf("IDR %d 张，交出到拿到码流平均 %.1f ms、%.0f KB/张\n", n_idr, sum_idr / n_idr, bytes_idr / 1024.0 / n_idr);
	if (n_p) printf("P   %d 张，交出到拿到码流平均 %.1f ms、%.1f KB/张\n", n_p, sum_p / n_p, (bytes - bytes_idr) / 1024.0 / n_p);
	if (f) fclose(f);
	va_enc_close(e);
	return 0;
}
#endif
