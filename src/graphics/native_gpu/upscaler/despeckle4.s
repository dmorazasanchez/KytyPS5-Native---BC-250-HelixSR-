// Native upscaler image->image copy with a 3x3 despeckle (despeckle4), LDS-tiled:
// source T# s[8:15] (table +0), destination T# s[24:31] (table +32).
// Each pixel's RGB is clamped to the range of its 8 neighbours (per channel); alpha is copied.
// An 8x8 workgroup loads a 10x10 RGB tile into LDS (100 image_loads instead of 576 = 5.76x fewer
// texture fetches) and uses <= 24 VGPRs (vs 40), improving RDNA2 wave occupancy.
// user SGPRs: s[0:1] table, s2 width, s3 height, s4 unused; s5 TGID_X, s6 TGID_Y. 24 VGPRs, 3 LDS blocks (1536 B).
.macro ACC first, r
.if \first
  v_mov_b32 v14, v[\r]
  v_mov_b32 v15, v[\r+1]
  v_mov_b32 v16, v[\r+2]
  v_mov_b32 v17, v[\r]
  v_mov_b32 v18, v[\r+1]
  v_mov_b32 v19, v[\r+2]
.else
  v_min_f32 v14, v14, v[\r]
  v_min_f32 v15, v15, v[\r+1]
  v_min_f32 v16, v16, v[\r+2]
  v_max_f32 v17, v17, v[\r]
  v_max_f32 v18, v18, v[\r+1]
  v_max_f32 v19, v19, v[\r+2]
.endif
.endm
  s_load_dwordx8 s[8:15], s[0:1], 0x0
  s_load_dwordx8 s[24:31], s[0:1], 0x20
  s_add_i32 s16, s2, -1                   // max_x = W - 1
  s_add_i32 s17, s3, -1                   // max_y = H - 1
  s_lshl_b32 s18, s5, 3                   // tile_ox = TGID_X * 8
  s_lshl_b32 s19, s6, 3                   // tile_oy = TGID_Y * 8
  s_mov_b32 m0, -1
  v_and_b32 v8, 7, v0                     // lx = v0 & 7
  v_lshrrev_b32 v9, 3, v0                 // ly = v0 >> 3
  v_add_nc_u32 v1, s18, v8                // gx = tile_ox + lx
  v_add_nc_u32 v2, s19, v9                // gy = tile_oy + ly
  // lds_base = ly * 120 + lx * 12 (byte offset of top-left neighbour (lx, ly) in 10x10x12B tile)
  v_mul_u32_u24 v3, v9, 120
  v_mad_u32_u24 v3, v8, 12, v3
  // Clamped coordinates for center load (all 64 lanes participate so edge halos are properly clamped)
  v_med3_i32 v20, v1, 0, s16
  v_med3_i32 v21, v2, 0, s17
  s_waitcnt lgkmcnt(0)
  image_load v[4:7], v[20:21], s[8:15] dmask:0xf dim:SQ_RSRC_IMG_2D unorm
  // Lanes 0..35 load the 36 halo pixels of the 10x10 tile:
  //   0..9:   (tx=i,    ty=0)
  //   10..19: (tx=i-10, ty=9)
  //   20..27: (tx=0,    ty=i-19)
  //   28..35: (tx=9,    ty=i-27)
  v_cmp_gt_u32 vcc, 36, v0
  s_and_saveexec_b64 s[20:21], vcc
  // Horizontal top/bottom (v0 < 20)
  v_cmp_ge_u32 vcc, v0, 10
  v_add_nc_u32 v10, -10, v0
  v_cndmask_b32 v10, v0, v10, vcc         // tx_tb = v0 >= 10 ? v0 - 10 : v0
  v_cndmask_b32 v11, 0, 9, vcc            // ty_tb = v0 >= 10 ? 9 : 0
  // Vertical left/right (v0 >= 20)
  v_cmp_ge_u32 vcc, v0, 28
  v_cndmask_b32 v12, 0, 9, vcc            // tx_lr = v0 >= 28 ? 9 : 0
  v_add_nc_u32 v13, -19, v0
  v_add_nc_u32 v22, -27, v0
  v_cndmask_b32 v13, v13, v22, vcc        // ty_lr = v0 >= 28 ? v0 - 27 : v0 - 19
  // Select (tx, ty) based on v0 >= 20
  v_cmp_ge_u32 vcc, v0, 20
  v_cndmask_b32 v10, v10, v12, vcc        // tx
  v_cndmask_b32 v11, v11, v13, vcc        // ty
  // halo_lds = ty * 120 + tx * 12
  v_mul_u32_u24 v22, v11, 120
  v_mad_u32_u24 v22, v10, 12, v22
  // halo image coords: clamp(tile_o - 1 + t, 0, max)
  v_add_nc_u32 v10, s18, v10
  v_add_nc_u32 v10, -1, v10
  v_med3_i32 v10, v10, 0, s16
  v_add_nc_u32 v11, s19, v11
  v_add_nc_u32 v11, -1, v11
  v_med3_i32 v11, v11, 0, s17
  image_load v[8:10], v[10:11], s[8:15] dmask:0x7 dim:SQ_RSRC_IMG_2D unorm
  s_waitcnt vmcnt(0)
  ds_write_b96 v22, v[8:10]
  s_mov_b64 exec, s[20:21]
  // Wait for center loads (already complete if any halo ran; still needed if exec was 0) and write center RGB
  s_waitcnt vmcnt(0)
  ds_write_b96 v3, v[4:6] offset:132
  s_waitcnt lgkmcnt(0)
  s_barrier
  // Mask out-of-bounds lanes before clamping & storing
  v_cmp_gt_u32 vcc, s2, v1
  v_cmp_gt_u32 s[20:21], s3, v2
  s_and_b64 vcc, vcc, s[20:21]
  s_and_saveexec_b64 s[22:23], vcc
  s_cbranch_execz .Lend
  // Read all 8 neighbours from LDS in 4 batches of 2 (offsets relative to lds_base v3)
  ds_read_b96 v[8:10], v3 offset:0        // (-1, -1)
  ds_read_b96 v[11:13], v3 offset:12      // ( 0, -1)
  s_waitcnt lgkmcnt(0)
  ACC 1, 8
  ACC 0, 11
  ds_read_b96 v[8:10], v3 offset:24       // (+1, -1)
  ds_read_b96 v[11:13], v3 offset:120     // (-1,  0)
  s_waitcnt lgkmcnt(0)
  ACC 0, 8
  ACC 0, 11
  ds_read_b96 v[8:10], v3 offset:144      // (+1,  0)
  ds_read_b96 v[11:13], v3 offset:240     // (-1, +1)
  s_waitcnt lgkmcnt(0)
  ACC 0, 8
  ACC 0, 11
  ds_read_b96 v[8:10], v3 offset:252      // ( 0, +1)
  ds_read_b96 v[11:13], v3 offset:264     // (+1, +1)
  s_waitcnt lgkmcnt(0)
  ACC 0, 8
  ACC 0, 11
  v_med3_f32 v4, v4, v14, v17
  v_med3_f32 v5, v5, v15, v18
  v_med3_f32 v6, v6, v16, v19
  image_store v[4:7], v[1:2], s[24:31] dmask:0xf dim:SQ_RSRC_IMG_2D unorm
.Lend:
  s_endpgm
