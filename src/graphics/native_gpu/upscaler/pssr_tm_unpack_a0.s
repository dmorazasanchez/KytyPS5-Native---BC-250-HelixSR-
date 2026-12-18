// Native PSSR unpack inverse of perceptual Reinhard+sqrt compression with alpha 0
// (pssr_tm_unpack_a0):
// Table (96 B = two 64-byte slots):
//   +0x00 src_color T# (hlx[kOutput] 3840x2160 RGBA16F)
//   +0x20 dst_color T# (r.output     3840x2160 RGBA16F)
//   +0x40 src_exp   T# (1x1 R32F title exposure)
// Exact inverse: y = clamp(y_in, 0, 0.9985), u = y^2 / (1 - y^2), c = clamp(u / exp, 0, 65504).
// user SGPRs: s[0:1] table, s2 width, s3 height, s4 unused; s5 TGID_X, s6 TGID_Y. Requires 16 VGPRs.
  s_load_dwordx8 s[8:15], s[0:1], 0x0
  s_load_dwordx8 s[24:31], s[0:1], 0x20
  s_load_dwordx8 s[32:39], s[0:1], 0x40
  v_and_b32 v1, 7, v0
  v_lshrrev_b32 v2, 3, v0
  v_lshl_add_u32 v1, s5, 3, v1
  v_lshl_add_u32 v2, s6, 3, v2
  v_cmp_gt_u32 vcc, s2, v1
  v_cmp_gt_u32 s[20:21], s3, v2
  s_and_b64 vcc, vcc, s[20:21]
  s_and_saveexec_b64 s[22:23], vcc
  s_cbranch_execz .Lend
  v_mov_b32 v8, 0
  v_mov_b32 v9, 0
  s_mov_b32 s17, 0x358637bd                 // 1e-6f
  s_mov_b32 s18, 0x49742400                 // 1e6f
  s_mov_b32 s19, 0x477fe000                 // 65504.0f
  s_mov_b32 s40, 0x3f7f9db2                 // 0.9985f
  s_mov_b64 s[22:23], exec
  s_ff1_i32_b64 s16, exec
  s_waitcnt lgkmcnt(0)
  s_lshl_b64 exec, 1, s16
  image_load v3, v[8:9], s[32:39] dmask:0x1 dim:SQ_RSRC_IMG_2D unorm
  s_mov_b64 exec, s[22:23]
  image_load v[4:6], v[1:2], s[8:15] dmask:0x7 dim:SQ_RSRC_IMG_2D unorm
  s_waitcnt vmcnt(0)
  s_lshl_b64 exec, 1, s16
  v_cmp_lt_f32 vcc, s17, v3
  v_cmp_gt_f32 s[20:21], s18, v3
  s_and_b64 vcc, vcc, s[20:21]
  v_cndmask_b32 v3, 1.0, v3, vcc
  // inv_exp = 1.0 / exp (rcp + 1 Newton-Raphson step), computed once per wave
  v_rcp_f32 v10, v3
  v_fma_f32 v11, -v3, v10, 2.0
  v_mul_f32 v3, v10, v11
  v_readfirstlane_b32 s16, v3
  s_mov_b64 exec, s[22:23]
.irp i, 0, 1, 2
  v_max_f32 v10, 0, v[4+\i]
  v_min_f32 v10, s40, v10                   // y = clamp(y, 0, 0.9985)
  v_mul_f32 v10, v10, v10                   // y^2
  v_sub_f32 v11, 1.0, v10                   // 1 - y^2 >= 0.003
  v_rcp_f32 v12, v11
  v_fma_f32 v13, -v11, v12, 2.0
  v_mul_f32 v12, v12, v13                   // 1 / (1 - y^2)
  v_mul_f32 v10, v10, v12                   // u = y^2 / (1 - y^2)
  v_mul_f32 v10, s16, v10                   // c = u / exp
  v_max_f32 v10, 0, v10
  v_min_f32 v[4+\i], s19, v10
.endr
  v_mov_b32 v7, 0
  image_store v[4:7], v[1:2], s[24:31] dmask:0xf dim:SQ_RSRC_IMG_2D unorm
.Lend:
  s_endpgm
