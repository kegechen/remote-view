// venc-va：用 VA-API 做 H.264 硬件编码（Mesa radeonsi 的 VCE、Intel iHD 等），给 rv-enc.c 当 x264 的替代。
// 只出 Constrained Baseline、1 个参考帧、无 B 帧、固定量化（CQP）：和现在 x264 zerolatency 的用法一致，
// 浏览器那边的 WebCodecs 解码不用改。输入是 I420，内部转成 NV12 传给显卡。
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct va_enc va_enc_t;

// 打开编码器。w、h 是实际像素；fps 只用来估计 H.264 level；qp 固定量化值（越小越清晰；Mesa VCE 上 qp 20 约等于 x264 crf 23 的清晰度）。
// dev 是 DRM render 节点，NULL 就依次试 /dev/dri/renderD128…。失败返回 NULL，原因已写日志，调用方可以退回 x264。
va_enc_t *va_enc_open(int w, int h, int fps, int qp, const char *dev);
void va_enc_close(va_enc_t *e);

// 第一个 IDR 里 SPS 的 profile/constraint/level，拼成 WebCodecs 的 codec 串（"avc1.42C028"）
const char *va_enc_codec(const va_enc_t *e);
const char *va_enc_driver(const va_enc_t *e);

// 流水线用法：submit 把一帧转 NV12、上传、交给硬件就返回（y/u/v 之后就可以改了），collect 按提交顺序
// 等最早的那帧编完、取出码流。最多同时 VA_ENC_DEPTH 帧在编；连着交两帧再取，Mesa VCE 的两个编码实例能并行。
#define VA_ENC_DEPTH 2
// y/u/v 是 I420 三个平面（行距 ys/us/vs）。idr 强制编成 IDR（第一帧总是 IDR）。成功返回 0，失败 -1
int va_enc_submit(va_enc_t *e, const uint8_t *y, size_t ys, const uint8_t *u, size_t us,
                  const uint8_t *v, size_t vs, bool idr);
// 成功返回码流字节数，*out 指向内部缓冲（下次 collect 前有效），*key 表示这是 IDR；失败返回 -1
int va_enc_collect(va_enc_t *e, const uint8_t **out, bool *key);
int va_enc_inflight(const va_enc_t *e); // 已交、还没取码流的帧数

// 一次编一帧（submit + collect），要求当前没有在编的帧
int va_enc_encode(va_enc_t *e, const uint8_t *y, size_t ys, const uint8_t *u, size_t us,
                  const uint8_t *v, size_t vs, bool idr, const uint8_t **out, bool *key);

// 取出自上次调用以来的平均耗时（ms）：转 NV12 并上传、提交给硬件、等硬件出码流。没有帧时返回 0。
void va_enc_take_timing(va_enc_t *e, double *upload_ms, double *submit_ms, double *wait_ms);
