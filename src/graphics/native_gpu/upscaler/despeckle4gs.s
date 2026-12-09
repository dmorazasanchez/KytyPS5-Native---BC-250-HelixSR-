// Native upscaler TAA stand-in with a glint filter (despeckle4gs, KYTY_HLX_GLINT_RANK): the composite route's copy of the
// jittered HDR colour into the TAA's output (copy4_scale.s), with each pixel's RGB clamped first, per channel, between the
// darkest of its 8 neighbours and the RANK-th brightest. Here, before the title's bloom spreads them, the stochastic
// specular reflections' fireflies are still 1-2 pixel clumps. Rank 1 = despeckle4's clamp, 2 = also bright pairs (1-pixel
// lines, edges and 2x2 shapes kept), 3 and 4 = also bright 3-pixel and 2x2 clumps (1-pixel lines dim), 0 = no clamp.
// source T# s[8:15] (table +0), destination T# s[24:31] (table +32), scale (float) at table +64, rank at table +68.
// user SGPRs: s[0:1] table, s2 width, s3 height, s4 unused; s5 TGID_X, s6 TGID_Y. 52 VGPRs.
.macro NB dst, xs, ys
  v_mov_b32 v[\dst], v[\xs]
  v_mov_b32 v[\dst+1], v[\ys]
.endm
// v32:34 darkest, v35:37 / v38:40 / v41:43 / v44:46 the four brightest, v47 v48 temporaries
.macro CH first, r, c
.if \first
  v_mov_b32 v[32+\c], v[\r+\c]
  v_mov_b32 v[35+\c], v[\r+\c]
  v_mov_b32 v[38+\c], 0xff800000
  v_mov_b32 v[41+\c], 0xff800000
  v_mov_b32 v[44+\c], 0xff800000
.else
  v_min_f32 v[32+\c], v[32+\c], v[\r+\c]
  v_min_f32 v47, v[35+\c], v[\r+\c]
  v_max_f32 v[35+\c], v[35+\c], v[\r+\c]
  v_min_f32 v48, v[38+\c], v47
  v_max_f32 v[38+\c], v[38+\c], v47
  v_min_f32 v47, v[41+\c], v48
  v_max_f32 v[41+\c], v[41+\c], v48
  v_max_f32 v[44+\c], v[44+\c], v47
.endif
.endm
.macro ACC first, r
  CH \first, \r, 0
  CH \first, \r, 1
  CH \first, \r, 2
.endm
  s_load_dwordx8 s[8:15], s[0:1], 0x0
  s_load_dwordx8 s[24:31], s[0:1], 0x20
  s_load_dwordx2 s[16:17], s[0:1], 0x40
  s_add_i32 s18, s2, -1
  s_add_i32 s19, s3, -1
  v_and_b32 v1, 7, v0
  v_lshrrev_b32 v2, 3, v0
  v_lshl_add_u32 v1, s5, 3, v1
  v_lshl_add_u32 v2, s6, 3, v2
  v_cmp_gt_u32 vcc, s2, v1
  v_cmp_gt_u32 s[20:21], s3, v2
  s_and_b64 vcc, vcc, s[20:21]
  s_and_saveexec_b64 s[22:23], vcc
  s_cbranch_execz .Lend
  v_add_nc_u32 v8, -1, v1
  v_med3_i32 v8, v8, 0, s18
  v_add_nc_u32 v9, 1, v1
  v_med3_i32 v9, v9, 0, s18
  v_add_nc_u32 v18, -1, v2
  v_med3_i32 v18, v18, 0, s19
  v_add_nc_u32 v19, 1, v2
  v_med3_i32 v19, v19, 0, s19
  s_waitcnt lgkmcnt(0)
  image_load v[4:7], v[1:2], s[8:15] dmask:0xf dim:SQ_RSRC_IMG_2D unorm
  // the row above, and the left neighbour
  NB 10, 8, 18
  NB 12, 1, 18
  NB 14, 9, 18
  NB 16, 8, 2
  image_load v[20:22], v[10:11], s[8:15] dmask:0x7 dim:SQ_RSRC_IMG_2D unorm
  image_load v[23:25], v[12:13], s[8:15] dmask:0x7 dim:SQ_RSRC_IMG_2D unorm
  image_load v[26:28], v[14:15], s[8:15] dmask:0x7 dim:SQ_RSRC_IMG_2D unorm
  image_load v[29:31], v[16:17], s[8:15] dmask:0x7 dim:SQ_RSRC_IMG_2D unorm
  s_waitcnt vmcnt(0)
  ACC 1, 20
  ACC 0, 23
  ACC 0, 26
  ACC 0, 29
  // the right neighbour, and the row below
  NB 10, 9, 2
  NB 12, 8, 19
  NB 14, 1, 19
  NB 16, 9, 19
  image_load v[20:22], v[10:11], s[8:15] dmask:0x7 dim:SQ_RSRC_IMG_2D unorm
  image_load v[23:25], v[12:13], s[8:15] dmask:0x7 dim:SQ_RSRC_IMG_2D unorm
  image_load v[26:28], v[14:15], s[8:15] dmask:0x7 dim:SQ_RSRC_IMG_2D unorm
  image_load v[29:31], v[16:17], s[8:15] dmask:0x7 dim:SQ_RSRC_IMG_2D unorm
  s_waitcnt vmcnt(0)
  ACC 0, 20
  ACC 0, 23
  ACC 0, 26
  ACC 0, 29
  s_cmp_eq_u32 s17, 0
  s_cbranch_scc1 .Lscale
  s_cmp_eq_u32 s17, 1
  s_cbranch_scc1 .Lclamp
  s_cmp_eq_u32 s17, 2
  s_cbranch_scc1 .Lr2
  s_cmp_eq_u32 s17, 3
  s_cbranch_scc1 .Lr3
  v_mov_b32 v35, v44
  v_mov_b32 v36, v45
  v_mov_b32 v37, v46
  s_branch .Lclamp
.Lr3:
  v_mov_b32 v35, v41
  v_mov_b32 v36, v42
  v_mov_b32 v37, v43
  s_branch .Lclamp
.Lr2:
  v_mov_b32 v35, v38
  v_mov_b32 v36, v39
  v_mov_b32 v37, v40
.Lclamp:
  v_med3_f32 v4, v4, v32, v35
  v_med3_f32 v5, v5, v33, v36
  v_med3_f32 v6, v6, v34, v37
.Lscale:
  v_mul_f32 v4, s16, v4
  v_mul_f32 v5, s16, v5
  v_mul_f32 v6, s16, v6
  v_mov_b32 v7, 1.0
  image_store v[4:7], v[1:2], s[24:31] dmask:0xf dim:SQ_RSRC_IMG_2D unorm
.Lend:
  s_endpgm
