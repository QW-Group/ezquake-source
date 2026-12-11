/*
Copyright (C) 2001-2002 A Nourai

This program is free software; you can redistribute it and/or
modify it under the terms of the GNU General Public License
as published by the Free Software Foundation; either version 2
of the License, or (at your option) any later version.

This program is distributed in the hope that it will be useful,
but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  

See the GNU General Public License for more details.

You should have received a copy of the GNU General Public License
along with this program; if not, write to the Free Software
Foundation, Inc., 59 Temple Place - Suite 330, Boston, MA  02111-1307, USA.

	$Id: fmod.c,v 1.12 2007-09-14 13:29:28 disconn3ct Exp $
*/

#include "quakedef.h"
#include "fmod.h"
#include "sha1.h"
#include "rulesets.h"

typedef qbool (*pRulesetFilter)(const char* modelName);

typedef struct check_models_hashes_entry_s {
	const unsigned int hash[5];
	struct check_models_hashes_entry_s* next;
} check_models_hashes_entry_t;

// original models
static const int progs_armor_mdl_FMOD_DM_FMOD_TF[5]				= {0x18d1b8ef, 0xfe43d973, 0xbb104313, 0xef6a9090, 0x2b048696};
static const int progs_backpack_mdl_FMOD_DM_FMOD_TF[5]			= {0x80cedaeb, 0x18f7d282, 0xa911e7c2, 0xffe609aa, 0x050a6005};
static const int progs_bolt2_mdl_FMOD_DM_FMOD_TF[5]				= {0x14fba8de, 0x99237ae4, 0xc8806043, 0xebeea454, 0x024a99a9};
static const int progs_end1_mdl_FMOD_DM_FMOD_TF[5]				= {0xd1fed19f, 0x5d67c632, 0x1d72a0e6, 0x14ab39d7, 0x4bf435c4};
static const int progs_end2_mdl_FMOD_DM_FMOD_TF[5]				= {0x98eee620, 0x107acd79, 0x8331620d, 0x2a9a1848, 0x64d29e1a};
static const int progs_end3_mdl_FMOD_DM_FMOD_TF[5]				= {0x7f1e336d, 0xe04f4bb0, 0x4ac25a1a, 0x2caedde7, 0x09973319};
static const int progs_end4_mdl_FMOD_DM_FMOD_TF[5]				= {0xa4b572aa, 0xdd00c38d, 0x130f8da2, 0x797f0e55, 0xcca52b76};
static const int progs_eyes_mdl_FMOD_DM_FMOD_TF[5]				= {0x276f25a8, 0xc6b8f782, 0x3ef75d52, 0x911d163e, 0x5d79e557};
static const int progs_g_light_mdl_FMOD_DM_FMOD_TF[5]			= {0xcb9b9366, 0x1fd74d91, 0x9a6a82f6, 0x5d6b2e3e, 0xc458f5ac};
static const int progs_g_nail_mdl_FMOD_DM_FMOD_TF[5]			= {0x7b209f71, 0xa77cd00f, 0x91f24953, 0x932f264b, 0x350e7440};
static const int progs_g_nail2_mdl_FMOD_DM_FMOD_TF[5]			= {0x97cb4499, 0x88e3e11a, 0xecec6eca, 0x883f6c8f, 0xac7ecf0c};
static const int progs_g_rock_mdl_FMOD_DM_FMOD_TF[5]			= {0x9017dd83, 0x150d954c, 0x9b5f4544, 0x10843b72, 0x4697068e};
static const int progs_g_rock2_mdl_FMOD_DM_FMOD_TF[5]			= {0x5a47ec20, 0xd0211cdc, 0xd6b8af60, 0xaf813eab, 0xba330b5b};
static const int progs_g_shot_mdl_FMOD_DM_FMOD_TF[5]			= {0x35a735e1, 0xc1ee6090, 0x9f8940b5, 0x6cdefd1c, 0x7eec1d67};
static const int progs_gib1_mdl_FMOD_DM_FMOD_TF[5]				= {0x99dc9ea4, 0x6e9bf74a, 0x25710a1e, 0x701fc77b, 0x09777092};
static const int progs_gib2_mdl_FMOD_DM_FMOD_TF[5]				= {0x5ac3e29b, 0xd66358d9, 0x1044d27a, 0xb3da48ad, 0x5f1e9fbb};
static const int progs_gib3_mdl_FMOD_DM_FMOD_TF[5]				= {0xc6558e61, 0x13ea4f63, 0x20c9da45, 0x0640212e, 0x7b98f350};
static const int progs_grenade_mdl_FMOD_DM_FMOD_TF[5]			= {0x60dfffb8, 0xfc871f0c, 0xd9f3c325, 0x61aadcaf, 0x0ec37cbf};
static const int progs_invisibl_mdl_FMOD_DM_FMOD_TF[5]			= {0x23e2f389, 0x8479657f, 0x437e0d25, 0xee100bae, 0xbad6a775};
static const int progs_invulner_mdl_FMOD_DM_FMOD_TF[5]			= {0x987ee175, 0xfd0d4f35, 0x06d2641c, 0x725c0dc8, 0x871f537a};
static const int progs_missile_mdl_FMOD_DM_FMOD_TF[5]			= {0x9adfeee8, 0x185872c1, 0xb3bb36f8, 0x996e29ab, 0xd46ab2a9};
static const int progs_quaddama_mdl_FMOD_DM_FMOD_TF[5]			= {0x2760f663, 0x32dc8405, 0x057563df, 0x9614c3a7, 0x0125949b};
static const int progs_s_spike_mdl_FMOD_DM_FMOD_TF[5]			= {0xf308f8e5, 0xcdc242e2, 0x4f71b01f, 0xafb9880a, 0x52198e9f};
static const int progs_spike_mdl_FMOD_DM_FMOD_TF[5]				= {0xebd9adaf, 0xfb3b2f28, 0x67cc2c34, 0x926ec21a, 0x09e1a233};
static const int progs_suit_mdl_FMOD_DM_FMOD_TF[5]				= {0xb7dcb9dd, 0xed8da03b, 0x416efc5e, 0x8ee38d5a, 0x4063bf25};
static const int progs_player_mdl_FMOD_DM[5]					= {0x95ca0ab4, 0x021be62e, 0x6655e9a5, 0xd4a7ef1c, 0xb484582f};
static const int progs_player_mdl_FMOD_TF[5]					= {0x8fcab658, 0x027a97ef, 0xa96eee3d, 0xc1e44f46, 0x18a533c9};
static const int progs_tf_flag_mdl_FMOD_TF[5]					= {0x6e969df0, 0xc91b9eef, 0x84cb1a40, 0xcaee122e, 0x1b1d3d28};
static const int progs_stag_mdl_FMOD_TF[5]						= {0x6e970df0, 0xc91b9eef, 0x84cb1a40, 0xcaee122e, 0x1b1d3d28};
static const int progs_basrkey_bsp_FMOD_TF[5]					= {0x6e971df0, 0xc11b9eef, 0x84cb1a40, 0xcaee122e, 0x1b1d3d28};
static const int progs_basbkey_bsp_FMOD_TF[5]					= {0x6e972df0, 0xc21b9eef, 0x84cb1a40, 0xcaee122e, 0x1b1d3d28};
static const int progs_w_s_key_mdl_FMOD_TF[5]					= {0x6e973df0, 0xc31b9eef, 0x84cb1a40, 0xcaee122e, 0x1b1d3d28};
static const int progs_w_g_key_mdl_FMOD_TF[5]					= {0x6e974df0, 0xc41b9eef, 0x84cb1a40, 0xcaee122e, 0x1b1d3d28};
static const int progs_b_g_key_mdl_FMOD_TF[5]					= {0x6e975df0, 0xc51b9eef, 0x84cb1a40, 0xcaee122e, 0x1b1d3d28};
static const int progs_b_s_key_mdl_FMOD_TF[5]					= {0x6e976df0, 0xc61b9eef, 0x84cb1a40, 0xcaee122e, 0x1b1d3d28};
static const int progs_ff_flag_mdl_FMOD_TF[5]					= {0x6e977df0, 0xc71b9eef, 0x84cb1a40, 0xcaee122e, 0x1b1d3d28};
static const int progs_harbflag_mdl_FMOD_TF[5]					= {0x6e978df0, 0xc81b9eef, 0x84cb1a40, 0xcaee122e, 0x1b1d3d28};
static const int progs_princess_mdl_FMOD_TF[5]					= {0x6e979df0, 0xc92b9eef, 0x84cb1a40, 0xcaee122e, 0x1b1d3d28};
static const int progs_turrbase_mdl_FMOD_TF[5]					= {0x0cda73d5, 0x822703cb, 0x9e6cbe6b, 0x94fb95f7, 0xc7c04bed};
static const int progs_turrgun_mdl_FMOD_TF[5]					= {0x314b126f, 0x7d8d7cb5, 0x8df185c8, 0x1f3662f7, 0xa272957b};
static const int progs_disp_mdl_FMOD_TF[5]						= {0x5596fa4a, 0xd94e2457, 0x140f84df, 0x5859dda8, 0xe96752fc};
static const int progs_tf_stan_mdl_FMOD_TF[5]					= {0x1b732a1b, 0x763069c2, 0xe779e270, 0x252b9daa, 0xddf7db2a};
static const int progs_hgren2_mdl_FMOD_TF[5]					= {0x1dc3715f, 0x58c53c0f, 0xdb1504fc, 0xab354bdf, 0x6aacee97};
static const int progs_grenade2_mdl_FMOD_TF[5]					= {0x4b116cef, 0xebc6f074, 0x2acdea73, 0x876a8716, 0xe5e7409d};
static const int progs_detpack_mdl_FMOD_TF[5]					= {0xaf73d4e1, 0x0c98dc38, 0x6d3983c0, 0xd7a70033, 0x616a675e};
static const int progs_s_bubble_spr_FMOD_DM_FMOD_TF[5]			= {0x3dbefaf2, 0x73b38654, 0x70910774, 0xdfe285f3, 0x4db5d90e};
static const int progs_s_explod_spr_FMOD_DM_FMOD_TF[5]			= {0x295a7b06, 0xacdf1f88, 0x50a20894, 0x5c75905f, 0xb9d95d0b};
static const int maps_b_bh100_bsp_FMOD_DM_FMOD_TF[5]			= {0x65e7e302, 0x94a85b4d, 0x8092e674, 0xf700e5f0, 0xde667fcc};
static const int sound_buttons_airbut1_wav_FMOD_DM_FMOD_TF[5]	= {0x47d5141e, 0xc925e8eb, 0x26e5583c, 0xc8dfd021, 0x226792ef};
static const int sound_items_armor1_wav_FMOD_DM_FMOD_TF[5]		= {0x44488db0, 0xef0b0a1d, 0x3acda8b4, 0x3d87b467, 0xe4dd4fcc};
static const int sound_items_damage_wav_FMOD_DM_FMOD_TF[5]		= {0x197778ac, 0x92a252c5, 0x90c30256, 0x7ba6f264, 0x56ab654f};
static const int sound_items_damage2_wav_FMOD_DM_FMOD_TF[5]		= {0x719a9b4d, 0x1c76b218, 0xfcbf979f, 0x5ea5e6fa, 0x68afda0e};
static const int sound_items_damage3_wav_FMOD_DM_FMOD_TF[5]		= {0xfa07de6c, 0x6e306d39, 0x7d18f3ed, 0x90272558, 0x63d01e7a};
static const int sound_items_health1_wav_FMOD_DM_FMOD_TF[5]		= {0xebdd17b2, 0xa1289b80, 0x7810e3f2, 0xdb8d01bf, 0x0b495a96};
static const int sound_items_inv1_wav_FMOD_DM_FMOD_TF[5]		= {0xa01240b8, 0xb588d430, 0xc62406e0, 0x39e59dfd, 0xad5a4b98};
static const int sound_items_inv2_wav_FMOD_DM_FMOD_TF[5]		= {0x9ab6025d, 0x2d9d24a2, 0xc127b17c, 0x019e908a, 0xa521f7d3};
static const int sound_items_inv3_wav_FMOD_DM_FMOD_TF[5]		= {0xfb785777, 0x9c622826, 0x6121d05c, 0xf42d5661, 0xa34a5429};
static const int sound_items_itembk2_wav_FMOD_DM_FMOD_TF[5]		= {0x178c519b, 0x3b030527, 0x759aaed2, 0xf7dca7d7, 0xf01a1e36};
static const int sound_player_land_wav_FMOD_DM_FMOD_TF[5]		= {0xb8bb5e41, 0xf087ad8e, 0x13323cd5, 0x2e2d2052, 0x338e9e38};
static const int sound_player_land2_wav_FMOD_DM_FMOD_TF[5]		= {0x6c13b55c, 0xc46c1589, 0xeeabac42, 0x087cd24e, 0xd9552386};
static const int sound_misc_outwater_wav_FMOD_DM_FMOD_TF[5]		= {0x9cb6fc36, 0x9c20e9ba, 0x595f8418, 0x50e76d9f, 0xa7503dfd};
static const int sound_weapons_pkup_wav_FMOD_DM_FMOD_TF[5]		= {0x05a43523, 0x09bbab60, 0x77ce67a0, 0xb52fe23d, 0xf2715701};
static const int sound_player_plyrjmp8_wav_FMOD_DM_FMOD_TF[5]	= {0x75e2e946, 0xc9ad54f2, 0x6cd47b03, 0xeef0c9d4, 0x5d3386da};
static const int sound_items_protect_wav_FMOD_DM_FMOD_TF[5]		= {0x38ff1351, 0x7d6799c7, 0x7577256d, 0xbf233192, 0xb6223baa};
static const int sound_items_protect2_wav_FMOD_DM_FMOD_TF[5]	= {0x588dd159, 0xae489f2c, 0x22f7118e, 0x487eeb4c, 0x3c54c997};
static const int sound_items_protect3_wav_FMOD_DM_FMOD_TF[5]	= {0x869a1143, 0xc9e6a404, 0xcbd5d90e, 0xa1b57e4c, 0xae77dd20};
static const int sound_items_r_item1_wav_FMOD_DM_FMOD_TF[5]     = {0xdde12941, 0xfbb3b804, 0x776cf5fa, 0xe81df8ea, 0xa1429f63};
static const int sound_items_r_item2_wav_FMOD_DM_FMOD_TF[5]     = {0xd9da4047, 0x5a7b191a, 0xc02d860d, 0x18f679de, 0xc47bd93a};
static const int sound_misc_water1_wav_FMOD_DM_FMOD_TF[5]		= {0x8625dbc7, 0xbaf30ae6, 0xfdb53965, 0x2d7eb9d6, 0xf9fd9304};
static const int sound_misc_water2_wav_FMOD_DM_FMOD_TF[5]		= {0xccda75ec, 0xfb5cd780, 0xe2d73b5b, 0x9f3560ad, 0x4e116b85};

static const int sound_misc_menu1_wav_FMOD_DM_FMOD_TF[5]		= {0x2e19b817, 0x0c0e1c5f, 0xd7a0ecf8, 0xb278c27e, 0xb0e1923c};
static const int sound_misc_menu2_wav_FMOD_DM_FMOD_TF[5]		= {0xd6719ab1, 0x0a407e2b, 0xb03a053b, 0x2a4bc2cb, 0x61cd7ff3};
static const int sound_misc_menu3_wav_FMOD_DM_FMOD_TF[5]		= {0xae120b9a, 0x3a217d2e, 0xc34f0990, 0x2d4332ed, 0x97c18f76};
static const int sound_misc_talk_wav_FMOD_DM_FMOD_TF[5]			= {0x5b15321c, 0x1af2d826, 0xb0228e9f, 0x49c06f56, 0xa8355e8b};
static const int sound_misc_basekey_wav_FMOD_DM_FMOD_TF[5]		= {0x926134ce, 0x22806dd3, 0x1952624a, 0x8f43f7e9, 0xa6fdfe64};
static const int sound_doors_runeuse_wav_FMOD_DM_FMOD_TF[5]		= {0xf41d6d59, 0xe99b93e8, 0x15edfd25, 0x668a499c, 0x1ac62572};

static const int gfx_colormap_lmp_FMOD_DM_FMOD_TF[5]			= {0xa93b3795, 0x17016397, 0x0a761d38, 0x4866e67d, 0x3c2a2a75};
static const int gfx_palette_lmp_FMOD_DM_FMOD_TF[5]			= {0xa6a2e242, 0xbad0f7da, 0xe263351f, 0x6d51f8ad, 0x49a45d4a};

