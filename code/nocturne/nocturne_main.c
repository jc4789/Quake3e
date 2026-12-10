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

// Nocturne の起動、終了、ログ、エラー、時刻、眠り、ライブラリー。

#include "../qcommon/q_shared.h"
#include "../qcommon/qcommon.h"
#include "../client/client.h"

#include "nocturne_local.h"

// 初めて呼んだ時からの時間（単調な時計）。
static uint64_t timeBase;

static uint64_t ElapsedNs( void )
{
	uint64_t now = n_clock_monotonic();

	if ( !timeBase )
		timeBase = now;

	return now - timeBase;
}


int Sys_Milliseconds( void )
{
	return (int)( ElapsedNs() / N_NS_PER_MS );
}


int64_t Sys_Microseconds( void )
{
	return (int64_t)( ElapsedNs() / N_NS_PER_US );
}


/*
==================
Sys_Sleep

msec ミリ秒止まる。負の msec はネットワークのパケットを待つ。
==================
*/
void Sys_Sleep( int msec )
{
	if ( msec < 0 ) {
		// マップを読んでいない専用サーバーだけがここへ来る
		while ( NET_Sleep( 3000 * 1000 ) )
			;
		return;
	}

	if ( msec == 0 )
		return;

	n_sleep_until( n_clock_after( (uint64_t)msec * N_NS_PER_MS ) );
}


void Sys_SendKeyEvents( void )
{
	HandleEvents();
}


qboolean Sys_RandomBytes( byte *string, int len )
{
	return n_random( string, (uint64_t)len ) >= 0 ? qtrue : qfalse;
}


// Nocturne が動く機械の下限は、ここで問う 64 MB よりずっと大きい。
qboolean Sys_LowPhysicalMemory( void )
{
	return qfalse;
}


/*
==================
ログ

プロセスのログ（n_log）は一行ずつ書く。Com_Printf は行の途中で区切って呼ぶので、改行まで溜める。色のコードのほかの制御文字は
除く。
==================
*/
static char logLine[ MAXPRINTMSG ];
static size_t logLength;

static void Sys_FlushLog( void )
{
	if ( logLength ) {
		n_log( (n_text){ (const uint8_t *)logLine, logLength } );
		logLength = 0;
	}
}


void Sys_Print( const char *msg )
{
	for ( ; *msg != '\0'; msg++ ) {
		if ( *msg == '\n' ) {
			Sys_FlushLog();
			continue;
		}
		if ( ( *msg < ' ' && *msg != '\t' ) || *msg == 127 )
			continue;
		if ( logLength == sizeof( logLine ) )
			Sys_FlushLog();
		logLine[ logLength++ ] = *msg;
	}
}


/*
==================
ライブラリー

ネイティブの VM のモジュールは、このプログラムのノードの .NLIB を n_library_load で読み、シンボルは名前で引く。読み込んだ
イメージはプロセスの終わりまで外れない（同じファイルを読み込み直せば同じイメージが返る）ので、Sys_UnloadLibrary は何も
しない。
==================
*/
static int loadFunctionErrors;

// 結果コード r の文を text に NUL で終えて書く。
static const char *ResultText( n_result r, char *text, size_t capacity )
{
	n_result n = n_result_text( r, (uint8_t *)text, capacity - 1 );

	text[ n < 0 ? 0 : (size_t)n >= capacity ? capacity - 1 : (size_t)n ] = '\0';
	return text;
}

// NFrame の中の字の slice を text に NUL で終えて書く。
static const char *FrameText( const struct n_frame *frame, struct n_frame_slice slice, char *text, size_t capacity )
{
	n_text t = n_frame_slice_fits( frame, slice, 1 ) ? n_frame_text( frame, slice ) : (n_text){ 0 };
	size_t length = t.byte_len < capacity ? (size_t)t.byte_len : capacity - 1;

	memcpy( text, t.utf8_ptr, length );
	text[ length ] = '\0';
	return text;
}


void *Sys_LoadLibrary( const char *name )
{
	uint64_t failure[ 128 ];
	const struct n_frame *frame = (const struct n_frame *)failure;
	const struct n_image *image;
	char why[ 256 ];
	n_handle file;
	n_result r;

	r = Nocturne_OpenPath( name, N_STORE_ACCESS_READ | N_STORE_ACCESS_LOAD, NULL, &file );
	if ( r < 0 ) {
		// 探す道（FS_LoadLibrary）の中の無いファイルは失敗として伝えない
		if ( r != -N_ERR_NOT_FOUND )
			Com_Printf( "%s を開けない：%s\n", name, ResultText( r, why, sizeof( why ) ) );
		return NULL;
	}

	Com_Memset( failure, 0, sizeof( failure ) );
	r = n_library_load( 0, file, (struct n_frame *)failure, sizeof( failure ), &image );
	n_handle_close( file );
	if ( r < 0 ) {
		if ( n_frame_fits( frame, sizeof( failure ) ) && n_frame_is( frame, N_LINK_FAILURE_SCHEMA ) &&
				frame->payload_bytes >= sizeof( struct n_link_failure ) ) {
			const struct n_link_failure *f = n_frame_payload( frame );
			char library[ MAX_QPATH ], symbol[ MAX_QPATH ];

			Com_Printf( "%s を読み込めない：%s（ライブラリー %s の %s）\n", name, ResultText( r, why, sizeof( why ) ),
				FrameText( frame, f->library, library, sizeof( library ) ), FrameText( frame, f->symbol, symbol, sizeof( symbol ) ) );
		} else {
			Com_Printf( "%s を読み込めない：%s\n", name, ResultText( r, why, sizeof( why ) ) );
		}
		return NULL;
	}

	return (void *)image;
}


