// rv-enc：rv-cap 各采集后端（cap-x11.c、cap-wlr.c）共用的部分
//   命令行参数、输出包、CPU 缩放 + 转 I420、编码线程（x264 或 VA-API 硬件编码）、stdin 命令
//
// 输出（stdout）：包头 8 字节 [type u8][flags u8][0 u16][len u32 大端] + 数据
//   type 1 = 配置 JSON；type 2 = 一帧 H.264 Annex B，flags bit0 = 关键帧
//   type 3 = 状态提示（比如等亮屏），flags bit0 = 一直显示到画面出来
// 输入（stdin）：'k' 立即补一个 IDR；'a' 页面有键鼠操作（X11 后端据此从低频读屏切回全速）；EOF 退出
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <x264.h>

#define LOG(...) fprintf(stderr, "rv-cap: " __VA_ARGS__)

// 命令行参数（rv_parse_args 填）
extern int rv_req_w, rv_req_h;          // -w / -h：要求的编码尺寸，0 = 自动
extern int rv_max_fps, rv_crf, rv_threads;
extern const char *rv_encoder_pref;     // -E：编码器 "auto"（有 VA-API 硬件编码就用，否则 x264）、"x264"、"va"
extern bool rv_cursor;                  // 画面里叠加光标（-n 关掉）
extern bool rv_force_cpu;               // -C：不用 GPU 转换（只有 wlr 后端有 GPU 路径）
extern bool rv_check_only;              // -c：只检查能不能采集，能就退出 0

// 源尺寸、编码尺寸（rv_set_size 算）；源像素是 XRGB（内存里 BGRX），rv_swap_rb 表示 XBGR
extern int rv_src_w, rv_src_h, rv_out_w, rv_out_h;
extern bool rv_swap_rb;

__attribute__((noreturn)) void rv_die(const char *msg);
double rv_now_ms(void);
void rv_send_pkt(uint8_t type, uint8_t flags, const void *data, uint32_t len);
// 给页面发提示（type 3），同时写日志。sticky：一直显示到画面出来
void rv_notice(const char *msg, bool sticky);

void rv_parse_args(int argc, char **argv);
// 按 -w/-h 和源尺寸算编码尺寸；宽对齐到 w_align（2 的幂）。默认原尺寸，超过 2560x1600 的大屏减半
void rv_set_size(int src_w, int src_h, int w_align);

// 编码器：两张图轮换，主线程往一张里写，编码线程编另一张
void rv_encoder_start(void);            // 开 x264、发配置包、起编码线程
int rv_acquire_pic(void);               // 拿一张编码线程没在用的图（下标）
x264_picture_t *rv_pic(int idx);
void rv_submit_pic(int idx);            // 交给编码线程
void rv_request_idr(void);
double rv_take_enc_avg(void);           // 取出自上次调用以来的平均编码耗时（ms）
const char *rv_enc_detail(void);        // 上次 rv_take_enc_avg 那段时间的耗时拆分（硬件编码才有，否则空串）

// CPU 转换：BGRX/RGBX（行距 stride）→ I420，尺寸不同时先做面积平均缩放
void rv_cpu_init(void);
void rv_cpu_convert(x264_picture_t *pic, const uint8_t *src, size_t stride);

// 读 stdin 命令（'k' 在这里处理）；EOF 退出进程。返回是否收到 'a'
bool rv_handle_stdin(void);