// Quake id1 pak0.pak and pak1.pak. Sorted by path for bsearch.
static const default_asset_t default_assets[] = {
	{ "gfx/bigbox.lmp", 5192, (const int[5]) { 0x35889d8b, 0xd363de7d, 0xfd96888a, 0x435d5636, 0xc2bbe5a8 } },
	{ "gfx/box_bl.lmp", 72, (const int[5]) { 0x164a2657, 0x0c8a5844, 0x4255c0ab, 0x52f121f3, 0x56946d56 } },
	{ "gfx/box_bm.lmp", 136, (const int[5]) { 0x2f4d41d5, 0x5ce50669, 0x0b4c36ab, 0xf7d481cf, 0xb28db27f } },
	{ "gfx/box_br.lmp", 72, (const int[5]) { 0x7f11232f, 0x8cdfa436, 0x58b730d2, 0x0b0ec7b4, 0xc96773c3 } },
	{ "gfx/box_ml.lmp", 72, (const int[5]) { 0x479e62d7, 0x49066f7d, 0x91ea9add, 0x6851fac9, 0xefeb297a } },
	{ "gfx/box_mm.lmp", 136, (const int[5]) { 0x9c9b8f82, 0xa75218b6, 0xa4e61bfc, 0xf9578133, 0x0866f1f8 } },
	{ "gfx/box_mm2.lmp", 136, (const int[5]) { 0x809e360e, 0xe658f987, 0x1fa1447c, 0x77249091, 0x24c62700 } },
	{ "gfx/box_mr.lmp", 72, (const int[5]) { 0xc2d1c35a, 0x9200c5b0, 0x478be988, 0x46b9f0aa, 0x6fe2dc95 } },
	{ "gfx/box_tl.lmp", 72, (const int[5]) { 0xd829bd0c, 0x2c10a70b, 0x9c12ff2e, 0x528ea3ac, 0x9a58921b } },
	{ "gfx/box_tm.lmp", 136, (const int[5]) { 0xb97db0b3, 0x4fa6c78c, 0xf0bb5efc, 0xa71c616d, 0xf9e786ed } },
	{ "gfx/box_tr.lmp", 72, (const int[5]) { 0x660e9c8e, 0xddbd5172, 0xe0114155, 0x6d83ba03, 0x01cfa9f2 } },
	{ "gfx/colormap.lmp", 16385, gfx_colormap_lmp_FMOD_DM_FMOD_TF },
	{ "gfx/complete.lmp", 4616, (const int[5]) { 0x3b3f1b79, 0x0d32618f, 0x97b51985, 0xfaa91bc4, 0x489d150e } },
	{ "gfx/dim_drct.lmp", 3352, (const int[5]) { 0xc7dc556d, 0x471fd05c, 0xd6e999bd, 0xaee45d65, 0x1cdffdc4 } },
	{ "gfx/dim_ipx.lmp", 3352, (const int[5]) { 0xe0eee709, 0xd96ae8f4, 0xf183fd0d, 0x9c390263, 0xef615f73 } },
	{ "gfx/dim_modm.lmp", 3352, (const int[5]) { 0x36d658d8, 0x6c135e9c, 0x2c39d26f, 0xb2a7619e, 0xea38dd62 } },
	{ "gfx/dim_mult.lmp", 3352, (const int[5]) { 0x48093eb4, 0xbeaff1bc, 0x10d7ae6c, 0x6a4d580d, 0x29f7a013 } },
	{ "gfx/dim_tcp.lmp", 3352, (const int[5]) { 0x7eba2882, 0x9f954502, 0xfec0a4a4, 0x9c356065, 0x957596d7 } },
	{ "gfx/finale.lmp", 6920, (const int[5]) { 0xe4daa4d8, 0x75d0c03f, 0x6104e319, 0xcc083c86, 0x29100c70 } },
	{ "gfx/help0.lmp", 64008, (const int[5]) { 0x2ec3ad20, 0x2315b047, 0x18ff145d, 0xa7f2d4f7, 0xc69e4581 } },
	{ "gfx/help1.lmp", 64008, (const int[5]) { 0x0c10a359, 0xf0cf638c, 0xdf0e609b, 0xaf1b6adc, 0x3f7bb3e5 } },
	{ "gfx/help2.lmp", 64008, (const int[5]) { 0xa2a1b53e, 0x4a0e4b10, 0xaf9956c8, 0xf7bc86ed, 0x61155ebe } },
	{ "gfx/help3.lmp", 64008, (const int[5]) { 0xa9b0d934, 0x5db032aa, 0x860a1131, 0xe99e10f7, 0x4a3bc543 } },
	{ "gfx/help4.lmp", 64008, (const int[5]) { 0x0bec0cf7, 0x4269fe64, 0x4e91b5a4, 0xd75d9cd7, 0x54951e13 } },
	{ "gfx/help5.lmp", 64008, (const int[5]) { 0x6bcb6840, 0xc5fd0085, 0xf42296af, 0x5272f41d, 0x95756d79 } },
	{ "gfx/inter.lmp", 23048, (const int[5]) { 0xd100677d, 0xe978c236, 0x7b137556, 0x93465093, 0x3412f465 } },
	{ "gfx/loading.lmp", 3464, (const int[5]) { 0x36a8f800, 0x9559ad71, 0x11be8f59, 0xf4795ac0, 0xe888d8d4 } },
	{ "gfx/mainmenu.lmp", 26888, (const int[5]) { 0x6972fea8, 0xaf9686b3, 0x49066e26, 0xda91075b, 0x564c7632 } },
	{ "gfx/menudot1.lmp", 392, (const int[5]) { 0x45b7c4ce, 0x9dceb6d7, 0x70496f2e, 0x7635ac5b, 0x93042ecb } },
	{ "gfx/menudot2.lmp", 392, (const int[5]) { 0x5aec544c, 0x80869105, 0xf404fb19, 0x7cec2336, 0x0e1f3076 } },
	{ "gfx/menudot3.lmp", 392, (const int[5]) { 0x5e79b4c4, 0xd7df88f8, 0xd9b9ca7d, 0xda65aacd, 0x9b506b66 } },
	{ "gfx/menudot4.lmp", 392, (const int[5]) { 0x6f780874, 0x2876bc92, 0x292167d9, 0xd8d18e0d, 0xdd5bb890 } },
	{ "gfx/menudot5.lmp", 392, (const int[5]) { 0xe737f559, 0x687194a5, 0xc91eb98f, 0xfad1eca3, 0xe6c76e88 } },
	{ "gfx/menudot6.lmp", 392, (const int[5]) { 0xd89cbe6e, 0x6bca62f5, 0x714ac96e, 0x50b8e070, 0x61ad5d26 } },
	{ "gfx/menuplyr.lmp", 2696, (const int[5]) { 0xa41ef180, 0xa4889db7, 0x447e2688, 0x84973b2d, 0xae4b2e57 } },
	{ "gfx/mp_menu.lmp", 14856, (const int[5]) { 0x5e8cc4ba, 0x6b6f4d8f, 0x1c705890, 0x99be343e, 0x28c0ed7b } },
	{ "gfx/netmen1.lmp", 3352, (const int[5]) { 0x91cf433d, 0x9a17f4c3, 0xff011804, 0x7d8ffef1, 0x1b1d75cd } },
	{ "gfx/netmen2.lmp", 3352, (const int[5]) { 0x78c0cb33, 0x08778895, 0x385a121e, 0x5db6d1d2, 0x9c8443ef } },
	{ "gfx/netmen3.lmp", 3352, (const int[5]) { 0xdbaaa52c, 0xeac06ff3, 0xc27080af, 0x38c08982, 0x5f597dee } },
	{ "gfx/netmen4.lmp", 3352, (const int[5]) { 0x6bae3053, 0x27b8147c, 0x67a2b18d, 0xa6e0b3aa, 0xeaf9540a } },
	{ "gfx/netmen5.lmp", 3352, (const int[5]) { 0xee8a61ae, 0x39b8858b, 0x6ae2217c, 0xb8afbacd, 0xac954edf } },
	{ "gfx/p_load.lmp", 2504, (const int[5]) { 0xd0082b66, 0x05b5fdb8, 0xd3e1dddc, 0x3b34714c, 0x9f488538 } },
	{ "gfx/p_multi.lmp", 5192, (const int[5]) { 0xedeea18e, 0xc51b5068, 0x7e221c2e, 0x48846d35, 0x937dc0bb } },
	{ "gfx/p_option.lmp", 3464, (const int[5]) { 0x5103d12a, 0x32f78cd5, 0x45e92848, 0xc92c6ef3, 0x5c78eb32 } },
	{ "gfx/p_save.lmp", 2120, (const int[5]) { 0x0b17e293, 0x461a3fd8, 0xef5ef78d, 0xa32718bf, 0xc85b0308 } },
	{ "gfx/palette.lmp", 768, gfx_palette_lmp_FMOD_DM_FMOD_TF },
	{ "gfx/pause.lmp", 3080, (const int[5]) { 0x74b6c51c, 0x6a467c20, 0x7fbbf444, 0xab440b75, 0x05a4adf5 } },
	{ "gfx/pop.lmp", 256, (const int[5]) { 0x5b4433ce, 0x09fd3538, 0x5ac7fd10, 0xe2c112b7, 0xd2c9e088 } },
	{ "gfx/qplaque.lmp", 4616, (const int[5]) { 0x6a8422e1, 0x6e781448, 0xc4924f35, 0x1e9f002b, 0xa2650019 } },
	{ "gfx/ranking.lmp", 4040, (const int[5]) { 0xa07093cf, 0xd0b269ca, 0xa28d0e07, 0x9a1e5ce6, 0x0f19ae6f } },
	{ "gfx/sell.lmp", 64008, (const int[5]) { 0xf49868cb, 0x4e622ba8, 0x6e69f5c4, 0xb8940dc9, 0xf4df7fc4 } },
	{ "gfx/sp_menu.lmp", 14856, (const int[5]) { 0x33168547, 0xa16dfee6, 0xe765530e, 0x27e42b76, 0x70361147 } },
	{ "gfx/ttl_cstm.lmp", 4424, (const int[5]) { 0xa124ec3d, 0x52a97bfb, 0x40e46d08, 0x37c8fb25, 0xa3228e81 } },
	{ "gfx/ttl_main.lmp", 2312, (const int[5]) { 0xe8645003, 0x21318cdf, 0xbabcdb00, 0xdf040784, 0x9370c69e } },
	{ "gfx/ttl_sgl.lmp", 3080, (const int[5]) { 0xbf1687a4, 0xaa9f4761, 0x9c4c9187, 0xeea763a1, 0x4ad39232 } },
	{ "gfx/vidmodes.lmp", 5192, (const int[5]) { 0x9fd4f8cf, 0xd946fc74, 0xad96c1b8, 0xaa466415, 0x681f09d7 } },
	{ "maps/b_batt0.bsp", 5044, (const int[5]) { 0xed312ce8, 0x92435d37, 0x374777d1, 0x94639762, 0x2c2dd7cb } },
	{ "maps/b_batt1.bsp", 4620, (const int[5]) { 0xa020e3e1, 0x1e31cec9, 0xaf5a746e, 0x11faafd0, 0xfc3d65ff } },
	{ "maps/b_bh10.bsp", 3936, (const int[5]) { 0x215abb6f, 0xb9da57bb, 0xc10bbf05, 0x889f18ca, 0xb2c1ec09 } },
	{ "maps/b_bh100.bsp", 8820, maps_b_bh100_bsp_FMOD_DM_FMOD_TF },
	{ "maps/b_bh25.bsp", 8872, (const int[5]) { 0x3a9bff04, 0x7006f952, 0x17ae8d10, 0xe42e8869, 0x4178c607 } },
	{ "maps/b_exbox2.bsp", 4676, (const int[5]) { 0x9f729ffa, 0xab52a660, 0x8d3c10fd, 0xf5639878, 0x0f04e7b0 } },
	{ "maps/b_explob.bsp", 10220, (const int[5]) { 0xdb0dd101, 0x2fdfc375, 0x70332dad, 0xec1faad1, 0x4c22bf67 } },
	{ "maps/b_nail0.bsp", 5044, (const int[5]) { 0xef75ae8c, 0x16616073, 0x632fe21f, 0xa77f1726, 0x05907c75 } },
	{ "maps/b_nail1.bsp", 5044, (const int[5]) { 0xe6bfaf67, 0x742a708f, 0xfbd85001, 0x0a002b5d, 0xcb7efba2 } },
	{ "maps/b_rock0.bsp", 2956, (const int[5]) { 0x6875cc9e, 0x8abdc373, 0x87594dd0, 0xc282fd98, 0x5976658d } },
	{ "maps/b_rock1.bsp", 2944, (const int[5]) { 0x94785fb2, 0x774d4592, 0x1ba56a3e, 0xa0f1512f, 0x6e3c80ef } },
	{ "maps/b_shell0.bsp", 5044, (const int[5]) { 0xbae0c678, 0x9e6d4cae, 0x043e89d9, 0xf33f97ed, 0x18c7d8da } },
	{ "maps/b_shell1.bsp", 5044, (const int[5]) { 0x9f21f62d, 0x4c164f0e, 0x6fbcde5f, 0x1a2b3791, 0x39c30a95 } },
	{ "maps/dm1.bsp", 547708, (const int[5]) { 0x4ce59ddd, 0xc7f7d710, 0x163df895, 0xcb8f1950, 0x6bbd2e08 } },
	{ "maps/dm2.bsp", 907384, (const int[5]) { 0x0af719d9, 0x1e13b0ae, 0xeea11934, 0x3d04f5ac, 0x7acc6295 } },
	{ "maps/dm3.bsp", 950200, (const int[5]) { 0xc2e12151, 0xca0352cb, 0xacbb45bd, 0x3b2843b7, 0x6b571620 } },
	{ "maps/dm4.bsp", 354708, (const int[5]) { 0x5cee9a8e, 0xdc2d665d, 0xb986c696, 0x26f01471, 0xb89a41de } },
	{ "maps/dm5.bsp", 476836, (const int[5]) { 0x56be294d, 0x1d42fc06, 0xf856696f, 0x8fff96f7, 0xc5ce81f5 } },
	{ "maps/dm6.bsp", 455852, (const int[5]) { 0xe3d43384, 0xc94a1556, 0x03de1358, 0x31b27b11, 0xa830bb7f } },
	{ "maps/e1m1.bsp", 1365176, (const int[5]) { 0xb534c5b0, 0x2199293c, 0x3517cbb1, 0x4d0e628c, 0x0ee91393 } },
	{ "maps/e1m2.bsp", 1332228, (const int[5]) { 0x2de17fb1, 0x44a5270d, 0x82999947, 0x80070444, 0x1e95a650 } },
	{ "maps/e1m3.bsp", 1249944, (const int[5]) { 0x9a131c43, 0xf4600507, 0xa4f92ad0, 0xa12cc8d8, 0x15ce9c51 } },
	{ "maps/e1m4.bsp", 1411452, (const int[5]) { 0x608e8708, 0x792baa64, 0x5a234968, 0xe6add10f, 0x90f391cd } },
	{ "maps/e1m5.bsp", 1324060, (const int[5]) { 0x00b267a1, 0x1ea2e5ed, 0x87109adc, 0x226992d8, 0x80cb0cae } },
	{ "maps/e1m6.bsp", 1065080, (const int[5]) { 0x9937783d, 0xb058a12f, 0x8c5b4242, 0xc20c66fe, 0x0e0a87be } },
	{ "maps/e1m7.bsp", 607420, (const int[5]) { 0x2bdf72f6, 0xd4f64cbd, 0xbac18398, 0x4e0ea2a9, 0xb3c7fc10 } },
	{ "maps/e1m8.bsp", 924116, (const int[5]) { 0xc30a1688, 0x20031a32, 0xe0e1f82c, 0x686d622b, 0xe6801cf0 } },
	{ "maps/e2m1.bsp", 1400104, (const int[5]) { 0x0f14ba29, 0x4c913354, 0x65f6c331, 0xf2a75998, 0x6a121135 } },
	{ "maps/e2m2.bsp", 1304244, (const int[5]) { 0x15ac99d4, 0x501185f0, 0x47242a3d, 0x4326734a, 0x68260faf } },
	{ "maps/e2m3.bsp", 1332084, (const int[5]) { 0xba1926aa, 0x60df1830, 0x78005a5f, 0xf144d238, 0xdc524331 } },
	{ "maps/e2m4.bsp", 1298856, (const int[5]) { 0x28b176f3, 0xd6ce9f92, 0xd5723ece, 0xaa463bc8, 0x45bc66ab } },
	{ "maps/e2m5.bsp", 1368444, (const int[5]) { 0x52d9f4f0, 0xfed74b38, 0x60d4f81f, 0x0579839f, 0xef86dadb } },
	{ "maps/e2m6.bsp", 1227392, (const int[5]) { 0xd9dc9c22, 0x06395998, 0x7332a917, 0x2c1dd698, 0x8cb4a433 } },
	{ "maps/e2m7.bsp", 1384072, (const int[5]) { 0xb31a95c8, 0x39beba17, 0x0074faea, 0xfdb04727, 0xfa405781 } },
	{ "maps/e3m1.bsp", 1353580, (const int[5]) { 0x6e9c761a, 0x4104523e, 0x9d00d365, 0x61c681fa, 0x1f522798 } },
	{ "maps/e3m2.bsp", 1039524, (const int[5]) { 0x16473013, 0x17ec8ddf, 0x1f73c81d, 0xc82998d0, 0x0a7ecd45 } },
	{ "maps/e3m3.bsp", 964644, (const int[5]) { 0xc0a52f0c, 0x0a8da8f4, 0x921becd4, 0xc00ef340, 0x6505de33 } },
	{ "maps/e3m4.bsp", 1373132, (const int[5]) { 0xbfe981ae, 0xc1fca230, 0x72c2541d, 0x9a57c8c3, 0xdcd23337 } },
	{ "maps/e3m5.bsp", 1434492, (const int[5]) { 0x89c0cf91, 0x901a1e2a, 0x0bc62e07, 0x3d7fb114, 0x0ccc38d3 } },
	{ "maps/e3m6.bsp", 1387832, (const int[5]) { 0x6520e3e4, 0xe23c0a48, 0x30244df1, 0x057bb0a6, 0xbb01e3f2 } },
	{ "maps/e3m7.bsp", 1072644, (const int[5]) { 0xceece54b, 0xaedb9b5f, 0x37c6bbcd, 0x30a95dd9, 0x48ced67a } },
	{ "maps/e4m1.bsp", 1362668, (const int[5]) { 0x1cfa06b2, 0x1394faab, 0x488e2bd7, 0x0c96a5fa, 0xcf857895 } },
	{ "maps/e4m2.bsp", 1125588, (const int[5]) { 0x0f1b9366, 0xa896ca44, 0xcd4115bb, 0xbc432c00, 0xf47b313f } },
	{ "maps/e4m3.bsp", 1327056, (const int[5]) { 0xad9f8f16, 0x2968f9e8, 0x7d0109a7, 0x3483121b, 0x95748fb2 } },
	{ "maps/e4m4.bsp", 1314340, (const int[5]) { 0x52d73a2a, 0x8d816579, 0xe63a524a, 0x30b10179, 0xd91abc78 } },
	{ "maps/e4m5.bsp", 1304524, (const int[5]) { 0x22abe906, 0x955e9265, 0xf2a2235f, 0x81728cb3, 0xe813df3b } },
	{ "maps/e4m6.bsp", 1199816, (const int[5]) { 0x1bbef9ea, 0x60742510, 0x08252bce, 0xdc549aa5, 0x62f7b88b } },
	{ "maps/e4m7.bsp", 1495232, (const int[5]) { 0x43cb0100, 0x571aed1b, 0x05e09005, 0x799b9670, 0xfde4d6fa } },
	{ "maps/e4m8.bsp", 1124944, (const int[5]) { 0xfeb2d402, 0x7abc857f, 0x9cb27f64, 0xf00e3630, 0xbb532968 } },
	{ "maps/end.bsp", 467624, (const int[5]) { 0x5a9c1a1e, 0x19373edb, 0x36f05067, 0x91260168, 0x87bc14b1 } },
	{ "maps/start.bsp", 1433792, (const int[5]) { 0xd132e56a, 0x496d2315, 0x9a8a95fd, 0xe52fcb21, 0x43e053e0 } },
	{ "progs/armor.mdl", 44076, progs_armor_mdl_FMOD_DM_FMOD_TF },
	{ "progs/b_g_key.mdl", 5716, (const int[5]) { 0xda1cf62d, 0x4cb637e8, 0xc9217cbb, 0x8630cdde, 0xbd0a9a6f } },
	{ "progs/b_s_key.mdl", 5716, (const int[5]) { 0x0dfb73c7, 0x21b0db29, 0xa2cfdc93, 0x53fdbc56, 0x51b79983 } },
	{ "progs/backpack.mdl", 19348, progs_backpack_mdl_FMOD_DM_FMOD_TF },
	{ "progs/bolt.mdl", 20644, (const int[5]) { 0xaea9d928, 0x6b0d09c8, 0x86ed85a2, 0xea5938b9, 0xf40f9225 } },
	{ "progs/bolt2.mdl", 11860, progs_bolt2_mdl_FMOD_DM_FMOD_TF },
	{ "progs/bolt3.mdl", 11860, (const int[5]) { 0x76647f02, 0x46e0498c, 0x5e5b867a, 0xddc9c08c, 0xb9650bb4 } },
	{ "progs/boss.mdl", 211836, (const int[5]) { 0xb1c69611, 0xfe19a631, 0x2eb0ec90, 0x732da767, 0x05d0acfe } },
	{ "progs/demon.mdl", 102120, (const int[5]) { 0x8b85f247, 0x0586d7dc, 0x9ad3e2b4, 0xe8756c98, 0xa54e7b16 } },
	{ "progs/dog.mdl", 146056, (const int[5]) { 0x9e9c247c, 0x2ab40f23, 0x51370cf4, 0x6d097429, 0x5a392abf } },
	{ "progs/end1.mdl", 20820, progs_end1_mdl_FMOD_DM_FMOD_TF },
	{ "progs/end2.mdl", 40980, progs_end2_mdl_FMOD_DM_FMOD_TF },
	{ "progs/end3.mdl", 19924, progs_end3_mdl_FMOD_DM_FMOD_TF },
	{ "progs/end4.mdl", 26932, progs_end4_mdl_FMOD_DM_FMOD_TF },
	{ "progs/enforcer.mdl", 160688, (const int[5]) { 0x63f429b8, 0x342fcaa1, 0x59e20cc7, 0xc16a13fe, 0xfea2381e } },
	{ "progs/eyes.mdl", 4372, progs_eyes_mdl_FMOD_DM_FMOD_TF },
	{ "progs/fish.mdl", 81900, (const int[5]) { 0xac234d02, 0xec2e8714, 0xbe3e7e5e, 0x2d1a5647, 0x0af86287 } },
	{ "progs/flame.mdl", 46364, (const int[5]) { 0x8134e7aa, 0x3aea5245, 0xe131095f, 0x9612688b, 0x7c8b623e } },
	{ "progs/flame2.mdl", 64572, (const int[5]) { 0x5803084a, 0x593ea2ae, 0xb3f4ab4c, 0x6ff6dcf5, 0x974b5a5f } },
	{ "progs/g_light.mdl", 50276, progs_g_light_mdl_FMOD_DM_FMOD_TF },
	{ "progs/g_nail.mdl", 34700, progs_g_nail_mdl_FMOD_DM_FMOD_TF },
	{ "progs/g_nail2.mdl", 30720, progs_g_nail2_mdl_FMOD_DM_FMOD_TF },
	{ "progs/g_rock.mdl", 48244, progs_g_rock_mdl_FMOD_DM_FMOD_TF },
	{ "progs/g_rock2.mdl", 40756, progs_g_rock2_mdl_FMOD_DM_FMOD_TF },
	{ "progs/g_shot.mdl", 32916, progs_g_shot_mdl_FMOD_DM_FMOD_TF },
	{ "progs/gib1.mdl", 5716, progs_gib1_mdl_FMOD_DM_FMOD_TF },
	{ "progs/gib2.mdl", 16228, progs_gib2_mdl_FMOD_DM_FMOD_TF },
	{ "progs/gib3.mdl", 22228, progs_gib3_mdl_FMOD_DM_FMOD_TF },
	{ "progs/grenade.mdl", 2244, progs_grenade_mdl_FMOD_DM_FMOD_TF },
	{ "progs/h_demon.mdl", 34884, (const int[5]) { 0x52dcaf5e, 0xfcdc9ebf, 0x96141869, 0xbb3db63f, 0xc602ff33 } },
	{ "progs/h_dog.mdl", 24436, (const int[5]) { 0xc8084159, 0x8a0b04d4, 0x9165f2bb, 0xa57ecbe0, 0xda6d7aa0 } },
	{ "progs/h_guard.mdl", 5428, (const int[5]) { 0xd07ce054, 0x99626f32, 0x3792287e, 0xb3ec1b22, 0x8d0f6f8c } },
	{ "progs/h_hellkn.mdl", 16628, (const int[5]) { 0x158b26b8, 0x29804e7c, 0x17cd68fa, 0x1684296b, 0x836d76bd } },
	{ "progs/h_knight.mdl", 7156, (const int[5]) { 0x46dce822, 0x23bf260b, 0xe805bf8a, 0x330a9505, 0xcb1c0659 } },
	{ "progs/h_mega.mdl", 11828, (const int[5]) { 0x10cc61fd, 0x155dfb5a, 0xdd353102, 0x72050c8c, 0x7821564f } },
	{ "progs/h_ogre.mdl", 14900, (const int[5]) { 0x15cf3dfd, 0x7c46f1cb, 0xcb5b0091, 0x30f29c86, 0xebbed41c } },
	{ "progs/h_player.mdl", 14708, (const int[5]) { 0x992275d9, 0x5b753ff6, 0xefdafb55, 0x5b689f64, 0x6dc5210f } },
	{ "progs/h_shal.mdl", 28036, (const int[5]) { 0xbc862fc3, 0x3d31fb37, 0x4cbcd4ba, 0x51205597, 0xb68a26c4 } },
	{ "progs/h_shams.mdl", 37060, (const int[5]) { 0x89d653ee, 0x6cee1aeb, 0x8f6b48d1, 0x88d591aa, 0x179ab2a2 } },
	{ "progs/h_wizard.mdl", 14804, (const int[5]) { 0x461d30c6, 0x534f24d1, 0xfd5869f5, 0x87dfdd94, 0x9d8033a0 } },
	{ "progs/h_zombie.mdl", 4484, (const int[5]) { 0xd1c37b2a, 0x9edbaf80, 0xa86403ee, 0xdcc4e55f, 0x5a860589 } },
	{ "progs/hknight.mdl", 228400, (const int[5]) { 0x8b2c8665, 0x499a89e0, 0x693b5173, 0x57ca59a2, 0x933c2645 } },
	{ "progs/invisibl.mdl", 7092, progs_invisibl_mdl_FMOD_DM_FMOD_TF },
	{ "progs/invulner.mdl", 23920, progs_invulner_mdl_FMOD_DM_FMOD_TF },
	{ "progs/k_spike.mdl", 16756, (const int[5]) { 0xd7c16b1b, 0x03701bda, 0x2b6d682f, 0xfb804009, 0x0c13ba87 } },
	{ "progs/knight.mdl", 101404, (const int[5]) { 0xfc370abb, 0x906ab094, 0xe95d2564, 0xc045dd4a, 0x5f339962 } },
	{ "progs/laser.mdl", 11348, (const int[5]) { 0x175f498a, 0xdc1355a5, 0x39d429fb, 0xe0efdcaa, 0x861b5c7b } },
	{ "progs/lavaball.mdl", 8788, (const int[5]) { 0xd18f328a, 0x7b4e0699, 0x78fd7fee, 0x910a64ba, 0x9615cdeb } },
	{ "progs/m_g_key.mdl", 12820, (const int[5]) { 0xb2d6888b, 0x2c56ab4b, 0xff81ca0d, 0x598e504d, 0x5d97b781 } },
	{ "progs/m_s_key.mdl", 12820, (const int[5]) { 0xca8ae557, 0xaf9a8191, 0x0152d3aa, 0x187014b7, 0x5bc12560 } },
	{ "progs/missile.mdl", 57796, progs_missile_mdl_FMOD_DM_FMOD_TF },
	{ "progs/ogre.mdl", 162036, (const int[5]) { 0xd6e0cb4b, 0xfa60573c, 0xbc3494fe, 0x5d47e4e9, 0x1bb24543 } },
	{ "progs/oldone.mdl", 103208, (const int[5]) { 0x919c9ea0, 0x9a5042bf, 0x4239ca11, 0xa7f697bf, 0x8f6bcf87 } },
	{ "progs/player.mdl", 191852, progs_player_mdl_FMOD_DM },
	{ "progs/quaddama.mdl", 39992, progs_quaddama_mdl_FMOD_DM_FMOD_TF },
	{ "progs/s_bubble.spr", 588, progs_s_bubble_spr_FMOD_DM_FMOD_TF },
	{ "progs/s_explod.spr", 18972, progs_s_explod_spr_FMOD_DM_FMOD_TF },
	{ "progs/s_light.mdl", 27596, (const int[5]) { 0x438eba37, 0x9a3271b9, 0x45357399, 0xe933701f, 0x7c3ee77d } },
	{ "progs/s_light.spr", 1080, (const int[5]) { 0x98ae97ab, 0x0e8b8123, 0xc2efb3cc, 0x29a6b0d3, 0x1ed492a6 } },
	{ "progs/s_spike.mdl", 1684, progs_s_spike_mdl_FMOD_DM_FMOD_TF },
	{ "progs/shalrath.mdl", 80648, (const int[5]) { 0x03235cdc, 0xffa714bd, 0x021c0450, 0x4536409f, 0xc6e06333 } },
	{ "progs/shambler.mdl", 98556, (const int[5]) { 0x690f52f1, 0xf63f13d0, 0x318a808d, 0xb8984eaa, 0xf40cda9b } },
	{ "progs/soldier.mdl", 146288, (const int[5]) { 0xf0170d2b, 0xf0fb9148, 0xa8d23513, 0xc0ea5bfb, 0x34ebb1ec } },
	{ "progs/spike.mdl", 1684, progs_spike_mdl_FMOD_DM_FMOD_TF },
	{ "progs/suit.mdl", 51236, progs_suit_mdl_FMOD_DM_FMOD_TF },
	{ "progs/tarbaby.mdl", 98148, (const int[5]) { 0x88f3d186, 0xff334217, 0x03969caa, 0x9a0eb3e5, 0xbe6430bd } },
	{ "progs/teleport.mdl", 13684, (const int[5]) { 0x527fd5c7, 0x4c785709, 0x81f4eba1, 0xba36bf31, 0x88b6790c } },
	{ "progs/v_axe.mdl", 57908, (const int[5]) { 0xa323e475, 0x38a32d94, 0xe43acd5a, 0x5f7531b6, 0x4e5d7694 } },
	{ "progs/v_light.mdl", 56204, (const int[5]) { 0xc17c3bcf, 0xb0edc498, 0x07fd16df, 0x6898e03e, 0xafee9ae7 } },
	{ "progs/v_nail.mdl", 54472, (const int[5]) { 0xc2bddcff, 0x020ef773, 0x8b1d28e8, 0xa86c6c4b, 0x93926aeb } },
	{ "progs/v_nail2.mdl", 68732, (const int[5]) { 0x0bc73de3, 0xd8e7b882, 0x2a93dfa2, 0x74827994, 0x05db350b } },
	{ "progs/v_rock.mdl", 58548, (const int[5]) { 0x4519ccef, 0x61d16094, 0x3dcc62c2, 0x02336314, 0xaa816f30 } },
	{ "progs/v_rock2.mdl", 58188, (const int[5]) { 0x3379f5e7, 0xe2de79cc, 0xeba49529, 0xdc777319, 0xac810c11 } },
	{ "progs/v_shot.mdl", 43852, (const int[5]) { 0xf2763de7, 0x3c9a989b, 0x75ba1d32, 0x6890f2f7, 0x0ef29568 } },
	{ "progs/v_shot2.mdl", 50816, (const int[5]) { 0x5c9d13ff, 0xa465796c, 0x245c7a9d, 0x411a9a89, 0xa2b06388 } },
	{ "progs/v_spike.mdl", 13684, (const int[5]) { 0x7e072669, 0x664b9271, 0x741d5518, 0xd5171da2, 0xec0013f2 } },
	{ "progs/w_g_key.mdl", 7252, (const int[5]) { 0xecd13535, 0x0df67f2d, 0x3e82d10c, 0xfcaab64e, 0xe1db4446 } },
	{ "progs/w_s_key.mdl", 7252, (const int[5]) { 0x785993fe, 0x0453dcfa, 0x7dce1224, 0x8adb4ec7, 0xd767c2ab } },
	{ "progs/w_spike.mdl", 14336, (const int[5]) { 0x3f609a01, 0x726daa2b, 0x1baefdb4, 0xbfad4873, 0x52cadb06 } },
	{ "progs/wizard.mdl", 64472, (const int[5]) { 0xac1c5eae, 0x3e8fd2ae, 0x938b59ef, 0xb0c90c60, 0xd3b82126 } },
	{ "progs/zom_gib.mdl", 10196, (const int[5]) { 0x6b57c215, 0x39895eca, 0x4730f83d, 0x224a73e5, 0x95a08aaf } },
	{ "progs/zombie.mdl", 186084, (const int[5]) { 0xb38cdd22, 0x887aacb4, 0xe7016210, 0x06f13671, 0xc0f3bd90 } },
	{ "sound/ambience/buzz1.wav", 36308, (const int[5]) { 0x5317887b, 0xd934a3d1, 0xca86cd21, 0xf65143f4, 0xe10bac5c } },
	{ "sound/ambience/comp1.wav", 62734, (const int[5]) { 0x620573ef, 0xf9c6296e, 0x4a38af19, 0x7b44cbbf, 0x4c2f20c2 } },
	{ "sound/ambience/drip1.wav", 137736, (const int[5]) { 0x43f86755, 0x4dd6a5b7, 0x764d6230, 0x202a5c67, 0xfd5e8815 } },
	{ "sound/ambience/drone6.wav", 18522, (const int[5]) { 0x82cf9985, 0x944b5bea, 0xca98010d, 0x175fc18a, 0x8799fd02 } },
	{ "sound/ambience/fire1.wav", 24064, (const int[5]) { 0xefec0e1a, 0x14102f0e, 0x9a196a04, 0xc4337ce3, 0x24787471 } },
	{ "sound/ambience/fl_hum1.wav", 50154, (const int[5]) { 0x7eee4780, 0x05cb8f69, 0x12d7d25f, 0x5dce8aaa, 0xb8cfd117 } },
	{ "sound/ambience/hum1.wav", 40166, (const int[5]) { 0xf2cc86e2, 0x4becb968, 0x723ee828, 0xf90ec088, 0x3831e400 } },
	{ "sound/ambience/suck1.wav", 110392, (const int[5]) { 0x01900649, 0x1be23ad9, 0x20222ed3, 0x3971cec4, 0x6687ede4 } },
	{ "sound/ambience/swamp1.wav", 68524, (const int[5]) { 0x0d64c92b, 0xbcfeabc1, 0x0273745f, 0x00ed2528, 0x5679f79b } },
	{ "sound/ambience/swamp2.wav", 68526, (const int[5]) { 0x57995684, 0x35913066, 0xd6194eee, 0xfbd51549, 0x13fe06f8 } },
	{ "sound/ambience/thunder1.wav", 41492, (const int[5]) { 0x790ff396, 0x42e0bf4e, 0x8f407d29, 0xce74ef7a, 0xe8c4e5e6 } },
	{ "sound/ambience/water1.wav", 55784, (const int[5]) { 0x9384a0b4, 0x9f2a1fe0, 0xae183fdd, 0xc6b72151, 0x7b83279f } },
	{ "sound/ambience/wind2.wav", 28610, (const int[5]) { 0xb84b93c3, 0x0a131645, 0x246d3691, 0x4d11d872, 0x78fe02eb } },
	{ "sound/ambience/windfly.wav", 22140, (const int[5]) { 0x298d06e3, 0x62599621, 0xa4c75e75, 0x543c8666, 0x41804f48 } },
	{ "sound/blob/death1.wav", 16368, (const int[5]) { 0x2aa10436, 0x294c9b49, 0xd080c2c7, 0xbcda2fea, 0x1c68a88c } },
	{ "sound/blob/hit1.wav", 10026, (const int[5]) { 0x31bb0671, 0x0e772dcd, 0x73e4eb46, 0xef896f03, 0x62be322b } },
	{ "sound/blob/land1.wav", 9232, (const int[5]) { 0x95469901, 0xb2eef86c, 0x993a1228, 0x502378a9, 0xe3d325bf } },
	{ "sound/blob/sight1.wav", 7182, (const int[5]) { 0xb902e0ad, 0x026aee16, 0x5c3f432a, 0x7f0e821a, 0xda2100fd } },
	{ "sound/boss1/death.wav", 27600, (const int[5]) { 0xda434064, 0x86d8aea8, 0x0cec8ba4, 0x178f2e66, 0xc91c4b86 } },
	{ "sound/boss1/out1.wav", 50344, (const int[5]) { 0xbafb9e09, 0x8ee899c5, 0xc4aa4047, 0x1c0e65c0, 0x59636f69 } },
	{ "sound/boss1/pain.wav", 17700, (const int[5]) { 0x8744353c, 0x3cf938ad, 0xb6c772e1, 0x8c143aae, 0xb12fa1a8 } },
	{ "sound/boss1/sight1.wav", 24768, (const int[5]) { 0xd4b596fc, 0x374e2538, 0xe3e009f9, 0xd60ac8f1, 0x411b127c } },
	{ "sound/boss1/throw.wav", 11526, (const int[5]) { 0xb1db2a93, 0x7313c18c, 0xa2563e49, 0xf679e1df, 0xdced7efb } },
	{ "sound/boss2/death.wav", 253690, (const int[5]) { 0x9be195dc, 0xbee641be, 0x09ea8907, 0xc78c2488, 0x04c39fd3 } },
	{ "sound/boss2/idle.wav", 33306, (const int[5]) { 0x1629a8e0, 0x01b37ca5, 0x3db31112, 0x717abea5, 0xadb247be } },
	{ "sound/boss2/pop2.wav", 53760, (const int[5]) { 0xfcff4f56, 0x1b61fdcc, 0x843d2134, 0xfe6f07ad, 0xe4155ea3 } },
	{ "sound/boss2/sight.wav", 225484, (const int[5]) { 0x4cab8651, 0x8fc79c4d, 0x50969498, 0x93c2db48, 0x5a7e4da9 } },
	{ "sound/buttons/airbut1.wav", 10672, sound_buttons_airbut1_wav_FMOD_DM_FMOD_TF },
	{ "sound/buttons/switch02.wav", 3746, (const int[5]) { 0x3b935fdb, 0x2c8f5e91, 0xc9f3c29c, 0x347e9968, 0xdd70c626 } },
	{ "sound/buttons/switch04.wav", 3666, (const int[5]) { 0x502bd91f, 0x1a280c42, 0x68e143db, 0xc7a9ffc7, 0xfe06e24e } },
	{ "sound/buttons/switch21.wav", 6318, (const int[5]) { 0x2df31411, 0x53cac288, 0xddfaa9ee, 0x2c06c7ea, 0x2955f92d } },
	{ "sound/demon/ddeath.wav", 9140, (const int[5]) { 0x6dfc4c29, 0xdc21d3b6, 0xb9b94a30, 0x19b476e6, 0x0d1f15f8 } },
	{ "sound/demon/dhit2.wav", 7142, (const int[5]) { 0x8d4a23cd, 0x3be84053, 0x567f39f0, 0x2ce4500f, 0x7f2413c1 } },
	{ "sound/demon/djump.wav", 8494, (const int[5]) { 0x813373b7, 0x29ac97fc, 0x70462319, 0x2a1599c4, 0xe3dd7f80 } },
	{ "sound/demon/dland2.wav", 4400, (const int[5]) { 0x988e3a97, 0x82a81515, 0x19a6f04f, 0x0ca8e073, 0x583e9b62 } },
	{ "sound/demon/dpain1.wav", 6282, (const int[5]) { 0x37c9cea8, 0xb36a6a53, 0x2151de89, 0x4ea600e5, 0x29d19b35 } },
	{ "sound/demon/idle1.wav", 9098, (const int[5]) { 0x9260bdc7, 0x5f920746, 0x3886f6be, 0x31605854, 0x485ee254 } },
	{ "sound/demon/sight2.wav", 8804, (const int[5]) { 0x3ba6583b, 0xf57c7fbd, 0xb36d6cb1, 0xad13ef37, 0xc7ec8d94 } },
	{ "sound/dog/dattack1.wav", 8154, (const int[5]) { 0x29971824, 0x997bc48c, 0xde5ed11a, 0x11842dc3, 0x939394a5 } },
	{ "sound/dog/ddeath.wav", 14912, (const int[5]) { 0xf91018c0, 0x84047681, 0x1ff3b205, 0x2b2c2988, 0x5d1f09d0 } },
	{ "sound/dog/dpain1.wav", 7240, (const int[5]) { 0x0d762319, 0xecb0a548, 0x57bffeba, 0x2e63546b, 0x740b9378 } },
	{ "sound/dog/dsight.wav", 6722, (const int[5]) { 0x30dfcfa1, 0x7ed82233, 0x6951b9e0, 0x1428dd97, 0xfc576f0b } },
	{ "sound/dog/idle.wav", 6870, (const int[5]) { 0x1c7a8ee1, 0x8823efc9, 0x20632903, 0x29679017, 0x8ebab986 } },
	{ "sound/doors/airdoor1.wav", 13654, (const int[5]) { 0xe66ffff2, 0x49be1b27, 0x4d2c3d61, 0x0628a919, 0xda72894f } },
	{ "sound/doors/airdoor2.wav", 8594, (const int[5]) { 0x619e3149, 0x09540fae, 0x8a9d938c, 0x00e059f8, 0xee7e556e } },
	{ "sound/doors/basesec1.wav", 13930, (const int[5]) { 0xc3e148b2, 0x71c4eee3, 0xd58d81fd, 0x1dac4504, 0x663caed7 } },
	{ "sound/doors/basesec2.wav", 10238, (const int[5]) { 0x89bc591d, 0xf47b6689, 0x1738fe37, 0x3fa3eece, 0xcc449c06 } },
	{ "sound/doors/basetry.wav", 10518, (const int[5]) { 0x136818f9, 0xb075a764, 0x77600c84, 0x9e072ba7, 0x18b217d9 } },
	{ "sound/doors/baseuse.wav", 16486, (const int[5]) { 0x8c655870, 0x9e0f2aa4, 0x1fec0448, 0xc3751772, 0xd6e8482e } },
	{ "sound/doors/ddoor1.wav", 7738, (const int[5]) { 0x1139fbe2, 0xb91dec1e, 0x391640ca, 0x27bfcb4c, 0xc633b710 } },
	{ "sound/doors/ddoor2.wav", 5904, (const int[5]) { 0x66ec11f8, 0x623fdbec, 0x91308569, 0x3894e0e4, 0x8a5a5667 } },
	{ "sound/doors/doormv1.wav", 14036, (const int[5]) { 0x729e9f08, 0xb2da30a9, 0xb536f5d1, 0xf397a279, 0x3e4f2c5b } },
	{ "sound/doors/drclos4.wav", 12814, (const int[5]) { 0xbc409cce, 0x3d66a972, 0x0828e4e6, 0xc2200ff7, 0xe7dcb16e } },
	{ "sound/doors/hydro1.wav", 11094, (const int[5]) { 0xbf8b713a, 0xaad4b2a8, 0xea83c916, 0x982b4c33, 0x0f4ec175 } },
	{ "sound/doors/hydro2.wav", 10700, (const int[5]) { 0x6b3ab37d, 0x32ac5faf, 0x88d02d79, 0xfc31a7ee, 0x678fce56 } },
	{ "sound/doors/latch2.wav", 7338, (const int[5]) { 0x99714147, 0x98204cb8, 0xbeedd71f, 0x16fa2d9d, 0x11c1803a } },
	{ "sound/doors/medtry.wav", 7828, (const int[5]) { 0xfbc9950e, 0xdfd66741, 0xa7359ee3, 0x7b713a1b, 0x2abdb72f } },
	{ "sound/doors/meduse.wav", 10718, (const int[5]) { 0x3a74c7d0, 0xc52b5e7b, 0xe61580e1, 0x0f5f90b6, 0x9f9299a8 } },
	{ "sound/doors/runetry.wav", 13524, (const int[5]) { 0x87212249, 0x2999ba47, 0x9c33b98f, 0xa6ac896c, 0x829e9378 } },
	{ "sound/doors/runeuse.wav", 17364, sound_doors_runeuse_wav_FMOD_DM_FMOD_TF },
	{ "sound/doors/stndr1.wav", 12620, (const int[5]) { 0x95225ca3, 0xa934f5f3, 0x73a07805, 0xa78ace32, 0x8525af68 } },
	{ "sound/doors/stndr2.wav", 11470, (const int[5]) { 0x1589c8de, 0x86fafc06, 0x41315216, 0x24218cd2, 0x11f6cd35 } },
	{ "sound/doors/winch2.wav", 14872, (const int[5]) { 0xa115f2ea, 0x4e44ac22, 0x5987abb2, 0x3db92544, 0x74668e2f } },
	{ "sound/enforcer/death1.wav", 9290, (const int[5]) { 0xb447b7c4, 0x979b76ea, 0x45909234, 0x4c2e547b, 0xb7c40682 } },
	{ "sound/enforcer/enfire.wav", 7430, (const int[5]) { 0x132a1ed0, 0xb2e9f67d, 0x521c4543, 0x6823dba0, 0xf36c4bf3 } },
	{ "sound/enforcer/enfstop.wav", 4360, (const int[5]) { 0x67edb053, 0xee490e37, 0x26470822, 0xc6e944e4, 0x71ceb8ca } },
	{ "sound/enforcer/idle1.wav", 15810, (const int[5]) { 0xbb65d968, 0x6fbaa9c8, 0x9e73f444, 0x5f2e5d87, 0x112aa700 } },
	{ "sound/enforcer/pain1.wav", 5478, (const int[5]) { 0x969535e8, 0x7ce61062, 0xe48e5d6a, 0x017db972, 0x8397cbdc } },
	{ "sound/enforcer/pain2.wav", 4580, (const int[5]) { 0x5ff6d8b9, 0x506beaf7, 0x4cb88645, 0x96977459, 0x74d7e377 } },
	{ "sound/enforcer/sight1.wav", 5870, (const int[5]) { 0x9130b214, 0x169fac71, 0x2da54bd7, 0x2c9ae319, 0xdad12acb } },
	{ "sound/enforcer/sight2.wav", 6574, (const int[5]) { 0x03fec6f2, 0xf73417e3, 0x05780f63, 0x49a57f85, 0xa492b35c } },
	{ "sound/enforcer/sight3.wav", 6158, (const int[5]) { 0x2722fe5f, 0x2eee35d5, 0x87697a7f, 0x4a36d46e, 0x21e6e605 } },
	{ "sound/enforcer/sight4.wav", 5166, (const int[5]) { 0xb6fcb3a5, 0x81a6df06, 0x60679d94, 0xf3ee0722, 0xab98ee30 } },
	{ "sound/fish/bite.wav", 6416, (const int[5]) { 0x0dfc837f, 0x18a9dc8c, 0x7ea6f0bd, 0x505aabf5, 0x5c4ce9cd } },
	{ "sound/fish/death.wav", 40708, (const int[5]) { 0xf1427991, 0xa2623708, 0x3df2e45a, 0xc3470c29, 0xe1b91021 } },
	{ "sound/fish/idle.wav", 51264, (const int[5]) { 0x8bc3d7b2, 0x05f82783, 0x35cacfe6, 0x0823cffb, 0x8687d322 } },
	{ "sound/hknight/attack1.wav", 9808, (const int[5]) { 0x7ab8dd14, 0xa37a9079, 0x80adaaf0, 0x2efe956d, 0x543dfb35 } },
	{ "sound/hknight/death1.wav", 8302, (const int[5]) { 0xf8e5382c, 0x9b6e47f8, 0xbf2fa136, 0x1732ad47, 0x71a90305 } },
	{ "sound/hknight/grunt.wav", 4876, (const int[5]) { 0xed0009ea, 0xa709c7d4, 0xb92184e9, 0xe6815f3e, 0x04e8f533 } },
	{ "sound/hknight/hit.wav", 6260, (const int[5]) { 0x3ad36255, 0x2877ebea, 0x26a8c811, 0xfe85d599, 0x549bbdf5 } },
	{ "sound/hknight/idle.wav", 5056, (const int[5]) { 0xcdfdb838, 0x0868905b, 0xb26e6e59, 0x24b20a90, 0x8416a656 } },
	{ "sound/hknight/pain1.wav", 7434, (const int[5]) { 0x98439f40, 0x928693a7, 0x8510a767, 0x2afe7bbc, 0x42fb8296 } },
	{ "sound/hknight/sight1.wav", 12714, (const int[5]) { 0x37c07723, 0xa8224bc5, 0xd500f76d, 0x19f6aec9, 0x7a1f265e } },
	{ "sound/hknight/slash1.wav", 2342, (const int[5]) { 0xf8840ad9, 0x5f0e323b, 0xf5f29d8c, 0x3e060665, 0x8f2ea281 } },
	{ "sound/items/armor1.wav", 7714, sound_items_armor1_wav_FMOD_DM_FMOD_TF },
	{ "sound/items/damage.wav", 23374, sound_items_damage_wav_FMOD_DM_FMOD_TF },
	{ "sound/items/damage2.wav", 33012, sound_items_damage2_wav_FMOD_DM_FMOD_TF },
	{ "sound/items/damage3.wav", 12894, sound_items_damage3_wav_FMOD_DM_FMOD_TF },
	{ "sound/items/health1.wav", 7958, sound_items_health1_wav_FMOD_DM_FMOD_TF },
	{ "sound/items/inv1.wav", 13728, sound_items_inv1_wav_FMOD_DM_FMOD_TF },
	{ "sound/items/inv2.wav", 33216, sound_items_inv2_wav_FMOD_DM_FMOD_TF },
	{ "sound/items/inv3.wav", 33320, sound_items_inv3_wav_FMOD_DM_FMOD_TF },
	{ "sound/items/itembk2.wav", 9910, sound_items_itembk2_wav_FMOD_DM_FMOD_TF },
	{ "sound/items/protect.wav", 22536, sound_items_protect_wav_FMOD_DM_FMOD_TF },
	{ "sound/items/protect2.wav", 34012, sound_items_protect2_wav_FMOD_DM_FMOD_TF },
	{ "sound/items/protect3.wav", 23364, sound_items_protect3_wav_FMOD_DM_FMOD_TF },
	{ "sound/items/r_item1.wav", 6822, sound_items_r_item1_wav_FMOD_DM_FMOD_TF },
	{ "sound/items/r_item2.wav", 7448, sound_items_r_item2_wav_FMOD_DM_FMOD_TF },
	{ "sound/items/suit.wav", 15854, (const int[5]) { 0x01c2f74c, 0x6fb29beb, 0xd4cd9ac5, 0xac0df59a, 0x1b86b9f4 } },
	{ "sound/items/suit2.wav", 33254, (const int[5]) { 0x74d80075, 0xda90cdad, 0x89c0f598, 0xff8f4f05, 0x16a430f4 } },
	{ "sound/knight/idle.wav", 11064, (const int[5]) { 0x8a86c1ee, 0x2ded2385, 0x7df93135, 0x2207dfb8, 0x6aa8d14e } },
	{ "sound/knight/kdeath.wav", 10688, (const int[5]) { 0x91509546, 0x848125e6, 0x0d98ac15, 0x80ff9e33, 0x8e4ef432 } },
	{ "sound/knight/khurt.wav", 5586, (const int[5]) { 0xaa7a29df, 0xa0a2280b, 0x438c7180, 0xe1e8108d, 0x370e680c } },
	{ "sound/knight/ksight.wav", 13514, (const int[5]) { 0xbc93d940, 0x31cc9866, 0xbbc6be99, 0xcff41421, 0x4fdf9ece } },
	{ "sound/knight/sword1.wav", 2306, (const int[5]) { 0xf1aac764, 0x77e5dcec, 0xd50b261e, 0x047795cf, 0x3855174a } },
	{ "sound/knight/sword2.wav", 2784, (const int[5]) { 0x8a250aa0, 0x7e245f30, 0x24b44706, 0x8306cf0a, 0x8430d35d } },
	{ "sound/misc/basekey.wav", 5980, sound_misc_basekey_wav_FMOD_DM_FMOD_TF },
	{ "sound/misc/h2ohit1.wav", 12972, (const int[5]) { 0xbfd5e2f6, 0x70d04115, 0x52a2f095, 0xacc6e817, 0xe91f51a9 } },
	{ "sound/misc/medkey.wav", 10020, (const int[5]) { 0x88f7727c, 0x060c1447, 0x6b3c0fe0, 0x805fe203, 0xf150ae81 } },
	{ "sound/misc/menu1.wav", 5738, sound_misc_menu1_wav_FMOD_DM_FMOD_TF },
	{ "sound/misc/menu2.wav", 10672, sound_misc_menu2_wav_FMOD_DM_FMOD_TF },
	{ "sound/misc/menu3.wav", 3010, sound_misc_menu3_wav_FMOD_DM_FMOD_TF },
	{ "sound/misc/null.wav", 1244, (const int[5]) { 0xc32fc290, 0x8e5848b2, 0xe659972d, 0x035339ef, 0x607b6ba8 } },
	{ "sound/misc/outwater.wav", 5018, sound_misc_outwater_wav_FMOD_DM_FMOD_TF },
	{ "sound/misc/power.wav", 19832, (const int[5]) { 0x52ec30e2, 0xac39261e, 0xf33d3605, 0xd2d1f366, 0xc96f6955 } },
	{ "sound/misc/r_tele1.wav", 8036, (const int[5]) { 0xa3cba863, 0x005446f2, 0xa0aa26f2, 0x1eea7190, 0x40152678 } },
	{ "sound/misc/r_tele2.wav", 17324, (const int[5]) { 0x338305c5, 0xacec0c79, 0x86de2f6f, 0x52490f8c, 0xd4c4fa8f } },
	{ "sound/misc/r_tele3.wav", 18016, (const int[5]) { 0x9c1774a6, 0x22b3b2d5, 0xe7d9d02f, 0x1734e4dd, 0x14c6f609 } },
	{ "sound/misc/r_tele4.wav", 9068, (const int[5]) { 0xde692b1a, 0xd0f28e56, 0x492d5f92, 0x2709dd40, 0x2f3f8a86 } },
	{ "sound/misc/r_tele5.wav", 22042, (const int[5]) { 0x16819e9d, 0x72be5f4f, 0xa690332b, 0x9e40b931, 0x3bd9033d } },
	{ "sound/misc/runekey.wav", 14578, (const int[5]) { 0xf4b227cc, 0xeb32f2ee, 0x9c3eb821, 0xec4c6a30, 0xa91ba5a7 } },
	{ "sound/misc/secret.wav", 6610, (const int[5]) { 0xb5dc3799, 0xeff777d6, 0x9d5e39d7, 0x65f2f677, 0xb63b5d58 } },
	{ "sound/misc/talk.wav", 1810, sound_misc_talk_wav_FMOD_DM_FMOD_TF },
	{ "sound/misc/trigger1.wav", 20230, (const int[5]) { 0x06721c6d, 0xeb2fe924, 0x432febf3, 0x8da62495, 0x92c882e2 } },
	{ "sound/misc/water1.wav", 3926, sound_misc_water1_wav_FMOD_DM_FMOD_TF },
	{ "sound/misc/water2.wav", 3340, sound_misc_water2_wav_FMOD_DM_FMOD_TF },
	{ "sound/ogre/ogdrag.wav", 12396, (const int[5]) { 0xbf1339d4, 0x5f1ba16b, 0x0de49d9f, 0x55c84d7f, 0xff6c993b } },
	{ "sound/ogre/ogdth.wav", 13892, (const int[5]) { 0x8fb63885, 0x406105f9, 0x853b7a58, 0xd264ac84, 0x2fb4bb00 } },
	{ "sound/ogre/ogidle.wav", 12894, (const int[5]) { 0x79f599d0, 0xe85f833f, 0x135e6afb, 0x88fa31c1, 0xe95e3f6b } },
	{ "sound/ogre/ogidle2.wav", 11254, (const int[5]) { 0xaf901fe5, 0xc6365324, 0xdecdbc94, 0x9df6e3a0, 0xfe9cf204 } },
	{ "sound/ogre/ogpain1.wav", 7898, (const int[5]) { 0x4c792b3d, 0x39f4ca85, 0xe94a2933, 0x98f3e068, 0x5fccccb8 } },
	{ "sound/ogre/ogsawatk.wav", 16154, (const int[5]) { 0xb023a3a6, 0x434850ff, 0x6c4f4af6, 0x6ceeed91, 0x03bf0834 } },
	{ "sound/ogre/ogwake.wav", 19356, (const int[5]) { 0x9085f589, 0x8d1128dd, 0x032626c4, 0xff78bcaa, 0x70e9bdfa } },
	{ "sound/plats/medplat1.wav", 16378, (const int[5]) { 0x1875d99c, 0x004579b1, 0x0ae55b6a, 0xd4585358, 0x30016941 } },
	{ "sound/plats/medplat2.wav", 7338, (const int[5]) { 0xeeda0c5a, 0x9c7e6725, 0xb630fdcb, 0xc7c29998, 0xea26fb31 } },
	{ "sound/plats/plat1.wav", 20248, (const int[5]) { 0xf1aa95de, 0x90a907c0, 0x6dc65376, 0xc768d17d, 0x718f2b42 } },
	{ "sound/plats/plat2.wav", 7338, (const int[5]) { 0x2ca9311c, 0x78df46be, 0xf6c0db79, 0xaee7a344, 0x97f0839f } },
	{ "sound/plats/train1.wav", 21430, (const int[5]) { 0xa6b50df3, 0x32464de2, 0x7f5ef67a, 0x45af9ce6, 0x3e5b90f0 } },
	{ "sound/plats/train2.wav", 5870, (const int[5]) { 0xff18a7bd, 0xaa9330cc, 0x7a257417, 0x965b5970, 0x12e72de6 } },
	{ "sound/player/axhit1.wav", 6906, (const int[5]) { 0xc611e2b5, 0x23a4dfdc, 0x43e2eaec, 0x47500d71, 0x1433be40 } },
	{ "sound/player/axhit2.wav", 2434, (const int[5]) { 0x65b633a2, 0x8ca7811d, 0x80a429d0, 0x1d860ee2, 0xde474a3e } },
	{ "sound/player/death1.wav", 10170, (const int[5]) { 0xefda5f43, 0x47ffe27d, 0xec13e455, 0x8ca091fb, 0x2ff159b0 } },
	{ "sound/player/death2.wav", 8026, (const int[5]) { 0x5efc8857, 0x727b31a2, 0xabb0b836, 0xe2e62365, 0x53a0245d } },
	{ "sound/player/death3.wav", 10918, (const int[5]) { 0x703d54ea, 0x3f4068fe, 0xbbdd9c5e, 0x7c7af05d, 0xab0f80c8 } },
	{ "sound/player/death4.wav", 14126, (const int[5]) { 0x56900996, 0x570d92a0, 0x61d865d5, 0x942ddf3c, 0x26386658 } },
	{ "sound/player/death5.wav", 14946, (const int[5]) { 0x56509056, 0xa6863df2, 0x5676d916, 0x2d4c007b, 0x23e912f5 } },
	{ "sound/player/drown1.wav", 8908, (const int[5]) { 0xde8753cc, 0x3a9e885f, 0x1b0dec08, 0xa76720f2, 0x07c1e9d2 } },
	{ "sound/player/drown2.wav", 3114, (const int[5]) { 0x13380c8a, 0xa240ea0d, 0xe93b5e72, 0xebde8241, 0xa5c5b907 } },
	{ "sound/player/gasp1.wav", 8702, (const int[5]) { 0x70696de7, 0x0677d3b8, 0x3c9b637b, 0x73055998, 0x5d0553cb } },
	{ "sound/player/gasp2.wav", 13134, (const int[5]) { 0x71e6bc4b, 0xcba87f32, 0xb5aa0ec1, 0xf1bb0351, 0xad12a4d2 } },
	{ "sound/player/gib.wav", 14424, (const int[5]) { 0x50fea74c, 0x3143e03c, 0xaa4ced3d, 0xfc624a5b, 0x70c4cc7a } },
	{ "sound/player/h2odeath.wav", 18104, (const int[5]) { 0x2da4eed1, 0x02acc613, 0x64867d9b, 0x42c97777, 0x0d1cf7bd } },
	{ "sound/player/h2ojump.wav", 11438, (const int[5]) { 0x7a624103, 0x17432a23, 0x29b78c71, 0x439c420d, 0x65540d79 } },
	{ "sound/player/inh2o.wav", 11340, (const int[5]) { 0x64ab57c0, 0xdb4fe8cf, 0x27a00d42, 0x23f91732, 0x828d0b8a } },
	{ "sound/player/inlava.wav", 10958, (const int[5]) { 0x5bd2b5f5, 0xf6c06156, 0x5e9c31bc, 0x629ba3bc, 0xad5fd3a6 } },
	{ "sound/player/land.wav", 2434, sound_player_land_wav_FMOD_DM_FMOD_TF },
	{ "sound/player/land2.wav", 6204, sound_player_land2_wav_FMOD_DM_FMOD_TF },
	{ "sound/player/lburn1.wav", 6682, (const int[5]) { 0x4ad51506, 0x9ae9d2ed, 0xaebcca12, 0xeadcdd88, 0x99a05346 } },
	{ "sound/player/lburn2.wav", 6076, (const int[5]) { 0x0d21aeca, 0x2d5aa081, 0x847515ef, 0xcd62f6d6, 0xd85bea38 } },
	{ "sound/player/pain1.wav", 3394, (const int[5]) { 0xeedc9de3, 0x16dd4ac4, 0x9fa63325, 0x6a6d558b, 0x84911153 } },
	{ "sound/player/pain2.wav", 2710, (const int[5]) { 0xd469d7c3, 0xad255a0e, 0xfe4c11ec, 0x7f17326c, 0x8d371a19 } },
	{ "sound/player/pain3.wav", 4854, (const int[5]) { 0x0c1c1611, 0x62752564, 0x1817f9e7, 0x64150fa8, 0xe5ddd8e1 } },
	{ "sound/player/pain4.wav", 4840, (const int[5]) { 0x1ece8780, 0x368c6033, 0xa8bf57bd, 0xf0ca719d, 0x63f94968 } },
	{ "sound/player/pain5.wav", 8020, (const int[5]) { 0x7fb57d76, 0x680f1911, 0x9bbbc0b3, 0x009271bb, 0xfb6663bd } },
	{ "sound/player/pain6.wav", 5462, (const int[5]) { 0x41b916c2, 0xa0499f11, 0x2ce08677, 0x4529096e, 0x244a6185 } },
	{ "sound/player/plyrjmp8.wav", 3888, sound_player_plyrjmp8_wav_FMOD_DM_FMOD_TF },
	{ "sound/player/slimbrn2.wav", 12468, (const int[5]) { 0x926be0c3, 0x25ada78d, 0x6a87f4c5, 0x717b8847, 0x8e4fef45 } },
	{ "sound/player/teledth1.wav", 14414, (const int[5]) { 0x1c1f1ddc, 0x854f738b, 0x404f82f8, 0xd91b8aec, 0x2066ea9a } },
	{ "sound/player/tornoff2.wav", 7726, (const int[5]) { 0x38817629, 0x24e8201c, 0xa93cbd1f, 0x96be0b21, 0x8b7734a8 } },
	{ "sound/player/udeath.wav", 16082, (const int[5]) { 0x8a9ec285, 0x54834ce2, 0x44dca3a3, 0xe835ec0c, 0x0e98b24c } },
	{ "sound/shalrath/attack.wav", 16674, (const int[5]) { 0x5d88b817, 0xbdf955af, 0xfcc38be3, 0x68a81e31, 0x3dc00260 } },
	{ "sound/shalrath/attack2.wav", 10908, (const int[5]) { 0xc858d789, 0xbfeb85f1, 0xa44a5ffa, 0x9cefab2d, 0x1192d507 } },
	{ "sound/shalrath/death.wav", 9436, (const int[5]) { 0x14011bdd, 0x3bae0818, 0xd03cd9ac, 0xc2118818, 0x7c411fad } },
	{ "sound/shalrath/idle.wav", 16302, (const int[5]) { 0x6207b897, 0x5f0c68bc, 0xef15afac, 0x1096d40d, 0xfec0799a } },
	{ "sound/shalrath/pain.wav", 9230, (const int[5]) { 0x8c318da0, 0xea86a6d4, 0xa95235f6, 0xd81ddb51, 0xd722b987 } },
	{ "sound/shalrath/sight.wav", 26510, (const int[5]) { 0xd1707522, 0x28397ba0, 0x2fa774e8, 0x13cddf61, 0x679b9a52 } },
	{ "sound/shambler/melee1.wav", 4718, (const int[5]) { 0x930dfbd3, 0x3f6f4af1, 0x39f5e68f, 0x6a320678, 0xd9299856 } },
	{ "sound/shambler/melee2.wav", 5966, (const int[5]) { 0xfd9efab7, 0xee0ecb52, 0x054f2746, 0x4e4aed8f, 0x4c6e157d } },
	{ "sound/shambler/sattck1.wav", 8036, (const int[5]) { 0x62d102e7, 0x00c65ea5, 0x83cd0b24, 0x0dcc13e3, 0x03fd3dc0 } },
	{ "sound/shambler/sboom.wav", 11672, (const int[5]) { 0x3e72c658, 0xb3b47e97, 0x14ca0612, 0xd1971a74, 0x891651ac } },
	{ "sound/shambler/sdeath.wav", 21106, (const int[5]) { 0x450359a4, 0x1d73eb0f, 0xa47bddfe, 0x0e122eec, 0x52f5e289 } },
	{ "sound/shambler/shurt2.wav", 4302, (const int[5]) { 0x125c217b, 0xfc7e8a26, 0x3486e0b3, 0x1fbd5ce9, 0xac9840c0 } },
	{ "sound/shambler/sidle.wav", 5646, (const int[5]) { 0x12ce8527, 0xbaecc906, 0xfbfc3090, 0x3049a616, 0x8b76ef3e } },
	{ "sound/shambler/smack.wav", 5300, (const int[5]) { 0x851a4c3f, 0xd03a8705, 0xd3b9d289, 0x2b222c3a, 0xdfcfa376 } },
	{ "sound/shambler/ssight.wav", 15420, (const int[5]) { 0xe4187296, 0xf6457c9c, 0xaed7c6a5, 0xc59b87c7, 0xd4707ee3 } },
	{ "sound/soldier/death1.wav", 8434, (const int[5]) { 0xea05c0b8, 0x451bde8b, 0xcf059dfd, 0x14230400, 0x1e60c879 } },
	{ "sound/soldier/idle.wav", 9802, (const int[5]) { 0xdbd63581, 0x7a02db2b, 0x25d62a82, 0x4657e041, 0x7693c8f6 } },
	{ "sound/soldier/pain1.wav", 5000, (const int[5]) { 0x8df35336, 0x6f5f1853, 0x59d4243b, 0xb8a82c64, 0xd8241a99 } },
	{ "sound/soldier/pain2.wav", 7838, (const int[5]) { 0xbf5ac36b, 0xfd05149e, 0xb04f8604, 0x5615a430, 0x45a25e66 } },
	{ "sound/soldier/sattck1.wav", 14302, (const int[5]) { 0xab011f44, 0x557bbeac, 0xcdfde37b, 0x156b389a, 0x2cb51430 } },
	{ "sound/soldier/sight1.wav", 12716, (const int[5]) { 0x41f7e73b, 0x2ed13558, 0xf70db040, 0xb4a89b4a, 0x2ecde735 } },
	{ "sound/weapons/ax1.wav", 3308, (const int[5]) { 0x5307d4db, 0xcf14a443, 0x97077f81, 0x95b83fd0, 0x88b14415 } },
	{ "sound/weapons/bounce.wav", 5864, (const int[5]) { 0x1a76c6e3, 0x1063cc5a, 0x025ad321, 0x1d2ce7ee, 0xe3d5941d } },
	{ "sound/weapons/grenade.wav", 8364, (const int[5]) { 0x97848027, 0xbf0b095c, 0x70125f34, 0x89e88f98, 0xe65f2201 } },
	{ "sound/weapons/guncock.wav", 14430, (const int[5]) { 0xcfb144ea, 0xfdd442c6, 0x2ee72f11, 0x82afdce2, 0xbc9d2caf } },
	{ "sound/weapons/lhit.wav", 26028, (const int[5]) { 0x790823fb, 0x31eec6a7, 0x72514938, 0xae436e4e, 0x3dd194d4 } },
	{ "sound/weapons/lock4.wav", 3876, (const int[5]) { 0xd9a0e261, 0x6b3c7f27, 0xc76bf500, 0xff6ebf7d, 0x09459614 } },
	{ "sound/weapons/lstart.wav", 56378, (const int[5]) { 0x44e1bb7e, 0x83bdcbcb, 0x1e649d8f, 0x8cb5d309, 0x72e56d51 } },
	{ "sound/weapons/pkup.wav", 5174, sound_weapons_pkup_wav_FMOD_DM_FMOD_TF },
	{ "sound/weapons/r_exp3.wav", 17478, (const int[5]) { 0x05c83381, 0xf0ead54b, 0x9ec4b620, 0x7d20f39e, 0x8919e2d6 } },
	{ "sound/weapons/ric1.wav", 4308, (const int[5]) { 0xa1e1b8b4, 0x6bf372ec, 0x0ad231ff, 0x3adfc93a, 0xcdca7b72 } },
	{ "sound/weapons/ric2.wav", 10838, (const int[5]) { 0xd240536a, 0x4adfa606, 0xb598c111, 0xfd0d44f7, 0x433c2205 } },
	{ "sound/weapons/ric3.wav", 12638, (const int[5]) { 0xd4b8fec3, 0x61d2489a, 0xbb07f1db, 0xb2222736, 0xa0390060 } },
	{ "sound/weapons/rocket1i.wav", 9660, (const int[5]) { 0x774e3751, 0x9b578455, 0x4563fb6d, 0x7ea2c5a5, 0x6eb56b96 } },
	{ "sound/weapons/sgun1.wav", 22992, (const int[5]) { 0x6d25da92, 0xe62d2315, 0x5e8fa089, 0x47a12df5, 0xcdf6de85 } },
	{ "sound/weapons/shotgn2.wav", 8694, (const int[5]) { 0xfd758c10, 0x8facd07a, 0xf589c09c, 0x953af52a, 0xe1bda77a } },
	{ "sound/weapons/spike2.wav", 12642, (const int[5]) { 0xcfc6c115, 0x29d785e8, 0xf8415043, 0x4b7390a6, 0x99cbb467 } },
	{ "sound/weapons/tink1.wav", 1252, (const int[5]) { 0x5632dcfd, 0xd95e956c, 0xdf1e4afb, 0xb2e68556, 0xc48255bf } },
	{ "sound/wizard/hit.wav", 7332, (const int[5]) { 0x6357340e, 0xf974f174, 0x75048584, 0x7be2c90a, 0xa60c2c7d } },
	{ "sound/wizard/wattack.wav", 25912, (const int[5]) { 0x9f1bbe91, 0x15838e0a, 0x48aee2c7, 0x20556ddb, 0xce8b4c14 } },
	{ "sound/wizard/wdeath.wav", 20684, (const int[5]) { 0x8b5fdc5c, 0x6433670a, 0x025aee0e, 0x6eb5fd7e, 0x34d579ce } },
	{ "sound/wizard/widle1.wav", 13464, (const int[5]) { 0x3a5805f0, 0xebdc58c7, 0xe039582b, 0x2ed3a5a1, 0x9dbd9184 } },
	{ "sound/wizard/widle2.wav", 23094, (const int[5]) { 0x88896421, 0x1c743893, 0x88fcae0d, 0xb5a64239, 0xd55671f4 } },
	{ "sound/wizard/wpain.wav", 8686, (const int[5]) { 0x5741fb6f, 0x5be3b8f3, 0x2ff0a3fa, 0x0e4e9008, 0x471cad63 } },
	{ "sound/wizard/wsight.wav", 13078, (const int[5]) { 0x5416700f, 0x33b1ae83, 0x3337dd42, 0xe5da9a89, 0x07f242c1 } },
	{ "sound/zombie/idle_w2.wav", 17192, (const int[5]) { 0x622810ce, 0xe332fe0c, 0x315337fc, 0xba8b0d79, 0x1ae40d2a } },
	{ "sound/zombie/z_fall.wav", 3062, (const int[5]) { 0x11756a15, 0xee23a754, 0x635a847b, 0xfdb3e47e, 0x4a019e03 } },
	{ "sound/zombie/z_gib.wav", 16226, (const int[5]) { 0x5b9aa190, 0x085c96fa, 0x6c1eb4c0, 0x5b1d5984, 0x972a21a4 } },
	{ "sound/zombie/z_hit.wav", 6166, (const int[5]) { 0x3bafec46, 0x209beb55, 0x06c7e97c, 0xd5b667e9, 0x288e3c12 } },
	{ "sound/zombie/z_idle.wav", 16734, (const int[5]) { 0x40d3a0a9, 0x89576efb, 0xc8a7bfc8, 0x3c09149e, 0x938545d9 } },
	{ "sound/zombie/z_idle1.wav", 13244, (const int[5]) { 0xb0a57fc1, 0x1d7dcb49, 0xf0ce17a4, 0xf57a16df, 0xfc2277bb } },
	{ "sound/zombie/z_miss.wav", 10734, (const int[5]) { 0xa3b3e285, 0xf47185a1, 0x5906fc34, 0xe182e570, 0x40d27074 } },
	{ "sound/zombie/z_pain.wav", 12218, (const int[5]) { 0x6a4f0f1c, 0x6c3e7a8f, 0x92d30747, 0x13d8b68e, 0x3dcadf8e } },
	{ "sound/zombie/z_pain1.wav", 15374, (const int[5]) { 0xcb789cb0, 0x31cf2a8a, 0xd67b5bfb, 0x61e8e7f0, 0xd0827690 } },
	{ "sound/zombie/z_shot1.wav", 3068, (const int[5]) { 0xc4adcca2, 0x43b4d490, 0x0ae745ba, 0xf77f89a3, 0xbad1451f } },
};


