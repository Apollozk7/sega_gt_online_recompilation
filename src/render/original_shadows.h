#pragma once
#include <algorithm>
#include <cstdint>

namespace sgt::host
{
// Verified original blended shadow overlay texture keys (sorted for binary_search).
// Opaque/alpha-tested shaded surfaces (e.g. rock/grass/vending machines) stay intact.
inline bool original_shadow_texture_key(uint32_t texture_key)
{
    static constexpr uint32_t textures[]{
        0x00001c0e, // k_me_kage.dds (legacy garage key)
        0x00001c19, // k_tate_ki_kage.dds (legacy garage key)
        0x001001f8, // kage_kage.dds
        0x00d00004, // bar_bokasi.dds
        0x01f000e3, // parm_shadow01.dds
        0x02200076, // cs07_shd01a.dds
        0x02200077, // cs07_shd01b.dds
        0x02200078, // cs07_shd02a.dds
        0x0250007b, // cs00_y_ki02a_kage.dds
        0x0250007f, // cs00_y_ki04a_kage.dds
        0x02500085, // cs00_y_ki07a_kage.dds
        0x02500093, // cs10_y_kage01a.dds
        0x02500094, // cs10_y_kage02a.dds
        0x025000b6, // iwakage.dds
        0x02600094, // cs10_y_kage02a.dds
        0x026000b4, // iwakage.dds
        0x0270007a, // cs00_y_ki03a_kage.dds
        0x02700080, // cs00_y_ki06a_kage.dds
        0x02700082, // cs00_y_ki07a_kage.dds
        0x02700091, // cs10_y_kage01a.dds
        0x02700092, // cs10_y_kage02a.dds
        0x027000b2, // iwakage.dds
        0x06300012, // k_me_kage.dds
        0x0630001d, // k_tate_ki_kage.dds
        0x07200007, // showroom2_kage.dds
        0x07700008, // kage1.dds
        0x08400004, // ac_kage00a.dds
        0x08400029, // ame_kage1.dds
        0x0840002a, // ame_kage2.dds
        0x0840002b, // ame_kage3.dds
        0x0840002c, // ame_kage5.dds
        0x0840002d, // ame_kage8.dds
        0x08400067, // ame_tree_d2kage_M.dds
        0x08400083, // c02_ovl_treekage0_M.dds
        0x08400084, // c02_ovl_treekage1_M.dds
        0x0850002b, // c14_kage_other.dds
        0x0850002c, // c14_kage_tree2_M.dds
        0x0850002d, // c14_kage_tree3_M.dds
        0x0850002e, // c14_kage_tree_M.dds
        0x0930002b, // c14_kage_other.dds
        0x0930002c, // c14_kage_tree2_M.dds
        0x0930002e, // c14_kage_tree_M.dds
        0x09400048, // cs16_ki_h01a.dds
        0x0980000c, // acaikage0a.dds
        0x0980000d, // acaikage2a.dds
        0x098000ae, // shadow01_M.dds
        0x098000cb, // wood_shadow01.dds
        0x098000cc, // wood_shadow02.dds
        0x098000ce, // yorozu_shadow01.dds
        0x0a80009b, // leaf_daish.dds
        0x0ac00004, // X8_gt90_wingshadow2.dds
        0x0ad00016, // kage_black.dds
        0x0c4000b2, // cs20_y_kussyon_kage_M.dds
        0x0c4000c8, // cs20_y_tire_kage_M.dds
        0x0d6000e6, // parm_shadow01.dds
        0x0d900016, // c07r_shd_a.dds
        0x0d900017, // c07r_shd_b.dds
        0x0d900018, // c07r_shd_c.dds
        0x0d90006a, // cs07_shd02a.dds
        0x0dc0007a, // cs00_y_ki02a_kage.dds
        0x0dc0007e, // cs00_y_ki04a_kage.dds
        0x0dc00084, // cs00_y_ki07a_kage.dds
        0x0dc00092, // cs10_y_kage01a.dds
        0x0dc00093, // cs10_y_kage02a.dds
        0x0dc000b5, // iwakage.dds
        0x0e200094, // cs10_y_kage02a.dds
        0x0e2000b4, // iwakage.dds
        0x0e30007a, // cs00_y_ki03a_kage.dds
        0x0e300080, // cs00_y_ki06a_kage.dds
        0x0e300082, // cs00_y_ki07a_kage.dds
        0x0e300091, // cs10_y_kage01a.dds
        0x0e300092, // cs10_y_kage02a.dds
        0x0e3000b2, // iwakage.dds
        0x0e500045, // c14r_kage00_M.dds
        0x0e500046, // c14r_kage01_M.dds
        0x0e500047, // c14r_kage02_M.dds
        0x0e90000d, // shadow.dds
        0x0f2000ad, // cs20_y_kussyon_kage_M.dds
        0x0f2000c3, // cs20_y_tire_kage_M.dds
    };
    return std::binary_search(std::begin(textures), std::end(textures), texture_key);
}
} // namespace sgt::host
