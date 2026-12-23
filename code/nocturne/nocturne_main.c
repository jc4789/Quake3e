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

// Nocturne の起動、終了、時刻、眠り、ライブラリー。

#include "../qcommon/q_shared.h"
#include "../qcommon/qcommon.h"
#include "../client/client.h"

#include "nocturne_local.h"

// 時間の起点：プログラムの入口に着いた時。
static uint64_t timeBase;


int Nocturne_Milliseconds( uint64_t clock )
{
	return clock > timeBase ? (int)( ( clock - timeBase ) / N_NS_PER_MS ) : 0;
}


int Sys_Milliseconds( void )
{
	return Nocturne_Milliseconds( n_clock_monotonic() );
}


int64_t Sys_Microseconds( void )
{
	return (int64_t)( ( n_clock_monotonic() - timeBase ) / N_NS_PER_US );
}


/*
==================
完了の待ち行列
==================
*/
static struct n_io io;
static uint64_t happened;	// 起きて、まだ見ていない事の key の bit

n_handle Nocturne_Completions( void )
{
	if ( !io.cq )
		n_io_open( n_process_startup()->job, n_memory_page_bytes() / sizeof( struct n_completion ), &io );

	return io.cq;
}


void Nocturne_Wait( uint64_t deadline )
{
	struct n_completion completion;
	qboolean any = qfalse;

	if ( !Nocturne_Completions() ) {
		n_sleep_until( deadline );
		return;
	}

	while ( n_cq_take( io.complete, &completion ) ) {
		Nocturne_Notice( completion.key );
		any = qtrue;
	}
	if ( !any && deadline && n_io_next( &io, &completion, deadline ) >= 0 )
		Nocturne_Notice( completion.key );
}


void Nocturne_Notice( uint64_t key )
{
	happened |= 1ull << key;
}


qboolean Nocturne_Happened( uint64_t key )
{
	const uint64_t bit = 1ull << key;
	const qboolean yes = ( happened & bit ) != 0;

	happened &= ~bit;
	return yes;
}


