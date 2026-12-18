// Frame generation guides, reduced: game depth + motion vectors (their own T#s) -> linear R32F depth and
// packed R16G16F motion at 1/f of the render size. The interpolation display size is independent of these guides.
// Each output pixel takes the NEAREST depth of its f x f block (inverted depth: the largest value, as Yotei's
// FSR3 context flags say) and the motion vector at that same pixel, as FSR's own depth dilation would.
// Fast paths:
//   - factor == 1: issues depth and motion loads back-to-back with a single waitcnt (half the latency).
//   - factor == 2: issues all 4 depth loads back-to-back with a single waitcnt (4x fewer memory stalls).
// wave64, one 64-lane group per 8x8 output tile, 1-D local id in v0.
// user SGPRs: s[0:1] table {depth T# 8 dw, motion T# 8 dw, depth V# 4 dw, motion V# 4 dw}, s2 output width,
// s3 output height, s4 staging pitch (elements), s5 factor f; s6 TGID_X, s7 TGID_Y. 20 VGPRs.
// Table +0x60: source width - 1, mirror X.
.macro CONVERT_LINEAR reg, tmp
  v_max_f32 v[\tmp], 0x3dcccccd, v[\reg]  // reversed-Z: near / max(z, near), z <= 0 at the far plane
  v_rcp_f32 v[\tmp], v[\tmp]
  v_mul_f32 v[\tmp], 0x3dcccccd, v[\tmp]
  v_cmp_lt_f32 vcc, 0, v[\reg]
  v_cndmask_b32 v[\reg], 0, v[\tmp], vcc
.endm
  s_load_dwordx8 s[8:15], s[0:1], 0x0
  s_load_dwordx8 s[16:23], s[0:1], 0x20
  s_load_dwordx4 s[24:27], s[0:1], 0x40
  s_load_dwordx4 s[28:31], s[0:1], 0x50
  s_load_dword s44, s[0:1], 0x68          // inverted depth
  s_load_dword s45, s[0:1], 0x6c          // 1: the depth is linear view depth (converted as copy1_rz.s does)
  s_load_dwordx2 s[40:41], s[0:1], 0x60
  v_and_b32 v1, 7, v0
  v_lshrrev_b32 v2, 3, v0
  v_lshl_add_u32 v1, s6, 3, v1
  v_lshl_add_u32 v2, s7, 3, v2
  v_cmp_gt_u32 vcc, s2, v1
  v_cmp_gt_u32 s[34:35], s3, v2
  s_and_b64 vcc, vcc, s[34:35]
  s_and_saveexec_b64 s[36:37], vcc
  s_cbranch_execz .Lend
  v_mad_u32_u24 v3, v2, s4, v1          // output element index
  v_mul_u32_u24 v4, v1, s5               // block origin in the render image
  v_mul_u32_u24 v5, v2, s5
  s_waitcnt lgkmcnt(0)
  s_mov_b32 s42, 1                       // source X step within the block
  s_cmp_eq_u32 s41, 0
  s_cbranch_scc1 .Lorigin
  s_mov_b32 s42, -1
  v_sub_nc_u32 v4, s40, v4               // mirrored block origin: width - 1 - output_x * factor
.Lorigin:
  // Fast path: factor == 1 (1x1 block -> load depth and motion in parallel, single waitcnt)
  s_cmp_eq_u32 s5, 1
  s_cbranch_scc0 .Lcheck_f2
  image_load v8, v[4:5], s[8:15] dmask:0x1 dim:SQ_RSRC_IMG_2D unorm
  image_load v[14:15], v[4:5], s[16:23] dmask:0x3 dim:SQ_RSRC_IMG_2D unorm
  s_waitcnt vmcnt(0)
  s_cmp_eq_u32 s45, 0
  s_cbranch_scc1 .Lstore
  CONVERT_LINEAR 8, 13
  s_branch .Lstore

.Lcheck_f2:
  // Fast path: factor == 2 (2x2 block -> issue all 4 depth loads in parallel, single waitcnt)
  s_cmp_eq_u32 s5, 2
  s_cbranch_scc0 .Lgeneral
  v_add_nc_u32 v6, s42, v4               // x1 = x0 + step
  v_add_nc_u32 v7, 1, v5                 // y1 = y0 + 1
  v_mov_b32 v11, v6
  v_mov_b32 v12, v5                      // (x1, y0)
  v_mov_b32 v13, v4
  v_mov_b32 v14, v7                      // (x0, y1)
  image_load v16, v[4:5], s[8:15] dmask:0x1 dim:SQ_RSRC_IMG_2D unorm    // d00
  image_load v17, v[11:12], s[8:15] dmask:0x1 dim:SQ_RSRC_IMG_2D unorm  // d10
  image_load v18, v[13:14], s[8:15] dmask:0x1 dim:SQ_RSRC_IMG_2D unorm  // d01
  image_load v19, v[6:7], s[8:15] dmask:0x1 dim:SQ_RSRC_IMG_2D unorm    // d11
  s_waitcnt vmcnt(0)
  s_cmp_eq_u32 s45, 0
  s_cbranch_scc1 .Lf2_reduce
  CONVERT_LINEAR 16, 15
  CONVERT_LINEAR 17, 15
  CONVERT_LINEAR 18, 15
  CONVERT_LINEAR 19, 15