static int CompareDefaultAssetPath(const void *path, const void *entry)
{
	const default_asset_t *asset = entry;
	return strcasecmp(path, asset->path);
}

const default_asset_t *FMod_FindDefaultAsset(const char *path)
{
	char name[MAX_QPATH];
	size_t used = 0;

	// Match game paths with either slash, including redundant separators and "./".
	while (*path) {
		size_t length = strcspn(path, "/\\");

		if (length && !(length == 1 && *path == '.')) {
			if (used + length + (used != 0) >= sizeof(name)) {
				return NULL;
			}
			if (used) {
				name[used++] = '/';
			}
			memcpy(name + used, path, length);
			used += length;
		}
		path += length;
		if (*path) {
			++path;
		}
	}
	name[used] = '\0';

	return bsearch(name, default_assets, sizeof(default_assets) / sizeof(default_assets[0]),
		sizeof(default_assets[0]), CompareDefaultAssetPath);
}


// debug
static check_models_hashes_entry_t mdlhash_debug_armor = { {0x8d264ffc, 0xfabb1e7c, 0xc81128bc, 0x21633d32, 0xfa0b594f}, NULL };
static check_models_hashes_entry_t mdlhash_debug_backpack = { {0xe7c1f382, 0x0c3dc22e, 0xd31a04c0, 0x7251ed52, 0x45baf223}, NULL };
//static check_models_hashes_entry_t mdlhash_debug_flame = { {0xcfd8e629, 0x143a35a7, 0x4781ad82, 0x4254f247, 0xe07cd565}, NULL };
static check_models_hashes_entry_t mdlhash_debug_g_light = { {0x9d78b478, 0xfb44c849, 0xc56b6d9d, 0xab737839, 0x1fcfd848}, NULL };
static check_models_hashes_entry_t mdlhash_debug_g_nail = { {0xc6619f5d, 0x55511a85, 0x6de0cc63, 0xef61171a, 0x36b1b173}, NULL };
static check_models_hashes_entry_t mdlhash_debug_g_nail2 = { {0x9cd58369, 0xe54c8527, 0xcea234b4, 0x472bd93e, 0x7dfa8655}, NULL };
static check_models_hashes_entry_t mdlhash_debug_g_rock = { {0x334e9253, 0xa5a5a252, 0x68b9a856, 0x5e226647, 0xe4baeec7}, NULL };
static check_models_hashes_entry_t mdlhash_debug_g_rock2 = { {0xe24e10f9, 0x0f53bc41, 0x6043ee2b, 0x3d577eec, 0xbc75124c}, NULL };
static check_models_hashes_entry_t mdlhash_debug_g_shot = { {0x7bbba828, 0x99438f98, 0x975e3747, 0x6cbc8a2b, 0xd3a64db7}, NULL };
static check_models_hashes_entry_t mdlhash_debug_gib1 = { {0x69ee06fd, 0x8bac8483, 0xf9c5a43e, 0xd7513722, 0x55d5a4ff}, NULL };
static check_models_hashes_entry_t mdlhash_debug_gib2 = { {0x3251a1df, 0x50e68208, 0xeff0f797, 0x89894e71, 0x65505be3}, NULL };
static check_models_hashes_entry_t mdlhash_debug_gib3 = { {0x798f0b46, 0xe55c7250, 0x882ff3f5, 0x75495a80, 0x19a3ed99}, NULL };
static check_models_hashes_entry_t mdlhash_debug_grenade = { {0xdaf5db12, 0x41d4fc02, 0x764dd35a, 0xa4490888, 0xd5d26cea}, NULL };
//static check_models_hashes_entry_t mdlhash_debug_h_player = { {0x22ee657b, 0x31ac0cb9, 0x8ce678cc, 0xb174b570, 0x1a102fd9}, NULL };
static check_models_hashes_entry_t mdlhash_debug_invisibl = { {0xe5acae60, 0x8b2fe8fd, 0xb8ef8e78, 0x8d236ae4, 0xc3db0be3}, NULL };
static check_models_hashes_entry_t mdlhash_debug_invulner = { {0x57b00a3e, 0x009afa6d, 0xa4c2c8cb, 0xa7b0eccc, 0xa9e57049}, NULL };
static check_models_hashes_entry_t mdlhash_debug_missile = { {0x2ae7a078, 0xc39393d4, 0x73576788, 0x242699d2, 0x8f190bfd}, NULL };
static check_models_hashes_entry_t mdlhash_debug_quaddama = { {0x9010a156, 0x1b63addb, 0xbc9bd9e3, 0xff8d6e4e, 0xcecd1260}, NULL };
static check_models_hashes_entry_t mdlhash_debug_s_spike = { {0xb159e4cc, 0xbc5dccf0, 0x656e93ab, 0x3e72dd24, 0x10446fc6}, NULL };
static check_models_hashes_entry_t mdlhash_debug_spike = { {0xe78bb944, 0x92a753e4, 0x435c226b, 0x4021a65e, 0xef388c6b}, NULL };
/*
static check_models_hashes_entry_t mdlhash_debug_v_axe = { {0x77c9f8d4, 0x66d8b9e8, 0xaa75b3ce, 0xe6325d71, 0x70f57eea}, NULL };
static check_models_hashes_entry_t mdlhash_debug_v_light = { {0xf1ac7d77, 0x9ff2321d, 0x4ad3b6f0, 0x4372d11e, 0x46765fa7}, NULL };
static check_models_hashes_entry_t mdlhash_debug_v_nail = { {0x2322c673, 0xd5ec1e41, 0xe762d27e, 0x89c6ae72, 0x9006bd90}, NULL };
static check_models_hashes_entry_t mdlhash_debug_v_nail2 = { {0x636a9adb, 0xaeca483a, 0x284f0999, 0x3198b142, 0xd174e963}, NULL };
static check_models_hashes_entry_t mdlhash_debug_v_rock = { {0xf13c7070, 0xecc5c390, 0x22412e14, 0x51b13f01, 0x3c803dee}, NULL };
static check_models_hashes_entry_t mdlhash_debug_v_rock2 = { {0xda85f801, 0xa8bd2523, 0xa338f574, 0xa0466a00, 0xc5dc3964}, NULL };
static check_models_hashes_entry_t mdlhash_debug_v_shot = { {0x67e9aa5b, 0x294674a8, 0x553aea03, 0x13165b3c, 0x161e851e}, NULL };
static check_models_hashes_entry_t mdlhash_debug_v_shot2 = { {0x309594be, 0xe11e461a, 0x92cfcfdd, 0xe9b78788, 0x650daa89}, NULL };
*/