/*
==================
Sys_Sleep

msec ミリ秒止まる。負の msec は、網のパケットか端末の入力が来るまで待つ。
==================
*/
void Sys_Sleep( int msec )
{
	if ( msec < 0 ) {
		// マップを読んでいない専用サーバーだけがここへ来る
		if ( NET_Sleep( 0 ) )
			Nocturne_Wait( N_CLOCK_NEVER );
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
ライブラリー

ネイティブの VM のモジュールは .NLIB である。OS がイメージを読み込むのは、プログラムのノードが直に持つファイルだけなので、
ゲームのフォルダーの中の物（baseq3\uix86_64.NLIB）は、名前の頭にフォルダーを付けてノードに置く（baseq3.uix86_64.NLIB）。
読み込んだイメージはプロセスの終わりまで外れず、同じファイルを読み込み直せば同じイメージが返る。
==================
*/
static int loadFunctionErrors;

static void LibraryPath( const char *ospath, char *path, int size )
{
	const char *base = Sys_Pwd();
	const size_t baseLength = strlen( base );
	char *s;

	Q_strncpyz( path, ospath, size );
	if ( Q_stricmpn( path, base, (int)baseLength ) || path[ baseLength ] != PATH_SEP )
		return;
	for ( s = path + baseLength + 1; *s; s++ ) {
		if ( *s == PATH_SEP || *s == PATH_SEP_FOREIGN )
			*s = '.';
	}
}


void *Sys_LoadLibrary( const char *ospath )
{
	char name[ MAX_OSPATH * 2 ];
	alignas( struct n_frame ) uint8_t failure[ 1024 ];
	const struct n_frame *frame = (const struct n_frame *)failure;
	const struct n_image *image;
	struct n_link_failure why;
	n_text library, symbol;
	n_handle file;
	n_result r;

	LibraryPath( ospath, name, sizeof( name ) );
	r = Nocturne_OpenPath( name, N_STORE_ACCESS_READ | N_STORE_ACCESS_LOAD, 0, (n_text){ 0 }, &file );
	if ( r < 0 ) {
		// 探す道（FS_LoadLibrary）の中の無いファイルは失敗として伝えない
		if ( r != -N_ERR_NOT_FOUND )
			Com_Printf( "Sys_LoadLibrary: can't open %s, result %i\n", name, (int)r );
		return NULL;
	}

	Com_Memset( failure, 0, sizeof( failure ) );
	r = n_library_load( 0, file, (struct n_frame *)failure, sizeof( failure ), &image );
	n_handle_close( file );
	if ( r < 0 ) {
		Com_Printf( "Sys_LoadLibrary: can't load %s, result %i\n", name, (int)r );
		if ( N_FRAME_READ( frame, sizeof( failure ), N_LINK_FAILURE_SCHEMA, &why ) >= 0 &&
				n_frame_read_text( frame, why.library, &library ) && n_frame_read_text( frame, why.symbol, &symbol ) )
			Com_Printf( "...library %.*s, symbol %.*s\n", (int)library.byte_len, library.utf8_ptr, (int)symbol.byte_len, symbol.utf8_ptr );
		return NULL;
	}

	return (void *)image;
}


void *Sys_LoadFunction( void *handle, const char *name )
{
	void *symbol;

	if ( n_image_symbol( handle, (n_text){ (const uint8_t *)name, strlen( name ) }, NULL, 0, &symbol ) < 0 ) {
		Com_Printf( "Sys_LoadFunction: %s is not exported\n", name );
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
NORETURN void Sys_Exit( int code )
{
	Nocturne_CloseOutput( code );
	exit( code );
}


NORETURN void Sys_Quit( void )
{
	CL_Shutdown( "", qtrue );

	Sys_Exit( 0 );
}


NORETURN FORMAT_PRINTF(1, 2) void QDECL Sys_Error( const char *format, ... )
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

	Nocturne_ShowError( text );

	Sys_Exit( 1 );
}


/*
==================
コマンドライン

端末のコマンドの型付きの引数か、シェルの起動の項目の動作の文を、一行の Quake のコマンドラインにする。ほかの起動では空。
==================
*/

// line の終わりに text を足す。空白を含む物と空の物は " で囲む。
static void AddArgument( char **line, const char *prefix, n_text text )
{
	const size_t length = strlen( *line );
	const qboolean quote = text.byte_len == 0 || memchr( text.utf8_ptr, ' ', text.byte_len );
	const size_t capacity = length + 1 + strlen( prefix ) + text.byte_len + 2 + 1;

	*line = realloc( *line, capacity );
	Com_sprintf( *line + length, capacity - length, quote ? "%s%s\"%.*s\"" : "%s%s%.*s", length ? " " : "", prefix,
		(int)text.byte_len, (const char *)text.utf8_ptr );
}


static void AddCommandArguments( char **line, const struct n_frame *frame, const struct n_command_start *command )
{
	const struct n_command_arg *args = n_frame_array( frame, command->args, sizeof( *args ) );
	uint64_t i;

	for ( i = 0; args && i < command->args.count; i++ ) {
		char number[ 32 ];
		n_text text;

		switch ( args[i].kind ) {
		case N_COMMAND_ARG_NUMBER:
			Com_sprintf( number, sizeof( number ), "%lld", (long long)args[i].number );
			AddArgument( line, "", (n_text){ (const uint8_t *)number, strlen( number ) } );
			break;
		case N_COMMAND_ARG_FLAG:
			if ( n_frame_read_text( frame, args[i].name, &text ) )
				AddArgument( line, text.byte_len == 1 ? "-" : "--", text );
			break;
		default:
			if ( n_frame_read_text( frame, args[i].text, &text ) )
				AddArgument( line, "", text );
			break;
		}
	}
}


static char *CommandLine( const struct n_startup_frame *start )
{
	struct n_command_start command;
	struct n_program_action action;
	char *line = calloc( 1, 1 );
	n_text text;

	if ( !start->frame )
		return line;

	if ( N_FRAME_READ( start->frame, start->frame_bytes, N_COMMAND_START_SCHEMA, &command ) >= 0 ) {
		Nocturne_OpenTerminal( start, &command );
		AddCommandArguments( &line, start->frame, &command );
	} else if ( N_FRAME_READ( start->frame, start->frame_bytes, N_PROGRAM_ACTION_SCHEMA, &action ) >= 0 &&
			n_frame_read_text( start->frame, action.action, &text ) ) {
		line = realloc( line, text.byte_len + 1 );
		memcpy( line, text.utf8_ptr, text.byte_len );
		line[ text.byte_len ] = '\0';
	}

	return line;
}


int64_t n_process_entry( const struct n_startup_frame *start )
{
	char con_title[ MAX_CVAR_VALUE_STRING ];
	int xpos, ypos;
	char *cmdline;

	timeBase = n_clock_monotonic();

	cmdline = CommandLine( start );
	Com_EarlyParseCmdLine( cmdline, con_title, sizeof( con_title ), &xpos, &ypos );

	Com_Init( cmdline );

	while ( 1 ) {
		IN_Frame();
		Com_Frame( CL_NoDelay() );
	}

	// ここへは来ない
	return 0;
}