.Lf2_reduce:
  v_mov_b32 v8, v16
  v_mov_b32 v9, v4
  v_mov_b32 v10, v5
  s_cmp_eq_u32 s44, 0
  s_cbranch_scc0 .Lf2_inv
  // Standard depth: smaller is nearer
  v_cmp_lt_f32 vcc, v17, v8
  v_cndmask_b32 v8, v8, v17, vcc
  v_cndmask_b32 v9, v9, v6, vcc
  v_cmp_lt_f32 vcc, v18, v8
  v_cndmask_b32 v8, v8, v18, vcc
  v_cndmask_b32 v9, v9, v4, vcc
  v_cndmask_b32 v10, v10, v7, vcc
  v_cmp_lt_f32 vcc, v19, v8
  v_cndmask_b32 v8, v8, v19, vcc
  v_cndmask_b32 v9, v9, v6, vcc
  v_cndmask_b32 v10, v10, v7, vcc
  s_branch .Lload_mv
.Lf2_inv:
  // Inverted depth: larger is nearer
  v_cmp_gt_f32 vcc, v17, v8
  v_cndmask_b32 v8, v8, v17, vcc
  v_cndmask_b32 v9, v9, v6, vcc
  v_cmp_gt_f32 vcc, v18, v8
  v_cndmask_b32 v8, v8, v18, vcc
  v_cndmask_b32 v9, v9, v4, vcc
  v_cndmask_b32 v10, v10, v7, vcc
  v_cmp_gt_f32 vcc, v19, v8
  v_cndmask_b32 v8, v8, v19, vcc
  v_cndmask_b32 v9, v9, v6, vcc
  v_cndmask_b32 v10, v10, v7, vcc
  s_branch .Lload_mv

.Lgeneral:
  v_mov_b32 v8, 0                         // nearest depth so far (inverted: larger is nearer)
  s_cmp_eq_u32 s44, 0
  s_cbranch_scc0 .Ldepth_ready
  v_mov_b32 v8, 1.0                      // standard depth: smaller is nearer
.Ldepth_ready:
  v_mov_b32 v9, v4                        // nearest depth's position (also the fallback for zero depth)
  v_mov_b32 v10, v5
  s_mov_b32 s38, 0                        // dy
.Ly:
  s_mov_b32 s39, 0                        // dx
.Lx:
  s_mul_i32 s43, s39, s42
  v_add_nc_u32 v11, s43, v4
  v_add_nc_u32 v12, s38, v5
  image_load v13, v[11:12], s[8:15] dmask:0x1 dim:SQ_RSRC_IMG_2D unorm
  s_waitcnt vmcnt(0)
  s_cmp_eq_u32 s45, 0
  s_cbranch_scc1 .Ldevice
  CONVERT_LINEAR 13, 14
.Ldevice:
  s_cmp_eq_u32 s44, 0
  s_cbranch_scc0 .Linverted
  v_cmp_lt_f32 vcc, v13, v8
  s_branch .Lchoose
.Linverted:
  v_cmp_gt_f32 vcc, v13, v8
.Lchoose:
  v_cndmask_b32 v8, v8, v13, vcc
  v_cndmask_b32 v9, v9, v11, vcc
  v_cndmask_b32 v10, v10, v12, vcc
  s_add_u32 s39, s39, 1
  s_cmp_lt_u32 s39, s5
  s_cbranch_scc1 .Lx
  s_add_u32 s38, s38, 1
  s_cmp_lt_u32 s38, s5
  s_cbranch_scc1 .Ly

.Lload_mv:
  image_load v[14:15], v[9:10], s[16:23] dmask:0x3 dim:SQ_RSRC_IMG_2D unorm
  s_waitcnt vmcnt(0)
.Lstore:
  v_cvt_pkrtz_f16_f32 v14, v14, v15
  buffer_store_dword v8, v3, s[24:27], 0 idxen
  buffer_store_dword v14, v3, s[28:31], 0 idxen
.Lend:
  s_endpgm
