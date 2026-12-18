// Native PSSR input pack with opt-in checkerboard silhouette repair and/or reversible
// perceptual exposure compression (pssr_pack):
// Table (128 B = two 64-byte slots):
//   +0x00 src_color T# (1920x1080 RGBA16F)
//   +0x20 dst_color T# (hlx[kColor] RGBA16F)
//   +0x40 src_depth T# (1920x1080 R32F reversed-Z, used when s4 & 1)
//   +0x60 src_exp   T# (1x1 R32F title exposure, used when s4 & 2)
// user SGPRs: s[0:1] table, s2 width, s3 height, s4 mode_flags (bit0=cb_sil, bit1=tonemap);
// s5 TGID_X, s6 TGID_Y. Requires 28 VGPRs (wave64).
  s_load_dwordx8 s[8:15], s[0:1], 0x0
  s_load_dwordx8 s[24:31], s[0:1], 0x20
  v_and_b32 v1, 7, v0
  v_lshrrev_b32 v2, 3, v0
  v_lshl_add_u32 v1, s5, 3, v1
  v_lshl_add_u32 v2, s6, 3, v2
  v_cmp_gt_u32 vcc, s2, v1
  v_cmp_gt_u32 s[36:37], s3, v2
  s_and_b64 vcc, vcc, s[36:37]
  s_and_saveexec_b64 s[32:33], vcc
  s_cbranch_execz .Lend
  s_waitcnt lgkmcnt(0)
  image_load v[4:7], v[1:2], s[8:15] dmask:0xf dim:SQ_RSRC_IMG_2D unorm
  s_bitcmp1_b32 s4, 0
  s_cbranch_scc0 .Ltm_check

  // --- Bit 0: Depth-gated checkerboard sun-shadow silhouette repair ---
  // Targets only horizontal 2x1 checkerboard pairs {2k, 2k+1} straddling a major depth
  // silhouette (d_c > 1e-5 && d_cb < 0.5*d_c) where all 3 same-depth neighbors (up, down,
  // interior) agree on surface depth (<5%) and center lost >30% luma relative to all three.
  s_load_dwordx8 s[16:23], s[0:1], 0x40
  s_sub_i32 s40, s2, 1
  v_xor_b32 v3, 1, v1
  v_min_u32 v3, v3, s40
  v_and_b32 v10, 1, v1
  v_lshlrev_b32 v10, 1, v10
  v_add_nc_u32 v10, v1, v10
  v_add_nc_u32 v10, -1, v10
  v_add_nc_u32 v11, -1, v2
  v_add_nc_u32 v12, 1, v2
  s_waitcnt lgkmcnt(0)
  image_load v8, v[1:2], s[16:23] dmask:0x1 dim:SQ_RSRC_IMG_2D unorm
  image_load v9, [v3, v2], s[16:23] dmask:0x1 dim:SQ_RSRC_IMG_2D unorm
  s_waitcnt vmcnt(0)

  v_cmp_lt_f32 vcc, 0x3727c5ac, v8          // d_c > 1e-5
  v_mul_f32 v25, 0.5, v8
  v_cmp_lt_f32 s[36:37], v9, v25            // d_cb < 0.5 * d_c
  s_and_b64 vcc, vcc, s[36:37]
  v_cmp_gt_u32 s[36:37], v2, 0              // y > 0
  s_and_b64 vcc, vcc, s[36:37]
  v_cmp_gt_u32 s[36:37], s3, v12            // y + 1 < h
  s_and_b64 vcc, vcc, s[36:37]
  v_cmp_gt_u32 s[36:37], s2, v10            // 0 <= x_in < w
  s_and_b64 vcc, vcc, s[36:37]
  s_and_saveexec_b64 s[34:35], vcc
  s_cbranch_execz .Lcb_done

  // Load depths of (x, y-1), (x, y+1), (x_in, y)
  image_load v13, [v1, v11], s[16:23] dmask:0x1 dim:SQ_RSRC_IMG_2D unorm
  image_load v14, [v1, v12], s[16:23] dmask:0x1 dim:SQ_RSRC_IMG_2D unorm
  image_load v15, [v10, v2], s[16:23] dmask:0x1 dim:SQ_RSRC_IMG_2D unorm
  s_waitcnt vmcnt(0)

  v_mul_f32 v25, 0x3d4ccccd, v8             // tol = 0.05 * d_c
  v_sub_f32 v26, v13, v8
  v_cmp_lt_f32_e64 vcc, |v26|, v25
  v_sub_f32 v26, v14, v8
  v_cmp_lt_f32_e64 s[36:37], |v26|, v25
  s_and_b64 vcc, vcc, s[36:37]
  v_sub_f32 v26, v15, v8
  v_cmp_lt_f32_e64 s[36:37], |v26|, v25
  s_and_b64 vcc, vcc, s[36:37]
  s_and_b64 exec, exec, vcc
  s_cbranch_execz .Lcb_done

  // Load RGB of the 3 same-depth neighbors
  image_load v[16:18], [v1, v11], s[8:15] dmask:0x7 dim:SQ_RSRC_IMG_2D unorm
  image_load v[19:21], [v1, v12], s[8:15] dmask:0x7 dim:SQ_RSRC_IMG_2D unorm
  image_load v[22:24], [v10, v2], s[8:15] dmask:0x7 dim:SQ_RSRC_IMG_2D unorm
  s_mov_b32 s40, 0x3e59b3d0                 // 0.2126
  s_mov_b32 s41, 0x3f371759                 // 0.7152
  s_mov_b32 s42, 0x3d93dd98                 // 0.0722
  s_waitcnt vmcnt(0)