// Primevil deathmatch pack
static check_models_hashes_entry_t mdlhash_pdp_g_nail = { {0x86dd1964, 0xebe66f85, 0xf27e5b4c, 0x3230aeda, 0x10c13860}, NULL };
static check_models_hashes_entry_t mdlhash_pdp_g_rock = { {0x10e990fe, 0x3b401ed2, 0x9a9d71ad, 0x9085f059, 0x7710088f}, NULL };
static check_models_hashes_entry_t mdlhash_pdp_g_rock2 = { {0x3c4280d9, 0xd8a43a56, 0xeff931eb, 0xb76310af, 0xb28c39ad}, NULL };
static check_models_hashes_entry_t mdlhash_pdp_g_shot = { {0x3a9f015f, 0xd817a29e, 0xdc7a87fa, 0xc6e31628, 0xaa991119}, NULL };

// ruohis
static check_models_hashes_entry_t mdlhash_ruohis_armor = { {0x7772c52a, 0xdee37c13, 0xbbbc8523, 0x348525ba, 0x6e1bd649}, NULL };
//static check_models_hashes_entry_t mdlhash_ruohis_backpack = { {0x1a57bc37, 0xabe69424, 0xaa3b6b52, 0x64af310b, 0x177b9c20}, NULL };

static check_models_hashes_entry_t mdlhash_ruohis_g_light = { {0xfe2d50b8, 0x6ad56eb4, 0xe579fceb, 0x43e46f6d, 0x82f616da}, NULL };
static check_models_hashes_entry_t mdlhash_ruohis_g_nail = { {0xbe7da37e, 0xb531272b, 0x0c7de89a, 0x26f387bd, 0x20dc31ee}, NULL };
static check_models_hashes_entry_t mdlhash_ruohis_g_nail2 = { {0x38df15ca, 0xe2db4350, 0x5c065841, 0x67ec548c, 0x3db3f0b2}, NULL };
static check_models_hashes_entry_t mdlhash_ruohis_g_rock = { {0xd2e3e29a, 0x1e3a2acf, 0xa2f21d53, 0x60452add, 0xd8732afa}, NULL };
static check_models_hashes_entry_t mdlhash_ruohis_g_rock2 = { {0x54350c58, 0x6a09fd88, 0xae214b80, 0xc71d71de, 0x109d0fe6}, NULL };
static check_models_hashes_entry_t mdlhash_ruohis_g_shot = { {0xc74cafd8, 0xbc3af902, 0xbb52b588, 0x6f6fca30, 0x5b2ab554}, NULL };

