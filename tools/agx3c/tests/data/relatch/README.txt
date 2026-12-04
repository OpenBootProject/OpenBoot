RELATCH fixtures (RELATCH.md). DXIL = the UMD's own DXBC -> DXIL path: fxc cs_5_0 (EWDK 10.0.28000) then dxbc2dxil_probe_x64 "in-driver" output (*.drv.bin), byte sizes equal the UMD log:
  oit_clear_cs.dxil      Diligent Tutorial29_OIT clear_oit_layers.csh, THREAD_GROUP_SIZE=16, NUM_OIT_LAYERS=4 (1432 bytes; UMD log hash 0xd671e7ad2a8693e9, 260 B / 36 instr before the fix)
  sort_transpose_cs.dxil ComputeShaderSort11 MatrixTranspose (UAVCS-DECODE-data/hlsl/h_sort.hlsl; 268 B / 30 instr before the fix)
  cbrace_z_cs.dxil       win/apps/cbraceprobe mode z (o[tid] = cb0[0].z)
  cbrace_y_cs.dxil       win/apps/cbraceprobe mode y (o[tid] = cb0[0].y, control: one ld64 pair)
