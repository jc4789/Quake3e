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

// プロセスに一つの完了の待ち行列（nocturne_main.c）。完了の key は、何が起きたかを言う。
enum : uint64_t {
	COMPLETION_NETWORK = 1,		// UDP の socket。socket ごとに続きの三つ
	COMPLETION_LOOKUP = 4,		// 名前引き
	COMPLETION_SOCKS,			// SOCKS の server との接続
	COMPLETION_TERMINAL,		// 端末からの入力と中断
};

// 待ち行列のハンドル。作れなければ 0。
n_handle Nocturne_Completions( void );
// 何かが起きるのを deadline まで待ち、起きた事を覚える。0 なら待たない。
void Nocturne_Wait( uint64_t deadline );
// key の事が起きたと覚える。
void Nocturne_Notice( uint64_t key );
// key の事が起きていれば、忘れて真を返す。
qboolean Nocturne_Happened( uint64_t key );

// 単調な時計の時刻 clock を、Sys_Milliseconds と同じ起点の ms にする（nocturne_main.c）。
int Nocturne_Milliseconds( uint64_t clock );

// 端末から起動された時の、端末への出力と端末からの入力（nocturne_console.c）。
void Nocturne_OpenTerminal( const struct n_startup_frame *start, const struct n_command_start *command );
void Nocturne_CloseOutput( int status );

// 致命的な誤り error を、端末があれば端末に、無ければ窓に見せ、利用者が窓を閉じるまで戻らない（nocturne_console.c）。
void Nocturne_ShowError( const char *error );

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

// OS のパス ospath（このプログラムのノードの表示のパスの下）の物を、権利 access で開く。flags と type は n_path_open と同じ
// （nocturne_files.c）。
n_result Nocturne_OpenPath( const char *ospath, uint64_t access, uint64_t flags, n_text type, n_handle *out );
