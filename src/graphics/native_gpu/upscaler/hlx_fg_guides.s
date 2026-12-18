// One wave per 8x8 tile. Full-size, unmirrored device depth and motion.
// Same SGPRs and first 128 descriptor bytes as fg_guides.s, followed by
// two HLX destination T#s. Store the original floats through the image
// descriptors before packing the separate FG motion plane as R16G16F.
  s_load_dwordx8 s[8:15], s[0:1], 0x00
  s_load_dwordx8 s[16:23], s[0:1], 0x20
  s_load_dwordx4 s[24:27], s[0:1], 0x40
  s_load_dwordx4 s[28:31], s[0:1], 0x50
  s_load_dwordx8 s[32:39], s[0:1], 0x80
  s_load_dwordx8 s[40:47], s[0:1], 0xa0
  v_and_b32 v1, 7, v0
  v_lshrrev_b32 v2, 3, v0
  v_lshl_add_u32 v1, s6, 3, v1
  v_lshl_add_u32 v2, s7, 3, v2
  v_cmp_gt_u32 vcc, s2, v1
  v_cmp_gt_u32 s[48:49], s3, v2
  s_and_b64 exec, vcc, s[48:49]
  s_cbranch_execz .Lend
  s_waitcnt lgkmcnt(0)
  image_load v4, v[1:2], s[8:15] dmask:0x1 dim:SQ_RSRC_IMG_2D unorm
  image_load v[5:6], v[1:2], s[16:23] dmask:0x3 dim:SQ_RSRC_IMG_2D unorm
  v_mad_u32_u24 v3, v2, s4, v1
  s_waitcnt vmcnt(0)
  image_store v4, v[1:2], s[32:39] dmask:0x1 dim:SQ_RSRC_IMG_2D unorm
  image_store v[5:6], v[1:2], s[40:47] dmask:0x3 dim:SQ_RSRC_IMG_2D unorm
  v_cvt_pkrtz_f16_f32 v7, v5, v6
  buffer_store_dword v4, v3, s[24:27], 0 idxen
  buffer_store_dword v7, v3, s[28:31], 0 idxen
.Lend:
  s_endpgm