static check_models_hashes_entry_t mdlhash_ruohis_gib1 = { {0x05ff57f8, 0x1073a096, 0xc7e5d055, 0x9c6c040b, 0x96d2eb8a}, NULL };
static check_models_hashes_entry_t mdlhash_ruohis_gib2 = { {0xdf23d687, 0x51ea9047, 0xbfdb3497, 0xed7b63db, 0x131a1bfb}, NULL };
static check_models_hashes_entry_t mdlhash_ruohis_gib3 = { {0xff5df01e, 0x7606952f, 0xdd36c784, 0xa0d72d33, 0x066afa33}, NULL };

static check_models_hashes_entry_t mdlhash_ruohis_invisibl = { {0xb7507e7e, 0x84dc7019, 0x8f5f1c39, 0xc0df2979, 0xe86b93dd}, NULL };
static check_models_hashes_entry_t mdlhash_ruohis_invulner = { {0xddcca118, 0x9e143d41, 0xa2a8dc57, 0x82744eb7, 0x09af301b}, NULL };
static check_models_hashes_entry_t mdlhash_ruohis_quaddama = { {0xdb93cf6c, 0x7006a0b8, 0x90b28c56, 0xf97afba7, 0x423699cb}, NULL };
static check_models_hashes_entry_t mdlhash_ruohis_suit = { {0xbf4de4f3, 0xe60927c1, 0xf4824f00, 0x21feef56, 0xac00a897}, NULL };

