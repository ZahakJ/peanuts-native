// PEANUTS: whether uncompressed SPARSE textures in CPU-accessible plain pools are tracked and whether 2D_ARRAY / SPARSE plain-pool mip copies are mirrored (vka_tex.c storage_mode,
// mirror_mip_storage, vka_tex_mirror_mip), free of Vulkan so the host unit test (dm/host/tests/t_android_sparse_plain.c) can check it.
#ifndef VKA_SPARSE_PLAIN_H
#define VKA_SPARSE_PLAIN_H

// Whether a SPARSE texture in a CPU-accessible plain pool is tracked from its first use (storage_mode).
// Default (all_on == 0): only block-compressed formats (DRAGON BALL Z: KAKAROT, #298).
// With sparse_plain_all on (all_on != 0; DM_VK_SPARSE_PLAIN_ALL overrides): uncompressed formats as well (Borderlands 3's BGRA8 landscape heightmaps / weightmaps).
static inline int sparse_plain_track_format(int comp, int track_on, int all_on) {
    return track_on && (comp || all_on) ? 1 : 0;
}

// Whether a texture target may have its CopyTextureToTexture mip copy mirrored into guest storage (mirror_mip_storage).
// Default (all_on == 0): 2D textures only. With sparse_plain_all on: 2D_ARRAY textures as well (per layer).
static inline int sparse_plain_mirror_target(int is_2d, int is_2d_array, int all_on) {
    return is_2d || (all_on && is_2d_array) ? 1 : 0;
}

// Whether an empty SPARSE plain-pool destination qualifies for mip-copy mirroring without tex_flush_upload (vka_tex_mirror_mip).
// Default (all_on == 0): off (requires registration or prior storage tracking, as before). With sparse_plain_all on: enabled while track_on is set.
static inline int sparse_plain_mirror_dst(int sparse, int track_on, int all_on) {
    return all_on && sparse && track_on ? 1 : 0;
}
#endif
