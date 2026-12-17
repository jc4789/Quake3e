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

// Nocturne の層の部品が分け合うもの。

#pragma once

#include <nocturne/core.h>
#include <nocturne/ui.h>

typedef struct {
	struct ui_window	*win;		// VKimp_Init の前と VKimp_Shutdown の後は NULL
	int			width, height;		// 最後の UI_EVENT_KIND_RESIZE が言った窓の客の面の大きさ
	qboolean	isFullscreen;
} nocturneWindow_t;

extern nocturneWindow_t nwin;

extern cvar_t *in_nograb;

void IN_Init( void );
void IN_Frame( void );
void IN_Shutdown( void );

// 窓の事象一つを Quake の事象と窓の状態にする（HandleEvents が ui_window_event の事象ごとに呼ぶ）。
void Nocturne_WindowEvent( const struct ui_event *e );

// OS のパス ospath（このプログラムのノードの表示のパスの下）の物を、権利 access で開く（nocturne_files.c）。frames は
// n_handle_open の引数で、NULL でよい。
n_result Nocturne_OpenPath( const char *ospath, uint64_t access, const struct n_frames *frames, n_handle *out );

// h の問い name の答えの NFrame を n_alloc で取った置き場に読み、スキーマ schema と中身の大きさ min_payload 以上を確かめて
// *out へ（n_free で返す）（nocturne_files.c）。
n_result Nocturne_Query( n_handle h, n_text name, struct n_schema schema, uint64_t min_payload, struct n_frame **out );
