// Native upscaler image->image copy with a 3x3 glint-suppressing despeckle (despeckle4g, KYTY_HLX_DESPECKLE=2): as
// despeckle4.s, but each pixel's RGB is capped at the SECOND brightest of its 8 neighbours (per channel) instead of the
// brightest, and floored at the darkest as before. Isolated bright pixels AND bright pairs (the open-world title's
// stochastic specular reflections: the glints HLX keeps as detail without the title's TAA) take a neighbouring value;
// 1-pixel lines, edges and 2x2 or larger shapes keep theirs (at least two neighbours span them).
// user SGPRs: s[0:1] table, s2 width, s3 height, s4 unused; s5 TGID_X, s6 TGID_Y. 44 VGPRs (v38:40 second max, v41 temp).
.macro NB dst, xs, ys
  v_mov_b32 v[\dst], v[\xs]
  v_mov_b32 v[\dst+1], v[\ys]
.endm
.macro ACC first, r
.if \first
  v_mov_b32 v32, v[\r]
  v_mov_b32 v33, v[\r+1]
  v_mov_b32 v34, v[\r+2]
  v_mov_b32 v35, v[\r]
  v_mov_b32 v36, v[\r+1]
  v_mov_b32 v37, v[\r+2]
  v_mov_b32 v38, 0xff800000
  v_mov_b32 v39, 0xff800000
  v_mov_b32 v40, 0xff800000
.else
  v_min_f32 v32, v32, v[\r]
  v_min_f32 v33, v33, v[\r+1]
  v_min_f32 v34, v34, v[\r+2]
  v_min_f32 v41, v35, v[\r]
  v_max_f32 v38, v38, v41
  v_min_f32 v41, v36, v[\r+1]
  v_max_f32 v39, v39, v41
  v_min_f32 v41, v37, v[\r+2]
  v_max_f32 v40, v40, v41
  v_max_f32 v35, v35, v[\r]
  v_max_f32 v36, v36, v[\r+1]
  v_max_f32 v37, v37, v[\r+2]
.endif
.endm
  s_load_dwordx8 s[8:15], s[0:1], 0x0
  s_load_dwordx8 s[24:31], s[0:1], 0x20
  s_add_i32 s16, s2, -1
  s_add_i32 s17, s3, -1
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
  v_med3_i32 v8, v8, 0, s16
  v_add_nc_u32 v9, 1, v1
  v_med3_i32 v9, v9, 0, s16
  v_add_nc_u32 v18, -1, v2
  v_med3_i32 v18, v18, 0, s17
  v_add_nc_u32 v19, 1, v2
  v_med3_i32 v19, v19, 0, s17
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
  v_med3_f32 v4, v4, v32, v38
  v_med3_f32 v5, v5, v33, v39
  v_med3_f32 v6, v6, v34, v40
  image_store v[4:7], v[1:2], s[24:31] dmask:0xf dim:SQ_RSRC_IMG_2D unorm
.Lend:
  s_endpgm
