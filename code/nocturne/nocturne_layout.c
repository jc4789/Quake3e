/*
===========================================================================
Copyright (C) 1999-2005 Id Software, Inc.
Copyright (C) Nocturne contributors

This file is part of Quake III Arena source code.

Quake III Arena source code is free software; you can redistribute it
and/or modify it under the terms of the GNU General Public License as
published by the Free Software Foundation; either version 2 of the License,
or (at your option) any later version.

Quake III Arena source code is distributed in the hope that it will be
useful, but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
GNU General Public License for more details.

You should have received a copy of the GNU General Public License
along with Quake III Arena source code; if not, write to the Free Software
Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA  02110-1301  USA
===========================================================================
*/

// 32 bit の int で決まった形の大きさ：QVM の記憶、地図と模型と字のファイル、AAS のファイル。

#include "../qcommon/q_shared.h"
#include "../qcommon/qcommon.h"
#include "../qcommon/qfiles.h"
#include "../renderercommon/tr_types.h"
#include "../game/g_public.h"
#include "../cgame/cg_public.h"
#include "../ui/ui_public.h"
#include "../botlib/botlib.h"
#include "../botlib/be_aas.h"
#include "../botlib/be_ea.h"
#include "../botlib/be_ai_goal.h"
#include "../botlib/be_ai_move.h"
#include "../botlib/be_ai_chat.h"
#include "../botlib/be_ai_weap.h"
#include "../botlib/aasfile.h"

#define LAYOUT( type, bytes ) static_assert( sizeof( type ) == bytes )

// エンジンと QVM の間で渡す物
LAYOUT( pc_token_t, 1040 );
LAYOUT( vmCvar_t, 272 );
LAYOUT( cplane_t, 20 );
LAYOUT( trace_t, 56 );
LAYOUT( markFragment_t, 8 );
LAYOUT( orientation_t, 48 );
LAYOUT( gameState_t, 20100 );
LAYOUT( playerState_t, 468 );
LAYOUT( usercmd_t, 24 );
LAYOUT( trajectory_t, 36 );
LAYOUT( entityState_t, 208 );
LAYOUT( qtime_t, 36 );
LAYOUT( polyVert_t, 24 );
LAYOUT( refEntity_t, 140 );
LAYOUT( refdef_t, 368 );
LAYOUT( glconfig_t, 11332 );
LAYOUT( entityShared_t, 308 );
LAYOUT( sharedEntity_t, 516 );
LAYOUT( snapshot_t, 53772 );
LAYOUT( uiClientState_t, 3084 );
LAYOUT( bot_input_t, 40 );
LAYOUT( bsp_surface_t, 24 );
LAYOUT( bsp_trace_t, 84 );
LAYOUT( bot_entitystate_t, 112 );
LAYOUT( aas_trace_t, 36 );
LAYOUT( aas_entityinfo_t, 140 );
LAYOUT( aas_areainfo_t, 52 );
LAYOUT( aas_clientmove_t, 84 );
LAYOUT( aas_altroutegoal_t, 24 );
LAYOUT( aas_predictroute_t, 36 );
LAYOUT( bot_goal_t, 56 );
LAYOUT( bot_initmove_t, 68 );
LAYOUT( bot_moveresult_t, 52 );
LAYOUT( bot_avoidspot_t, 20 );
LAYOUT( bot_consolemessage_qvm_t, 276 );
LAYOUT( bot_matchvariable_t, 8 );
LAYOUT( bot_match_t, 328 );
LAYOUT( projectileinfo_t, 208 );
LAYOUT( weaponinfo_t, 552 );

// 地図、模型、字、QVM のファイル
LAYOUT( glyphInfo_t, 80 );
LAYOUT( fontInfo_t, 20548 );
LAYOUT( vmHeader_t, 36 );
LAYOUT( md3Frame_t, 56 );
LAYOUT( md3Tag_t, 112 );
LAYOUT( md3Surface_t, 108 );
LAYOUT( md3Shader_t, 68 );
LAYOUT( md3Triangle_t, 12 );
LAYOUT( md3St_t, 8 );
LAYOUT( md3XyzNormal_t, 8 );
LAYOUT( md3Header_t, 108 );
LAYOUT( mdrWeight_t, 20 );
LAYOUT( mdrVertex_t, 44 );
LAYOUT( mdrTriangle_t, 12 );
LAYOUT( mdrSurface_t, 168 );
LAYOUT( mdrBone_t, 48 );
LAYOUT( mdrFrame_t, 104 );
LAYOUT( mdrCompBone_t, 24 );
LAYOUT( mdrCompFrame_t, 64 );
LAYOUT( mdrLOD_t, 12 );
LAYOUT( mdrTag_t, 36 );
LAYOUT( mdrHeader_t, 104 );
LAYOUT( lump_t, 8 );
LAYOUT( dheader_t, 144 );
LAYOUT( dmodel_t, 40 );
LAYOUT( dshader_t, 72 );
LAYOUT( dplane_t, 16 );
LAYOUT( dnode_t, 36 );
LAYOUT( dleaf_t, 48 );
LAYOUT( dbrushside_t, 8 );
LAYOUT( dbrush_t, 12 );
LAYOUT( dfog_t, 72 );
LAYOUT( drawVert_t, 44 );
LAYOUT( dsurface_t, 104 );

// AAS のファイル
LAYOUT( aas_bbox_t, 32 );
LAYOUT( aas_reachability_t, 44 );
LAYOUT( aas_areasettings_t, 28 );
LAYOUT( aas_portal_t, 20 );
LAYOUT( aas_cluster_t, 16 );
LAYOUT( aas_plane_t, 20 );
LAYOUT( aas_edge_t, 8 );
LAYOUT( aas_face_t, 24 );
LAYOUT( aas_area_t, 48 );
LAYOUT( aas_node_t, 12 );
LAYOUT( aas_lump_t, 8 );
LAYOUT( aas_header_t, 124 );