static check_models_hashes_entry_t mdlhash_ruohis_grenade = { {0xece5571e, 0xa35d61e8, 0xe2b6df49, 0xf35372d9, 0x7ac78910}, NULL };
static check_models_hashes_entry_t mdlhash_ruohis_missile = { {0x7e844aca, 0xb1b07ef9, 0x3d8994d8, 0xe6b4d14e, 0x56c49858}, NULL };
static check_models_hashes_entry_t mdlhash_ruohis_spike = { {0xd8225980, 0x0299e9f7, 0x6732fd66, 0x54555264, 0x67bda403}, NULL };
static check_models_hashes_entry_t mdlhash_ruohis_s_spike = { {0x40bf84c5, 0xcab85a9c, 0x498baa24, 0xbe07d9c6, 0x6b666756}, NULL };

static check_models_hashes_entry_t mdlhash_ruohis_end1 = { {0x51ff9322, 0x8b31b83d, 0x8988bebf, 0x0917dce7, 0xd9578e04}, NULL };
static check_models_hashes_entry_t mdlhash_ruohis_end2 = { {0x2ea71e4b, 0x0ef6cf22, 0x86d53ba5, 0x1145433d, 0xe6712054}, NULL };
static check_models_hashes_entry_t mdlhash_ruohis_end3 = { {0x04c3eda0, 0x2b4f2534, 0x127abbca, 0x755c97cf, 0x135b6597}, NULL };
static check_models_hashes_entry_t mdlhash_ruohis_end4 = { {0x4d5a54c1, 0x1fa8aaba, 0x600a5b2b, 0x7508ff3f, 0xc7af03de}, NULL };

static check_models_hashes_entry_t mdlhash_ruohis_b_bh100 = { {0x527fd5b6, 0xd490707f, 0xabd69622, 0xf3d18a69, 0xe9bc0eb9}, NULL };
static check_models_hashes_entry_t mdlhash_ruohis_b_bh100_other = { {0xb42135c1, 0x6816429c, 0x21e3ce3e, 0xfab9f8fc, 0x09387ae1}, NULL };

// plagues
static check_models_hashes_entry_t mdlhash_plaguespak_armor = { {0x5647e7b2, 0x52465746, 0xc10320fa, 0x1e92c90c, 0x27577c72}, NULL };
//static check_models_hashes_entry_t mdlhash_plaguespak_b_g_key = { {0x3f9779fe, 0x5ec019b7, 0xa25fe622, 0x6e217fa6, 0xe84cee45}, NULL };
//static check_models_hashes_entry_t mdlhash_plaguespak_b_s_key = { {0x370e1810, 0xb9bc0a5b, 0x4bb3fb54, 0x1573b0f5, 0x351207ab}, NULL };
static check_models_hashes_entry_t mdlhash_plaguespak_g_light = { {0x6231b892, 0x1f39d616, 0x1442715d, 0xfbfc2826, 0xc866d8d6}, NULL };
static check_models_hashes_entry_t mdlhash_plaguespak_g_nail = { {0xcb2e31c6, 0x1f1064ab, 0x5e0be681, 0x5e658642, 0xd9411ef4}, NULL };
static check_models_hashes_entry_t mdlhash_plaguespak_g_nail2 = { {0x7d3fe401, 0x738a4344, 0x4ab62439, 0xba7313eb, 0x6a6f8536}, NULL };
static check_models_hashes_entry_t mdlhash_plaguespak_g_rock = { {0xe31fc7b0, 0x35200618, 0x8ba6973c, 0x1296c555, 0xb2541bde}, NULL };
static check_models_hashes_entry_t mdlhash_plaguespak_g_rock2 = { {0x674eb3e9, 0xde325927, 0xdabd4337, 0xc97a755c, 0x97f4f1f9}, NULL };
static check_models_hashes_entry_t mdlhash_plaguespak_g_shot = { {0xd3486358, 0x4a3a3d37, 0x0efc43e4, 0x55a42f89, 0xf8078519}, NULL };
static check_models_hashes_entry_t mdlhash_plaguespak_grenade = { {0xe3a1b910, 0x28c4e36a, 0x1af69321, 0x9d19df99, 0x5bcebfcb}, NULL };
static check_models_hashes_entry_t mdlhash_plaguespak_missile = { {0xe047b3ec, 0xad03d2e2, 0x2a146207, 0x99e1f2df, 0xfb229f42}, NULL };
static check_models_hashes_entry_t mdlhash_plaguespak_s_spike = { {0xe7c61b11, 0x703a7f30, 0x0051a5da, 0xb84a5bd1, 0xe23645ac}, NULL };
static check_models_hashes_entry_t mdlhash_plaguespak_spike = { {0x28f1cb95, 0xafb8ed91, 0x6a8300ff, 0xeb29c03f, 0x28a2bbcb}, NULL };
/*
static check_models_hashes_entry_t mdlhash_plaguespak_v_light = { {0x3c9ca1d7, 0x77303f95, 0x0ad05a82, 0x64a83757, 0x8257cf75}, NULL };
static check_models_hashes_entry_t mdlhash_plaguespak_v_nail = { {0x71876b6d, 0x934d5f0a, 0x322763f9, 0x924fb71c, 0x5027e3b4}, NULL };
static check_models_hashes_entry_t mdlhash_plaguespak_v_nail2 = { {0x0b154635, 0x5a49f995, 0x9671641a, 0x2dfb1212, 0xe2631d44}, NULL };
static check_models_hashes_entry_t mdlhash_plaguespak_v_rock = { {0xbac51d54, 0x884906a3, 0xa7ebec69, 0xe994be29, 0xdd326508}, NULL };
static check_models_hashes_entry_t mdlhash_plaguespak_v_rock2 = { {0x170a3ecf, 0x5cd131ab, 0xfcecd4fb, 0x62151b89, 0x3bc663b7}, NULL };
static check_models_hashes_entry_t mdlhash_plaguespak_v_shot = { {0x93dc8f24, 0x6739d838, 0x996b00cc, 0x85c2d98f, 0x430b8e30}, NULL };
static check_models_hashes_entry_t mdlhash_plaguespak_v_shot2 = { {0x58e68b33, 0x1127186f, 0xd1bdae79, 0x66fd9ca3, 0x82421f9b}, NULL };
*/

// unknown
// these come with nQuake and are told to be "harmless"
static check_models_hashes_entry_t mdlhash_unknown_end2 = { {0xe3a1b910, 0x28c4e36a, 0x1af69321, 0x9d19df99, 0x5bcebfcb }, NULL };
static check_models_hashes_entry_t mdlhash_unknown_end3 = { {0xe3a1b910, 0x28c4e36a, 0x1af69321, 0x9d19df99, 0x5bcebfcb }, NULL };
static check_models_hashes_entry_t mdlhash_unknown_end4 = { {0xe3a1b910, 0x28c4e36a, 0x1af69321, 0x9d19df99, 0x5bcebfcb }, NULL };

// grenade converted from CPMA
//static check_models_hashes_entry_t mdlhash_cpma_grenade = { {0xe89d9866, 0xf52324c9, 0x005d0507, 0x083c8cb4, 0xc1918636 }, NULL };
// megaheath converted from Generations Arena
static check_models_hashes_entry_t mdlhash_generations_b_bh100 = { {0xc6b455ff, 0xad7cb845, 0xa7356729, 0x35375fcf, 0x10adb479}, NULL };

// megahealth alternatives
// this one is said to be used in the US
static check_models_hashes_entry_t sound_items_r_item2_wav_us = {{0xf62a00d2, 0x5fceaaca, 0x25f91692, 0xf7602cb7, 0x230da525}, NULL};
// this is just 11kHz version of the US one, but resampled to 11 kHz
// this one might be used widely in russia
static check_models_hashes_entry_t sound_items_r_item2_wav_ru = {{0x83a8e646, 0xbc4cc313, 0xa07aa96e, 0x9d81eada, 0xf619bd10}, NULL};