void *Sys_LoadFunction( void *handle, const char *name )
{
	void *symbol;

	if ( n_image_symbol( handle, (n_text){ (const uint8_t *)name, strlen( name ) }, NULL, 0, &symbol ) < 0 ) {
		Com_Printf( "Sys_LoadFunction: エクスポート %s が無い\n", name );
		loadFunctionErrors++;
		return NULL;
	}
	return symbol;
}


int Sys_LoadFunctionErrors( void )
{
	int result = loadFunctionErrors;

	loadFunctionErrors = 0;
	return result;
}


// 何もしない：イメージはプロセスの終わりまで外れない。
void Sys_UnloadLibrary( void *handle )
{
	(void)handle;
}


void Sys_Init( void )
{
	Cvar_Set( "arch", OS_STRING " " ARCH_STRING );
}


// プログラムはここだけで終わる
void NORETURN Sys_Exit( int code )
{
	Sys_FlushLog();
	exit( code );
}


void NORETURN Sys_Quit( void )
{
	CL_Shutdown( "", qtrue );

	Sys_Exit( 0 );
}


void NORETURN FORMAT_PRINTF(1, 2) QDECL Sys_Error( const char *format, ... )
{
	va_list argptr;
	char text[1024];

	va_start( argptr, format );
	Q_vsnprintf( text, sizeof( text ), format, argptr );
	va_end( argptr );

	CL_Shutdown( text, qtrue );

	Sys_Print( "Sys_Error: " );
	Sys_Print( text );
	Sys_Print( "\n" );

	Sys_Exit( 1 );
}


/*
==================
コマンドライン

端末のコマンドとして起動されれば、型付きの引数（N_COMMAND_START_SCHEMA）を、空白で区切った一行の Quake のコマンドライン
にする。ほかの起動では空。
==================
*/
static char *CommandLine( const struct n_startup_frame *start )
{
	const struct n_frame *frame = start->frame;
	const struct n_command_start *command;
	const struct n_command_arg *args;
	char *line;
	size_t length = 0, capacity = 1;
	uint64_t i;

	line = malloc( capacity );
	line[0] = '\0';

	if ( !frame || !n_frame_fits( frame, start->frame_bytes ) || !n_frame_is( frame, N_COMMAND_START_SCHEMA ) ||
			frame->payload_bytes < sizeof( struct n_command_start ) )
		return line;
	command = n_frame_payload( frame );
	args = n_frame_array( frame, command->args, sizeof( *args ) );
	if ( !args )
		return line;

	for ( i = 0; i < command->args.count; i++ ) {
		char number[ 32 ];
		n_text text = { 0 };
		const char *prefix = "";

		if ( args[i].kind == N_COMMAND_ARG_NUMBER ) {
			Com_sprintf( number, sizeof( number ), "%lld", (long long)args[i].number );
			text = (n_text){ (const uint8_t *)number, strlen( number ) };
		} else if ( args[i].kind == N_COMMAND_ARG_FLAG ) {
			if ( n_frame_slice_fits( frame, args[i].name, 1 ) )
				text = n_frame_text( frame, args[i].name );
			prefix = text.byte_len == 1 ? "-" : "--";
		} else if ( n_frame_slice_fits( frame, args[i].text, 1 ) ) {
			text = n_frame_text( frame, args[i].text );
		}

		capacity = length + 1 + strlen( prefix ) + text.byte_len + 1;
		line = realloc( line, capacity );
		if ( length )
			line[ length++ ] = ' ';
		memcpy( line + length, prefix, strlen( prefix ) );
		length += strlen( prefix );
		memcpy( line + length, text.utf8_ptr, text.byte_len );
		length += text.byte_len;
		line[ length ] = '\0';
	}

	return line;
}


int64_t n_process_entry( const struct n_startup_frame *start )
{
	char con_title[ MAX_CVAR_VALUE_STRING ];
	int xpos, ypos;
	char *cmdline = CommandLine( start );

	Com_EarlyParseCmdLine( cmdline, con_title, sizeof( con_title ), &xpos, &ypos );

	Com_Init( cmdline );

	while ( 1 ) {
		IN_Frame();
		Com_Frame( CL_NoDelay() );
	}

	// ここへは来ない
	return 0;
}