.macro REC709 dst, r
  v_mul_f32 v[\dst], s40, v[\r]
  v_fma_f32 v[\dst], s41, v[\r+1], v[\dst]
  v_fma_f32 v[\dst], s42, v[\r+2], v[\dst]
.endm
  REC709 25, 4                              // L_c
  REC709 26, 16                             // L_up
  REC709 27, 19                             // L_dn
  REC709 13, 22                             // L_in
  v_min_f32 v14, v26, v27
  v_min_f32 v14, v14, v13                   // ref_min = min(L_up, L_dn, L_in)
  v_mul_f32 v14, 0x3f333333, v14            // 0.70 * ref_min
  v_cmp_lt_f32 vcc, v25, v14                // L_c < 0.70 * ref_min
.irp i, 0, 1, 2
  v_add_f32 v25, v[16+\i], v[19+\i]
  v_mul_f32 v25, 0.5, v25
  v_cndmask_b32 v[4+\i], v[4+\i], v25, vcc
.endr

.Lcb_done:
  s_mov_b64 exec, s[34:35]

.Ltm_check:
  s_bitcmp1_b32 s4, 1
  s_cbranch_scc0 .Lwait_store

  // --- Bit 1: Reversible exposed perceptual Reinhard+sqrt compression ---
  // u = max(0, c * exp), y = sqrt(min(0.999, u / (1 + u))). Preserves alpha.
  // Load 1x1 src_exp once on the first active lane and broadcast to an SGPR.
  s_load_dwordx8 s[16:23], s[0:1], 0x60
  v_mov_b32 v8, 0
  v_mov_b32 v9, 0
  s_mov_b32 s40, 0x358637bd                 // 1e-6f
  s_mov_b32 s41, 0x49742400                 // 1e6f
  s_mov_b32 s42, 0x3f7fbe77                 // 0.999f
  s_mov_b64 s[34:35], exec
  s_ff1_i32_b64 s43, exec
  s_lshl_b64 exec, 1, s43
  s_waitcnt lgkmcnt(0)
  image_load v3, v[8:9], s[16:23] dmask:0x1 dim:SQ_RSRC_IMG_2D unorm
  s_waitcnt vmcnt(0)
  v_cmp_lt_f32 vcc, s40, v3
  v_cmp_gt_f32 s[36:37], s41, v3
  s_and_b64 vcc, vcc, s[36:37]
  v_cndmask_b32 v3, 1.0, v3, vcc            // safe exposure
  v_readfirstlane_b32 s43, v3
  s_mov_b64 exec, s[34:35]
.irp i, 0, 1, 2
  v_mul_f32 v10, s43, v[4+\i]
  v_max_f32 v10, 0, v10                     // u = max(0, c * exp)
  v_add_f32 v11, 1.0, v10                   // denom = 1 + u
  v_rcp_f32 v12, v11
  v_fma_f32 v13, -v11, v12, 2.0
  v_mul_f32 v12, v12, v13                   // 1 / (1 + u)
  v_mul_f32 v10, v10, v12                   // u / (1 + u)
  v_min_f32 v10, s42, v10
  v_sqrt_f32 v[4+\i], v10
.endr
  s_branch .Lstore

.Lwait_store:
  s_waitcnt vmcnt(0)
.Lstore:
  image_store v[4:7], v[1:2], s[24:31] dmask:0xf dim:SQ_RSRC_IMG_2D unorm
.Lend:
  s_endpgm
