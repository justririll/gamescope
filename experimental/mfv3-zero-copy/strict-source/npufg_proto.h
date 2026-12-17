/*
 * Protocol between the Vulkan layer (in the game process) and npufgd (the
 * NPU daemon, runs as root because /dev/fastrpc-* is root-only).
 *
 * The layer connects to the abstract unix socket NPUFG_SOCKET. The daemon
 * answers with struct npufg_hello and three fds (SCM_RIGHTS): two dma-bufs
 *   fds[0] input:  NPUFG_IN_H x NPUFG_IN_W pixels x 8 int8 channels, a 1-pixel
 *                  zero border around the 480x270 frame; channels 0-2 are the
 *                  previous frame's (RGB >> 1) - 64, 3-5 the current frame's,
 *                  6-7 zero
 *   fds[1] output: NPUFG_OUT_H x NPUFG_OUT_W pixels x 32 int8 lanes; lanes 0, 1
 *                  are the motion from the previous to the current frame in
 *                  steps of 0.5 px of the 480x270 frame
 *   fds[2] control: read-only page holding struct npufg_control; the daemon
 *                  flips "enabled" when the user presses the hotkey
 *                  (NPUFG_HOTKEY_TEXT) or the daemon gets SIGUSR1
 * The layer maps both, keeps the border zero, and for every frame writes the
 * input (between DMA_BUF_IOCTL_SYNC start/end), sends struct npufg_request
 * and reads struct npufg_reply, after which the output is valid.
 */
#ifndef NPUFG_PROTO_H
#define NPUFG_PROTO_H

#include <stdint.h>

#define NPUFG_SOCKET "\0npufg-npu" /* abstract namespace */
#define NPUFG_MAGIC 0x4e504647u     /* "NPFG" */
#define NPUFG_VERSION 3

#define NPUFG_SMALL_W 480
#define NPUFG_SMALL_H 270
#define NPUFG_IN_W (NPUFG_SMALL_W + 2)
#define NPUFG_IN_H (NPUFG_SMALL_H + 2)
#define NPUFG_IN_C 8
#define NPUFG_IN_BYTES (NPUFG_IN_W * NPUFG_IN_H * NPUFG_IN_C)
#define NPUFG_OUT_W 60
#define NPUFG_OUT_H 34
#define NPUFG_OUT_LANES 32
#define NPUFG_OUT_BYTES (NPUFG_OUT_W * NPUFG_OUT_H * NPUFG_OUT_LANES)
#define NPUFG_FLOW_STEP 0.5f /* px at 480x270 per int8 step */

struct npufg_hello {
   uint32_t magic, version, in_bytes, out_bytes;
};

#define NPUFG_CONTROL_BYTES 4096
#define NPUFG_HOTKEY_TEXT "Ctrl+Alt+F"
#define NPUFG_MAX_SR_NETS 8
#define NPUFG_NET_NAME_LEN 24
#define NPUFG_NET_FLAG_V4 1u /* 64-ch RGB splat + alpha (v4); 0 = 48-ch v3 */

struct npufg_control {
   uint32_t magic;                /* NPUFG_MAGIC */
   volatile uint32_t enabled;     /* frame generation on (1) or off (0) */
   volatile uint32_t toggles;     /* how many times it was switched */
   volatile uint32_t sr_disabled; /* 0 = NPU SR on (default), 1 = bicubic bypass (Ctrl+Alt+U) */
   volatile uint32_t sr_toggles;  /* how many times SR was switched */
   volatile uint32_t jit_disabled;/* 0 = SR jitter allowed (default), 1 = suppressed (Ctrl+Alt+J) */
   volatile uint32_t jit_toggles; /* how many times SR jitter was switched */
   /* SR model catalog & live selection (Ctrl+Alt+M / NPUFG_SR_NET) */
   uint32_t sr_n_nets;
   uint32_t sr_net_flags[NPUFG_MAX_SR_NETS];
   char sr_net_names[NPUFG_MAX_SR_NETS][NPUFG_NET_NAME_LEN];
   volatile uint32_t sr_active_net;  /* 0..sr_n_nets-1, or 0xffffffffu if none */
   volatile float sr_active_scale;   /* live a_out of sr_active_net */
   volatile uint32_t sr_net_toggles; /* how many times SR model was switched live */
};

/*
 * Requests (version 3):
 *   NPUFG_OP_MOTION    motion of the frame pair in the input buffer
 *   NPUFG_OP_SR_SETUP  prepare super-resolution for a low-res frame of
 *                      2 w2 x 2 h2 pixels; bits 8..15 of op carry an optional
 *                      1-based model index (0 = auto by max_w2). The reply is
 *                      followed by two fds (SCM_RIGHTS, sent with the reply):
 *                      the SR input (h2 rows x ceil(w2 / 64) blocks x 2 KB,
 *                      layer 0 input: space-to-depth 2x2 of the frame, 12
 *                      channels of 32, see npusr) and output (h2 x blocks x
 *                      2 x 2 KB: 48/64 channels, residual (u - 128) * a_out
 *                      per 4x4 output pixels; a_out in npufg_reply.sr_scale)
 *   NPUFG_OP_SR_RUN    run the SR network on the SR input; w2 = buffer pair
 *                      (0 or 1, see SR_SETUP2). Reply carries sr_scale (a_out)
 *                      and sr_out_bytes = active net index (0..sr_n_nets-1).
 *   NPUFG_OP_SR_SETUP2 as SR_SETUP with two buffer pairs: four fds, input 0,
 *                      output 0, input 1, output 1 (older daemons treat it as
 *                      MOTION and send no fds)
 */
#define NPUFG_OP_MOTION 0
#define NPUFG_OP_SR_SETUP 1
#define NPUFG_OP_SR_RUN 2
#define NPUFG_OP_SR_SETUP2 3
#define NPUFG_OP_MF2_SETUP 4 /* FG v2.1: returns 2 fds (mf2_in 1.11 MB, mf2_out 388 KB) */
#define NPUFG_OP_MF2_RUN 5   /* FG v2.1: w2 = flags (bit 0 = reset); rep.sr_scale = mean_q */
#define NPUFG_OP_BASE(op) ((op) & 0xffu)
#define NPUFG_OP_SR_SEL(op) (((op) >> 8) & 0xffu)
#define NPUFG_OP_WITH_SR_SEL(op, sel) ((uint32_t)(op) | (((uint32_t)(sel) & 0xffu) << 8))

#define NPUFG_MF2_W 240
#define NPUFG_MF2_H 135
#define NPUFG_MF2_IN_BYTES (136 * 4 * 2048)
#define NPUFG_MF2_OUT_BYTES (NPUFG_MF2_W * NPUFG_MF2_H * 12) /* FG v2.1: 388,800 B (F0/F1 + M/S/Q) */
#define NPUFG_MF3_OUT_BYTES (NPUFG_MF2_W * NPUFG_MF2_H * 16) /* FG v3:   518,400 B (+ int8 dRGB) */

struct npufg_request {
   uint32_t seq;
   uint32_t op;
   uint32_t w2, h2; /* NPUFG_OP_SR_SETUP */
};

struct npufg_reply {
   uint32_t seq;
   int32_t err;      /* 0 on success */
   uint32_t dsp_us;  /* network time on the DSP */
   uint32_t call_us; /* whole FastRPC call */
   float sr_scale;   /* NPUFG_OP_SR_SETUP: a_out of the residual */
   uint32_t sr_in_bytes, sr_out_bytes;
};

#endif