// Mindgrid Audio sound files
static check_models_hashes_entry_t sound_buttons_mindgrid_airbut1 = { {0xd5fbbce0, 0x2083e431, 0xaa11c54d, 0x089ce053, 0xdf03ce11}, NULL };
static check_models_hashes_entry_t sound_items_mindgrid_armor1 = { {0x1b47daed, 0x5a60cd6a, 0x83940499, 0x65eb651b, 0x4441f6cf}, NULL };
static check_models_hashes_entry_t sound_items_mindgrid_damage = { {0x3da087a3, 0x1799d4c7, 0x8ddabf31, 0x42e2de6f, 0x5bfdabec}, NULL };
static check_models_hashes_entry_t sound_items_mindgrid_damage2 = { {0xd0eb779c, 0x0bf1d83c, 0x120e1c7e, 0x50fa449b, 0x2cd4655b}, NULL };
static check_models_hashes_entry_t sound_items_mindgrid_damage3 = { {0x2e0c3b71, 0xdd52cfc9, 0x8e5fe1e5, 0x0ac48fd9, 0xa2d8b970}, NULL };
static check_models_hashes_entry_t sound_items_mindgrid_inv1 = { {0x787708ba, 0x63f52c51, 0x55835932, 0x7db46d86, 0xccc830cc}, NULL };
static check_models_hashes_entry_t sound_items_mindgrid_inv2 = { {0xb2a3bc8c, 0x7eb56b5f, 0x675e4d67, 0x24054040, 0x3b2ecd0b}, NULL };
static check_models_hashes_entry_t sound_items_mindgrid_inv3 = { {0xa1945433, 0x7f3e2c52, 0x9144528a, 0x02891cf0, 0xd95eb255}, NULL };
static check_models_hashes_entry_t sound_items_mindgrid_itembk2 = { {0x41dd6dad, 0x45a8c24b, 0xef56b75e, 0x5ab3915a, 0x2901a70f}, NULL };
static check_models_hashes_entry_t sound_misc_mindgrid_outwater = { {0x6be98515, 0xfeab0126, 0x80edc811, 0xe7cf7012, 0x1def4980}, NULL };
static check_models_hashes_entry_t sound_weapons_mindgrid_pkup = { {0xda261fbc, 0x12f47c68, 0x9e91e794, 0xce0a434d, 0xc4e35e77}, NULL };
static check_models_hashes_entry_t sound_player_mindgrid_plyrjmp8 = { {0x5a9e8263, 0xb9b3f06e, 0x8a047de1, 0x72c18bec, 0x547df977}, NULL };
static check_models_hashes_entry_t sound_items_mindgrid_protect = { {0x5948333f, 0xa28e882a, 0xb4b82964, 0xe10679c5, 0x191f8cb1}, NULL };
static check_models_hashes_entry_t sound_items_mindgrid_protect2 = { {0x29e977b0, 0x0d9378fe, 0xb4489037, 0x02d83d62, 0xce0b718d}, NULL };
static check_models_hashes_entry_t sound_items_mindgrid_protect3 = { {0x7619314c, 0x07b6901c, 0x000601e2, 0xc358367e, 0x999f90b1}, NULL };
static check_models_hashes_entry_t sound_items_mindgrid_r_item1 = { {0x0f5754d4, 0xa8b84c5f, 0x0001903a, 0xd3ab289c, 0xa93bc848}, NULL };
static check_models_hashes_entry_t sound_items_mindgrid_r_item2 = { {0xd2d0de39, 0x2bb78d33, 0x09ef3081, 0xbe90bacf, 0xbf71ecce}, NULL };
static check_models_hashes_entry_t sound_misc_mindgrid_water1 = { {0x838a0318, 0x0805e53e, 0x6ebf4065, 0xaa5fb9a0, 0xe1cad807}, NULL };
static check_models_hashes_entry_t sound_misc_mindgrid_water2 = { {0xfb0a6b17, 0x065fbc33, 0x5fab7cc5, 0x110c01aa, 0x278b612e}, NULL };

// CapnBub's new player model, see http://www.quakeworld.nu/forum/topic/6073/new-quake-models/page/1
static check_models_hashes_entry_t mdlhash_player_mdl_CapNBubs_FMOD_DM = { {0xC0223459, 0x42B97D8D, 0xC52FF472, 0xF3EE0710, 0x41E21132}, NULL };

// gpl_maps.pk3 include a small wav file to allow map to load
static check_models_hashes_entry_t sound_gpl_maps_silence_wav = { {0xc99871d4, 0xc60e0fef, 0x14e64bf9, 0xbaf43934, 0x5376df18}, NULL };

// rerelease
static check_models_hashes_entry_t sound_buttons_rerelease_airbut1 = { {0x81911593, 0x3e85656b, 0x7a9475d0, 0x87de29a0, 0x157d3ef9}, NULL };
static check_models_hashes_entry_t sound_items_rerelease_armor1 = { {0x1bde8fc5, 0xc979543f, 0x8fc7f57b, 0xe2c1367b, 0x62cac72f}, NULL };
static check_models_hashes_entry_t sound_items_rerelease_damage = { {0x4dde0192, 0x1791d662, 0xa33168eb, 0xb98d083f, 0x15ba0ded}, NULL };
static check_models_hashes_entry_t sound_items_rerelease_damage2 = { {0x6c9b6f7c, 0x85e48943, 0x803ddafd, 0x8249af31, 0x9967d89c}, NULL };
static check_models_hashes_entry_t sound_items_rerelease_damage3 = { {0x18a390ad, 0x0c47d3e9, 0x19db8c3b, 0x1426eda5, 0xa2feb55a}, NULL };
static check_models_hashes_entry_t sound_items_rerelease_health1 = { {0x3ef1d863, 0x683899cb, 0xd9191607, 0x02353423, 0x0737419c}, NULL };
static check_models_hashes_entry_t sound_items_rerelease_inv1 = { {0x24c5cf56, 0xb3569f7a, 0xb21bb96a, 0x95638065, 0x2ea0d036}, NULL };
static check_models_hashes_entry_t sound_items_rerelease_inv2 = { {0x810f09ea, 0x34d8c482, 0xcc9561b1, 0xffeba6d0, 0xc6610c57}, NULL };
static check_models_hashes_entry_t sound_items_rerelease_inv3 = { {0x037ed5b5, 0x27ab500b, 0xcee3abb1, 0xd882645a, 0x48e02c87}, NULL };
static check_models_hashes_entry_t sound_items_rerelease_protect = { {0x7f894d4b, 0xe4a5c499, 0xd06df01a, 0xb1e57bc8, 0xb2d552aa}, NULL };
static check_models_hashes_entry_t sound_items_rerelease_protect2 = { {0xa8a31b8a, 0xf96967b1, 0xc394287f, 0x3a5bf203, 0xe80d111b}, NULL };
static check_models_hashes_entry_t sound_items_rerelease_protect3 = { {0xd8a88cdf, 0x394d1b5b, 0x28fb397b, 0x4120f605, 0x3e5dbefa}, NULL };
static check_models_hashes_entry_t sound_items_rerelease_r_item1 = { {0xc850a036, 0x86199e27, 0x8550ac67, 0x7fc29886, 0x1d80678a}, NULL };
static check_models_hashes_entry_t sound_items_rerelease_r_item2 = { {0xb0e2cb5d, 0xcc12db33, 0x5d599343, 0x2835ac62, 0x76fa4846}, NULL };
static check_models_hashes_entry_t sound_items_rerelease_itembk2 = { {0xf3937197, 0x71d317b7, 0x7827aee9, 0x68ab6f3a, 0x5cb0e9c7}, NULL };
static check_models_hashes_entry_t sound_player_rerelease_land = { {0x349bc931, 0x8621a826, 0xca259e9d, 0x5eb296d1, 0xe0f4ac70}, NULL };
static check_models_hashes_entry_t sound_player_rerelease_land2 = { {0x8ac31277, 0xdfc8eedf, 0xf6f322ca, 0x37188a1f, 0xe3f7a688}, NULL };
static check_models_hashes_entry_t sound_misc_rerelease_outwater = { {0x13930c6c, 0xaa57abbf, 0x5356d6ea, 0x1a2e6d40, 0x6a818b4c}, NULL };
static check_models_hashes_entry_t sound_weapons_rerelease_pkup = { {0x6a0c9888, 0x2d68fa77, 0x5e448d95, 0x2a95666c, 0x842ee9a9}, NULL };
static check_models_hashes_entry_t sound_player_rerelease_plyrjmp8 = { {0xd33205fa, 0x2ec2aa75, 0x074e991b, 0x2f32c63e, 0xafbbbb6a}, NULL };
static check_models_hashes_entry_t sound_misc_rerelease_water1 = { {0xa694280d, 0xd6b28324, 0x9e2c2def, 0x007d86f7, 0xbb583438}, NULL };
static check_models_hashes_entry_t sound_misc_rerelease_water2 = { {0xd974d2db, 0x7c609ba1, 0x9ffefe98, 0x376e5f5d, 0x8cc0cbb9}, NULL };
static check_models_hashes_entry_t sound_misc_rerelease_menu1 = { {0x0849e8f9, 0x5828515c, 0x55d6b38c, 0xf7299ac3, 0x0655378e}, NULL };
static check_models_hashes_entry_t sound_misc_rerelease_menu2 = { {0xe028d3c0, 0x710031e1, 0xd83221ad, 0xd28205c7, 0x51c10a10}, NULL };
static check_models_hashes_entry_t sound_misc_rerelease_menu3 = { {0x2205061f, 0x00f4c078, 0xfa26934b, 0x15bacdfd, 0x98d90a7b}, NULL };
static check_models_hashes_entry_t sound_misc_rerelease_talk = { {0xf28522df, 0x7ea37652, 0xc4605d1f, 0xce10e1cf, 0x2d1fc5fc}, NULL };
static check_models_hashes_entry_t sound_misc_rerelease_basekey = { {0x6871924c, 0xbcc9e6dc, 0x6cea01c2, 0x367f979f, 0xb16619ae}, NULL };
static check_models_hashes_entry_t sound_doors_rerelease_runeuse = { {0x00ffef66, 0x4ed15aae, 0x8e67b5ef, 0x563f0c0f, 0x70b11c41}, NULL };

#define MAX_CHECK_MODELS 256
#define	FMOD_DM 1
#define FMOD_TF 2

typedef struct check_models_s {
	char		name[MAX_QPATH];
	qbool		modified;
	qbool		checked;
	int			flags;
	const void*	hash;
	check_models_hashes_entry_t*
				hash_alt;
} check_models_t;

static check_models_t check_models[MAX_CHECK_MODELS];
static int check_models_num = 0;
static float fmod_warn_time = 0.0f;

static qbool FMod_IsModelModified (const char *name, const int flags, const byte *buf, const size_t len)
{
	int i;
	unsigned char hash[DIGEST_SIZE];
	SHA1_CTX context;
	qbool found = false;

	SHA1Init (&context);
	SHA1Update (&context, (unsigned char *) buf, len);
	SHA1Final (hash, &context);

	for (i = 0; i < check_models_num; i++) {
		if (strcmp(name, check_models[i].name) == 0) {
			if (check_models[i].flags == flags) {
				found = true;
				break;
			}
		}
	}

	if (found) {
		if (memcmp(check_models[i].hash, hash, DIGEST_SIZE) == 0) {
			// original model
			return false;
		}
		else {
			check_models_hashes_entry_t *cur = check_models[i].hash_alt;
			while (cur) {
				if (memcmp(cur->hash, hash, DIGEST_SIZE) == 0 && Rulesets_AllowAlternateModel(name)) {
					// alternative legal model
					return false;
				}
				cur = cur->next;
			}
		}
	}

	// no match found
	return true;
}

static int FMod_AddModel (const char *name, const qbool flags, const void *hash)
{
	if (check_models_num >= MAX_CHECK_MODELS)
		return -1;

	strlcpy (check_models[check_models_num].name, name, sizeof (check_models[check_models_num].name));	
	check_models[check_models_num].checked = check_models[check_models_num].modified = false;
	check_models[check_models_num].flags = flags;
	check_models[check_models_num].hash = hash;
	check_models[check_models_num].hash_alt = NULL;
	return check_models_num++;
}

/// adds alternative models' hashes
static void FMod_AddModelAlt (int cm_num, check_models_hashes_entry_t *hash_new)
{
	check_models_hashes_entry_t* curr_head;
	if (cm_num < 0) return;

	curr_head = check_models[cm_num].hash_alt;
	check_models[cm_num].hash_alt = hash_new;
	hash_new->next = curr_head;
}

void FMod_CheckModel (const char *name, const void *buf, const size_t len)
{
	int i;
	qbool modified, relevent;

	for (i = 0; i < MAX_CHECK_MODELS && i < check_models_num; i++) {
		relevent = (cl.teamfortress && (check_models[i].flags & FMOD_TF)) ||
			(!cl.teamfortress && (check_models[i].flags & FMOD_DM));

		if (relevent && !strcasecmp (name, check_models[i].name))
			break;
	}

	if (i >= check_models_num)
		return;

	modified = FMod_IsModelModified (name, check_models[i].flags, buf, len);

	if (check_models[i].checked && !check_models[i].modified && modified) {
		if (!fmod_warn_time || (float) cls.realtime - fmod_warn_time >= 3.0f) {
			Cbuf_AddText("say warning: models changed !!  Use f_modified again\n");
			fmod_warn_time = (float) cls.realtime;
		}
	}

	check_models[i].modified = modified;
	check_models[i].checked = true;
}

