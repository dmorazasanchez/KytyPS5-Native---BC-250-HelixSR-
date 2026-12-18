// GTA mode 5 SDR scene blit, 3840x2160 only (480x270 full 8x8 groups).
// s[0:1] is the blit's UD2 scene T# pointer. s4 = display VA >> 8.
// Read all neighbours from the immutable 10-bit scene, never the display.
// Each lane reads/writes just its own display pixel, preserving the blit's
// alpha and dither. No cross-group dependency or scratch surface.
  s_load_dwordx8 s[8:15], s[0:1], 0
  s_mov_b32 s24, s4
  s_mov_b32 s25, 0xc3800000
  s_mov_b32 s26, 0x021bc3bf
  s_mov_b32 s27, 0x91b00fac
  s_mov_b64 s[28:29], 0
  s_mov_b64 s[30:31], 0
  v_and_b32 v1, 7, v0
  v_lshrrev_b32 v2, 3, v0
  v_lshl_add_u32 v1, s5, 3, v1
  v_lshl_add_u32 v2, s6, 3, v2
  // Leave the 1px border alone.
  v_add_nc_u32 v3, -1, v1
  v_add_nc_u32 v4, -1, v2
  v_cmp_gt_u32 vcc, 3838, v3
  v_cmp_gt_u32 s[20:21], 2158, v4
  s_and_b64 exec, vcc, s[20:21]
  v_add_nc_u32 v5, 1, v1
  v_add_nc_u32 v6, 1, v2
  s_waitcnt lgkmcnt(0)
  image_load v[8:10], [v3,v2], s[8:15] dmask:0x7 dim:SQ_RSRC_IMG_2D unorm
  image_load v[11:13], [v5,v2], s[8:15] dmask:0x7 dim:SQ_RSRC_IMG_2D unorm
  image_load v[14:16], [v1,v4], s[8:15] dmask:0x7 dim:SQ_RSRC_IMG_2D unorm
  image_load v[17:19], [v1,v6], s[8:15] dmask:0x7 dim:SQ_RSRC_IMG_2D unorm
  // Require a step across BOTH axes. Straight runs, impulse noise and
  // flat texture stay untouched. Ramp from 16 to 48 luma codes.
.macro LUMA dst,r
  v_add_f32 v[\dst], v[\r], v[\r+2]
  v_fma_f32 v[\dst], 2.0, v[\r+1], v[\dst]
.endm
  s_waitcnt vmcnt(2)
  LUMA 20,8
  LUMA 21,11
  v_sub_f32 v20, v20, v21
  s_waitcnt vmcnt(0)
  LUMA 22,14
  LUMA 23,17
  v_sub_f32 v22, v22, v23
  v_min_f32 v20, |v20|, |v22|
  v_fma_f32 v20, 2.0, v20, -0.5 clamp
  v_cmp_gt_f32 vcc, v20, 0
  s_and_b64 exec, exec, vcc
  s_cbranch_execz .Lend
  image_load v[24:27], v[1:2], s[24:31] dmask:0xf dim:SQ_RSRC_IMG_2D unorm
  image_load v[4:6], v[1:2], s[8:15] dmask:0x7 dim:SQ_RSRC_IMG_2D unorm
  // At a binary stair corner, recover at most 5/16 coverage.
  v_mul_f32 v20, 0.15625, v20
.irp i,0,1,2
  v_add_f32 v[8+\i], v[8+\i], v[11+\i]
  v_add_f32 v[14+\i], v[14+\i], v[17+\i]
  v_add_f32 v[8+\i], v[8+\i], v[14+\i]
.endr
  s_waitcnt vmcnt(0)
.irp i,0,1,2
  v_fma_f32 v[8+\i], -4.0, v[4+\i], v[8+\i]
  v_fma_f32 v[24+\i], v[8+\i], v20, v[24+\i] clamp
.endr
  image_store v[24:27], v[1:2], s[24:31] dmask:0xf dim:SQ_RSRC_IMG_2D unorm
.Lend:
  s_endpgm