void FMod_Init (void)
{
	int lastid;

	Cmd_AddCommand("f_modified", FMod_Response);

	memset (check_models, 0, sizeof (check_models));

	lastid = FMod_AddModel ("progs/armor.mdl",			FMOD_DM | FMOD_TF,	progs_armor_mdl_FMOD_DM_FMOD_TF);
	FMod_AddModelAlt(lastid, &mdlhash_debug_armor);
	FMod_AddModelAlt(lastid, &mdlhash_ruohis_armor);
	FMod_AddModelAlt(lastid, &mdlhash_plaguespak_armor);

	lastid = FMod_AddModel ("progs/backpack.mdl",		FMOD_DM | FMOD_TF,	progs_backpack_mdl_FMOD_DM_FMOD_TF);
	FMod_AddModelAlt(lastid, &mdlhash_debug_backpack);

	FMod_AddModel ("progs/bolt2.mdl",			FMOD_DM | FMOD_TF,	progs_bolt2_mdl_FMOD_DM_FMOD_TF);
	lastid = FMod_AddModel ("progs/end1.mdl",			FMOD_DM | FMOD_TF,	progs_end1_mdl_FMOD_DM_FMOD_TF);
	FMod_AddModelAlt(lastid, &mdlhash_ruohis_end1);
	lastid = FMod_AddModel ("progs/end2.mdl",			FMOD_DM | FMOD_TF,	progs_end2_mdl_FMOD_DM_FMOD_TF);
	FMod_AddModelAlt(lastid, &mdlhash_unknown_end2);
	FMod_AddModelAlt(lastid, &mdlhash_ruohis_end2);
	lastid = FMod_AddModel ("progs/end3.mdl",			FMOD_DM | FMOD_TF,	progs_end3_mdl_FMOD_DM_FMOD_TF);
	FMod_AddModelAlt(lastid, &mdlhash_unknown_end3);
	FMod_AddModelAlt(lastid, &mdlhash_ruohis_end3);
	lastid = FMod_AddModel ("progs/end4.mdl",			FMOD_DM | FMOD_TF,	progs_end4_mdl_FMOD_DM_FMOD_TF);
	FMod_AddModelAlt(lastid, &mdlhash_unknown_end4);
	FMod_AddModelAlt(lastid, &mdlhash_ruohis_end4);
	FMod_AddModel ("progs/eyes.mdl",			FMOD_DM | FMOD_TF,	progs_eyes_mdl_FMOD_DM_FMOD_TF);
	lastid = FMod_AddModel ("progs/g_light.mdl",			FMOD_DM | FMOD_TF,	progs_g_light_mdl_FMOD_DM_FMOD_TF);
	FMod_AddModelAlt(lastid, &mdlhash_debug_g_light);
	FMod_AddModelAlt(lastid, &mdlhash_plaguespak_g_light);
	FMod_AddModelAlt(lastid, &mdlhash_ruohis_g_light);

	lastid = FMod_AddModel ("progs/g_nail.mdl",			FMOD_DM | FMOD_TF,	progs_g_nail_mdl_FMOD_DM_FMOD_TF);
	FMod_AddModelAlt(lastid, &mdlhash_debug_g_nail);
	FMod_AddModelAlt(lastid, &mdlhash_plaguespak_g_nail);
	FMod_AddModelAlt(lastid, &mdlhash_ruohis_g_nail);
	FMod_AddModelAlt(lastid, &mdlhash_pdp_g_nail);

	lastid = FMod_AddModel ("progs/g_nail2.mdl",			FMOD_DM | FMOD_TF,	progs_g_nail2_mdl_FMOD_DM_FMOD_TF);
	FMod_AddModelAlt(lastid, &mdlhash_debug_g_nail2);
	FMod_AddModelAlt(lastid, &mdlhash_plaguespak_g_nail2);
	FMod_AddModelAlt(lastid, &mdlhash_ruohis_g_nail2);

	lastid = FMod_AddModel ("progs/g_rock.mdl",			FMOD_DM | FMOD_TF,	progs_g_rock_mdl_FMOD_DM_FMOD_TF);
	FMod_AddModelAlt(lastid, &mdlhash_debug_g_rock);
	FMod_AddModelAlt(lastid, &mdlhash_plaguespak_g_rock);
	FMod_AddModelAlt(lastid, &mdlhash_ruohis_g_rock);
	FMod_AddModelAlt(lastid, &mdlhash_pdp_g_rock);

	lastid = FMod_AddModel ("progs/g_rock2.mdl",			FMOD_DM | FMOD_TF,	progs_g_rock2_mdl_FMOD_DM_FMOD_TF);
	FMod_AddModelAlt(lastid, &mdlhash_debug_g_rock2);
	FMod_AddModelAlt(lastid, &mdlhash_plaguespak_g_rock2);
	FMod_AddModelAlt(lastid, &mdlhash_ruohis_g_rock2);
	FMod_AddModelAlt(lastid, &mdlhash_pdp_g_rock2);

	lastid = FMod_AddModel ("progs/g_shot.mdl",			FMOD_DM | FMOD_TF,	progs_g_shot_mdl_FMOD_DM_FMOD_TF);
	FMod_AddModelAlt(lastid, &mdlhash_debug_g_shot);
	FMod_AddModelAlt(lastid, &mdlhash_plaguespak_g_shot);
	FMod_AddModelAlt(lastid, &mdlhash_ruohis_g_shot);
	FMod_AddModelAlt(lastid, &mdlhash_pdp_g_shot);

	lastid = FMod_AddModel ("progs/gib1.mdl",			FMOD_DM | FMOD_TF,	progs_gib1_mdl_FMOD_DM_FMOD_TF);
	FMod_AddModelAlt(lastid, &mdlhash_debug_gib1);
	FMod_AddModelAlt(lastid, &mdlhash_ruohis_gib1);

	lastid = FMod_AddModel ("progs/gib2.mdl",			FMOD_DM | FMOD_TF,	progs_gib2_mdl_FMOD_DM_FMOD_TF);
	FMod_AddModelAlt(lastid, &mdlhash_debug_gib2);
	FMod_AddModelAlt(lastid, &mdlhash_ruohis_gib2);

	lastid = FMod_AddModel ("progs/gib3.mdl",			FMOD_DM | FMOD_TF,	progs_gib3_mdl_FMOD_DM_FMOD_TF);
	FMod_AddModelAlt(lastid, &mdlhash_debug_gib3);
	FMod_AddModelAlt(lastid, &mdlhash_ruohis_gib3);

	lastid = FMod_AddModel ("progs/grenade.mdl",			FMOD_DM | FMOD_TF,	progs_grenade_mdl_FMOD_DM_FMOD_TF);
	FMod_AddModelAlt(lastid, &mdlhash_debug_grenade);
	FMod_AddModelAlt(lastid, &mdlhash_plaguespak_grenade);
	FMod_AddModelAlt(lastid, &mdlhash_ruohis_grenade);
	//FMod_AddModelAlt(lastid, &mdlhash_cpma_grenade);

	lastid = FMod_AddModel ("progs/invisibl.mdl",		FMOD_DM | FMOD_TF,	progs_invisibl_mdl_FMOD_DM_FMOD_TF);
	FMod_AddModelAlt(lastid, &mdlhash_debug_invisibl);
	FMod_AddModelAlt(lastid, &mdlhash_ruohis_invisibl);

	lastid = FMod_AddModel ("progs/invulner.mdl",		FMOD_DM | FMOD_TF,	progs_invulner_mdl_FMOD_DM_FMOD_TF);
	FMod_AddModelAlt(lastid, &mdlhash_debug_invulner);
	FMod_AddModelAlt(lastid, &mdlhash_ruohis_invulner);

	lastid = FMod_AddModel ("progs/missile.mdl",			FMOD_DM | FMOD_TF,	progs_missile_mdl_FMOD_DM_FMOD_TF);
	FMod_AddModelAlt(lastid, &mdlhash_debug_missile);
	FMod_AddModelAlt(lastid, &mdlhash_plaguespak_missile);
	FMod_AddModelAlt(lastid, &mdlhash_ruohis_missile);

	lastid = FMod_AddModel ("progs/quaddama.mdl",		FMOD_DM | FMOD_TF,	progs_quaddama_mdl_FMOD_DM_FMOD_TF);
	FMod_AddModelAlt(lastid, &mdlhash_debug_quaddama);
	FMod_AddModelAlt(lastid, &mdlhash_ruohis_quaddama);

	lastid = FMod_AddModel ("progs/s_spike.mdl",			FMOD_DM | FMOD_TF,	progs_s_spike_mdl_FMOD_DM_FMOD_TF);
	FMod_AddModelAlt(lastid, &mdlhash_debug_s_spike);
	FMod_AddModelAlt(lastid, &mdlhash_plaguespak_s_spike);
	FMod_AddModelAlt(lastid, &mdlhash_ruohis_s_spike);

	lastid = FMod_AddModel ("progs/spike.mdl",			FMOD_DM | FMOD_TF,	progs_spike_mdl_FMOD_DM_FMOD_TF);
	FMod_AddModelAlt(lastid, &mdlhash_debug_spike);
	FMod_AddModelAlt(lastid, &mdlhash_plaguespak_spike);
	FMod_AddModelAlt(lastid, &mdlhash_ruohis_spike);

	lastid = FMod_AddModel ("progs/suit.mdl",			FMOD_DM | FMOD_TF,	progs_suit_mdl_FMOD_DM_FMOD_TF);
	FMod_AddModelAlt(lastid, &mdlhash_ruohis_suit);

	lastid = FMod_AddModel ("progs/player.mdl",			FMOD_DM,			progs_player_mdl_FMOD_DM);
	FMod_AddModelAlt (lastid, &mdlhash_player_mdl_CapNBubs_FMOD_DM);
	FMod_AddModel ("progs/player.mdl",			FMOD_TF,			progs_player_mdl_FMOD_TF);

	FMod_AddModel ("progs/tf_flag.mdl",			FMOD_TF,			progs_tf_flag_mdl_FMOD_TF);
	FMod_AddModel("progs/stag.mdl",				FMOD_TF,			progs_stag_mdl_FMOD_TF);
	FMod_AddModel("progs/basrkey.bsp",			FMOD_TF,			progs_basrkey_bsp_FMOD_TF);
	FMod_AddModel("progs/basbkey.bsp",			FMOD_TF,			progs_basbkey_bsp_FMOD_TF);
	FMod_AddModel("progs/w_s_key.mdl",			FMOD_TF,			progs_w_s_key_mdl_FMOD_TF);
	FMod_AddModel("progs/w_g_key.mdl",			FMOD_TF,			progs_w_g_key_mdl_FMOD_TF);
	FMod_AddModel("progs/b_g_key.mdl",			FMOD_TF,			progs_b_g_key_mdl_FMOD_TF);
	FMod_AddModel("progs/b_s_key.mdl",			FMOD_TF,			progs_b_s_key_mdl_FMOD_TF);
	FMod_AddModel("progs/ff_flag.mdl",			FMOD_TF,			progs_ff_flag_mdl_FMOD_TF);
	FMod_AddModel("progs/harbflag.mdl",			FMOD_TF,			progs_harbflag_mdl_FMOD_TF);
	FMod_AddModel("progs/princess.mdl",			FMOD_TF,			progs_princess_mdl_FMOD_TF);
	FMod_AddModel ("progs/turrbase.mdl",		FMOD_TF,			progs_turrbase_mdl_FMOD_TF);
	FMod_AddModel ("progs/turrgun.mdl",			FMOD_TF,			progs_turrgun_mdl_FMOD_TF);
	FMod_AddModel ("progs/disp.mdl",			FMOD_TF,			progs_disp_mdl_FMOD_TF);
	FMod_AddModel ("progs/tf_stan.mdl",			FMOD_TF,			progs_tf_stan_mdl_FMOD_TF);
	FMod_AddModel ("progs/hgren2.mdl",			FMOD_TF,			progs_hgren2_mdl_FMOD_TF); // gren1
	FMod_AddModel ("progs/grenade2.mdl",		FMOD_TF,			progs_grenade2_mdl_FMOD_TF); // gren2
	FMod_AddModel ("progs/detpack.mdl",			FMOD_TF,			progs_detpack_mdl_FMOD_TF); // detpack

	FMod_AddModel ("progs/s_bubble.spr",		FMOD_DM | FMOD_TF,	progs_s_bubble_spr_FMOD_DM_FMOD_TF);
	FMod_AddModel ("progs/s_explod.spr",		FMOD_DM | FMOD_TF,	progs_s_explod_spr_FMOD_DM_FMOD_TF);

	lastid = FMod_AddModel ("maps/b_bh100.bsp",			FMOD_DM | FMOD_TF,	maps_b_bh100_bsp_FMOD_DM_FMOD_TF);
	FMod_AddModelAlt(lastid, &mdlhash_ruohis_b_bh100);
	FMod_AddModelAlt(lastid, &mdlhash_ruohis_b_bh100_other);
	FMod_AddModelAlt(lastid, &mdlhash_generations_b_bh100);

	//Wav files
	lastid = FMod_AddModel ("sound/buttons/airbut1.wav",	FMOD_DM | FMOD_TF,	sound_buttons_airbut1_wav_FMOD_DM_FMOD_TF);
		FMod_AddModelAlt(lastid, &sound_buttons_mindgrid_airbut1);
		FMod_AddModelAlt(lastid, &sound_buttons_rerelease_airbut1);
	lastid = FMod_AddModel ("sound/items/armor1.wav",	FMOD_DM | FMOD_TF,	sound_items_armor1_wav_FMOD_DM_FMOD_TF);
		FMod_AddModelAlt(lastid, &sound_items_mindgrid_armor1);
		FMod_AddModelAlt(lastid, &sound_items_rerelease_armor1);
	lastid = FMod_AddModel ("sound/items/damage.wav",	FMOD_DM | FMOD_TF,	sound_items_damage_wav_FMOD_DM_FMOD_TF);
		FMod_AddModelAlt(lastid, &sound_items_mindgrid_damage);
		FMod_AddModelAlt(lastid, &sound_items_rerelease_damage);
	lastid = FMod_AddModel ("sound/items/damage2.wav",	FMOD_DM | FMOD_TF,	sound_items_damage2_wav_FMOD_DM_FMOD_TF);
		FMod_AddModelAlt(lastid, &sound_items_mindgrid_damage2);
		FMod_AddModelAlt(lastid, &sound_items_rerelease_damage2);
	lastid = FMod_AddModel ("sound/items/damage3.wav",	FMOD_DM | FMOD_TF,	sound_items_damage3_wav_FMOD_DM_FMOD_TF);
		FMod_AddModelAlt(lastid, &sound_items_mindgrid_damage3);
		FMod_AddModelAlt(lastid, &sound_items_rerelease_damage3);
	lastid = FMod_AddModel ("sound/items/health1.wav",	FMOD_DM | FMOD_TF,	sound_items_health1_wav_FMOD_DM_FMOD_TF);
		FMod_AddModelAlt(lastid, &sound_items_rerelease_health1);
	lastid = FMod_AddModel ("sound/items/inv1.wav",		FMOD_DM | FMOD_TF,	sound_items_inv1_wav_FMOD_DM_FMOD_TF);
		FMod_AddModelAlt(lastid, &sound_items_mindgrid_inv1);
		FMod_AddModelAlt(lastid, &sound_items_rerelease_inv1);
	lastid = FMod_AddModel ("sound/items/inv2.wav",		FMOD_DM | FMOD_TF,	sound_items_inv2_wav_FMOD_DM_FMOD_TF);
		FMod_AddModelAlt(lastid, &sound_items_mindgrid_inv2);
		FMod_AddModelAlt(lastid, &sound_items_rerelease_inv2);
	lastid = FMod_AddModel ("sound/items/inv3.wav",		FMOD_DM | FMOD_TF,	sound_items_inv3_wav_FMOD_DM_FMOD_TF);
		FMod_AddModelAlt(lastid, &sound_items_mindgrid_inv3);
		FMod_AddModelAlt(lastid, &sound_items_rerelease_inv3);
	lastid = FMod_AddModel ("sound/items/itembk2.wav",	FMOD_DM | FMOD_TF,	sound_items_itembk2_wav_FMOD_DM_FMOD_TF);
		FMod_AddModelAlt(lastid, &sound_items_mindgrid_itembk2);
		FMod_AddModelAlt(lastid, &sound_items_rerelease_itembk2);
	lastid = FMod_AddModel ("sound/player/land.wav",		FMOD_DM | FMOD_TF,	sound_player_land_wav_FMOD_DM_FMOD_TF);
		FMod_AddModelAlt(lastid, &sound_player_rerelease_land);
	lastid = FMod_AddModel ("sound/player/land2.wav",	FMOD_DM | FMOD_TF,	sound_player_land2_wav_FMOD_DM_FMOD_TF);
		FMod_AddModelAlt(lastid, &sound_player_rerelease_land2);
	lastid = FMod_AddModel ("sound/misc/outwater.wav",	FMOD_DM | FMOD_TF,	sound_misc_outwater_wav_FMOD_DM_FMOD_TF);
		FMod_AddModelAlt(lastid, &sound_misc_mindgrid_outwater);
		FMod_AddModelAlt(lastid, &sound_misc_rerelease_outwater);
	lastid = FMod_AddModel ("sound/weapons/pkup.wav",	FMOD_DM | FMOD_TF,	sound_weapons_pkup_wav_FMOD_DM_FMOD_TF);
		FMod_AddModelAlt(lastid, &sound_weapons_mindgrid_pkup);
		FMod_AddModelAlt(lastid, &sound_weapons_rerelease_pkup);
	lastid = FMod_AddModel ("sound/player/plyrjmp8.wav",	FMOD_DM | FMOD_TF,	sound_player_plyrjmp8_wav_FMOD_DM_FMOD_TF);
		FMod_AddModelAlt(lastid, &sound_player_mindgrid_plyrjmp8);
		FMod_AddModelAlt(lastid, &sound_player_rerelease_plyrjmp8);
	lastid = FMod_AddModel ("sound/items/protect.wav",	FMOD_DM | FMOD_TF,	sound_items_protect_wav_FMOD_DM_FMOD_TF);
		FMod_AddModelAlt(lastid, &sound_items_mindgrid_protect);
		FMod_AddModelAlt(lastid, &sound_items_rerelease_protect);
	lastid = FMod_AddModel ("sound/items/protect2.wav",	FMOD_DM | FMOD_TF,	sound_items_protect2_wav_FMOD_DM_FMOD_TF);
		FMod_AddModelAlt(lastid, &sound_items_mindgrid_protect2);
		FMod_AddModelAlt(lastid, &sound_items_rerelease_protect2);
	lastid = FMod_AddModel ("sound/items/protect3.wav",	FMOD_DM | FMOD_TF,	sound_items_protect3_wav_FMOD_DM_FMOD_TF);
		FMod_AddModelAlt(lastid, &sound_items_mindgrid_protect3);
		FMod_AddModelAlt(lastid, &sound_items_rerelease_protect3);
	lastid = FMod_AddModel ("sound/items/r_item1.wav",	FMOD_DM | FMOD_TF,	sound_items_r_item1_wav_FMOD_DM_FMOD_TF);
		FMod_AddModelAlt(lastid, &sound_items_mindgrid_r_item1);
		FMod_AddModelAlt(lastid, &sound_items_rerelease_r_item1);

	lastid = FMod_AddModel ("sound/items/r_item2.wav",	FMOD_DM | FMOD_TF,	sound_items_r_item2_wav_FMOD_DM_FMOD_TF);
		FMod_AddModelAlt(lastid, &sound_items_r_item2_wav_us);
		FMod_AddModelAlt(lastid, &sound_items_r_item2_wav_ru);
		FMod_AddModelAlt(lastid, &sound_items_mindgrid_r_item2);
		FMod_AddModelAlt(lastid, &sound_items_rerelease_r_item2);

	lastid = FMod_AddModel ("sound/misc/water1.wav",		FMOD_DM | FMOD_TF,	sound_misc_water1_wav_FMOD_DM_FMOD_TF);
		FMod_AddModelAlt(lastid, &sound_misc_mindgrid_water1);
		FMod_AddModelAlt(lastid, &sound_misc_rerelease_water1);
	lastid = FMod_AddModel ("sound/misc/water2.wav",		FMOD_DM | FMOD_TF,	sound_misc_water2_wav_FMOD_DM_FMOD_TF);
		FMod_AddModelAlt(lastid, &sound_misc_mindgrid_water2);
		FMod_AddModelAlt(lastid, &sound_misc_rerelease_water2);

	lastid = FMod_AddModel("sound/misc/menu1.wav", FMOD_DM | FMOD_TF, sound_misc_menu1_wav_FMOD_DM_FMOD_TF);
		FMod_AddModelAlt(lastid, &sound_misc_rerelease_menu1);
	lastid = FMod_AddModel("sound/misc/menu2.wav", FMOD_DM | FMOD_TF, sound_misc_menu2_wav_FMOD_DM_FMOD_TF);
		FMod_AddModelAlt(lastid, &sound_misc_rerelease_menu2);
	lastid = FMod_AddModel("sound/misc/menu3.wav", FMOD_DM | FMOD_TF, sound_misc_menu3_wav_FMOD_DM_FMOD_TF);
		FMod_AddModelAlt(lastid, &sound_misc_rerelease_menu3);
	lastid = FMod_AddModel("sound/misc/talk.wav", FMOD_DM | FMOD_TF, sound_misc_talk_wav_FMOD_DM_FMOD_TF);
		FMod_AddModelAlt(lastid, &sound_misc_rerelease_talk);
	lastid = FMod_AddModel("sound/misc/basekey.wav", FMOD_DM | FMOD_TF, sound_misc_basekey_wav_FMOD_DM_FMOD_TF);
		FMod_AddModelAlt (lastid, &sound_gpl_maps_silence_wav);
		FMod_AddModelAlt(lastid, &sound_misc_rerelease_basekey);
	lastid = FMod_AddModel("sound/doors/runeuse.wav", FMOD_DM | FMOD_TF, sound_doors_runeuse_wav_FMOD_DM_FMOD_TF);
		FMod_AddModelAlt(lastid, &sound_doors_rerelease_runeuse);

	FMod_AddModel ("gfx/colormap.lmp",			FMOD_DM | FMOD_TF,	gfx_colormap_lmp_FMOD_DM_FMOD_TF);
	FMod_AddModel ("gfx/palette.lmp",			FMOD_DM | FMOD_TF,	gfx_palette_lmp_FMOD_DM_FMOD_TF);
}

void FMod_ClearChecks(void)
{
	int i;
	for (i = 0; i < check_models_num; ++i) {
		check_models[i].checked = false;
	}
}

char *FMod_Response_Text(void)
{
	static char buf[512];
	int i, count;
	qbool relevent;

	strlcpy(buf, "modified:", sizeof(buf));

	for (i = count = 0; i < check_models_num; i++) {
		relevent = (cl.teamfortress && (check_models[i].flags & FMOD_TF)) || 
			(!cl.teamfortress && (check_models[i].flags & FMOD_DM));

		if (check_models[i].checked && check_models[i].modified && relevent ) {
			if (strlen (buf) < 240) {
				strlcat (buf, va(" %s", COM_SkipPath (check_models[i].name)), sizeof (buf));
				count++;
			} else {
				strlcat (buf, " & more...", sizeof (buf));
				break;
			}
		}
	}

	if (!count)
		strlcpy (buf, "all models ok", sizeof (buf));
	
	return buf;
}

void FMod_Response (void)
{
	const char *text = FMod_Response_Text();
	const char *cmd  = cls.state == ca_disconnected ? "echo" : "say";

	// {} required for color codes; green = clean, red = modified files detected
	if (strcmp(text, "all models ok") == 0)
		Cbuf_AddText(va("%s {&c0f0%s&r}\n", cmd, text));
	else
		Cbuf_AddText(va("%s {&cf00%s&r}\n", cmd, text));
}
