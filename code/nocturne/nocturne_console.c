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

// プログラムの出力（ログ、起動した端末、致命的な誤りの窓）と、端末からの入力。

#include <threads.h>

#include "../qcommon/q_shared.h"
#include "../qcommon/qcommon.h"

#include "nocturne_local.h"

// ログのスレッドがまだ書いていない行の置き場の大きさ
#define LOG_QUEUE_BYTES ( 256 * 1024 )

// 端末が読まない間、出力が待つ長さ。過ぎれば、その行を捨てる。
#define TERMINAL_WAIT_NS N_NS_PER_S

#define ERROR_WINDOW 1

// 端末から起動された時の、端末のチャンネル。無ければ 0。
static struct {
	n_handle	out;
	n_handle	in;
	n_handle	control;
	qboolean	waiting;	// まだ読んでいない物があるかもしれない
	// 受けた一通の置き場
	struct n_frame *frame;
	uint64_t	capacity;
} terminal;

// 誤りの窓が見せる、最後の出力。
static struct {
	char	text[ 16384 ];
	size_t	length;
} tail;

// 改行まで溜めている行。
static char line[ MAXPRINTMSG ];
static size_t lineLength;


/*
=================
ログ

n_log は OS のサービスが書き終えるまで待つので、別のスレッドが順に書く。
=================
*/
static struct {
	char		text[ LOG_QUEUE_BYTES ];	// NUL で終わる行の輪
	uint64_t	written, read;				// 入れた、取り出した byte の数
	qboolean	started, stop;
	mtx_t		lock;
	cnd_t		changed;
	thrd_t		thread;
} logger;


static int LogThread( void *context )
{
	char text[ MAXPRINTMSG ];

	(void)context;

	mtx_lock( &logger.lock );
	for ( ;; ) {
		size_t length = 0;
		char c;

		while ( logger.read == logger.written && !logger.stop )
			cnd_wait( &logger.changed, &logger.lock );
		if ( logger.read == logger.written )
			break;

		while ( ( c = logger.text[ logger.read++ % LOG_QUEUE_BYTES ] ) != '\0' )
			text[ length++ ] = c;
		cnd_broadcast( &logger.changed );

		mtx_unlock( &logger.lock );
		n_log( (n_text){ (const uint8_t *)text, length } );
		mtx_lock( &logger.lock );
	}
	mtx_unlock( &logger.lock );

	return 0;
}


static qboolean StartLog( void )
{
	if ( logger.started )
		return qtrue;
	if ( mtx_init( &logger.lock, mtx_plain ) != thrd_success )
		return qfalse;
	if ( cnd_init( &logger.changed ) == thrd_success ) {
		logger.stop = qfalse;
		if ( thrd_create( &logger.thread, LogThread, NULL ) == thrd_success )
			return logger.started = qtrue;
		cnd_destroy( &logger.changed );
	}
	mtx_destroy( &logger.lock );
	return qfalse;
}


// 入れた行を全部書き終えてから、スレッドを止める。
static void StopLog( void )
{
	if ( !logger.started )
		return;

	mtx_lock( &logger.lock );
	logger.stop = qtrue;
	cnd_broadcast( &logger.changed );
	mtx_unlock( &logger.lock );

	thrd_join( logger.thread, NULL );
	cnd_destroy( &logger.changed );
	mtx_destroy( &logger.lock );
	logger.started = qfalse;
}


// NUL を含まない text を、一行として書く。
static void LogLine( const char *text, size_t length )
{
	size_t i;

	if ( !StartLog() ) {
		n_log( (n_text){ (const uint8_t *)text, length } );
		return;
	}

	mtx_lock( &logger.lock );
	while ( logger.written - logger.read + length + 1 > LOG_QUEUE_BYTES )
		cnd_wait( &logger.changed, &logger.lock );
	for ( i = 0; i < length; i++ )
		logger.text[ logger.written++ % LOG_QUEUE_BYTES ] = text[i];
	logger.text[ logger.written++ % LOG_QUEUE_BYTES ] = '\0';
	cnd_broadcast( &logger.changed );
	mtx_unlock( &logger.lock );
}


/*
=================
Nocturne_OpenTerminal

起動のフレームの command が持つ端末のチャンネルを受け取る。番号は、添付の 1 から数えた位置。
=================
*/
static n_handle Attachment( const struct n_startup_frame *start, uint64_t number )
{
	return number && number <= start->handle_count ? start->handles[ number - 1 ] : 0;
}


static void Watch( n_handle channel )
{
	const n_handle completions = Nocturne_Completions();

	if ( channel && completions )
		n_handle_watch( channel, N_CHANNEL_RECEIVABLE | N_EVENT_CLOSED, completions, COMPLETION_TERMINAL );
}


void Nocturne_OpenTerminal( const struct n_startup_frame *start, const struct n_command_start *command )
{
	terminal.out = Attachment( start, command->out );
	terminal.in = Attachment( start, command->in );
	terminal.control = Attachment( start, command->ctrl );

	Watch( terminal.in );
	Watch( terminal.control );
	terminal.waiting = terminal.in || terminal.control;	// 見張る前に来ていた物
}


/*
=================
端末への出力
=================
*/
static void SendFrame( const struct n_frame *frame, uint64_t bytes )
{
	if ( n_channel_send_wait( terminal.out, frame, bytes, n_clock_after( TERMINAL_WAIT_NS ) ) == -N_ERR_CLOSED )
		terminal.out = 0;
}


static void SendText( const char *text, size_t length )
{
	struct n_command_text *message;
	struct n_frame_build build;
	struct n_frame *frame;
	uint64_t bytes;

	if ( !terminal.out )
		return;

	message = n_frame_build_begin( &build, sizeof( *message ), PAD( length, 8 ) );
	if ( message )
		message->text = n_frame_build_text( &build, (n_text){ (const uint8_t *)text, length } );
	if ( n_frame_build_end( &build, N_COMMAND_TEXT_SCHEMA, NULL, 0, &frame, &bytes ) < 0 )
		return;
	SendFrame( frame, bytes );
	n_free( frame );
}


static void SendError( const char *text )
{
	const size_t length = strlen( text );
	struct n_command_error *message;
	struct n_frame_build build;
	struct n_frame *frame;
	uint64_t bytes;

	message = n_frame_build_begin( &build, sizeof( *message ), PAD( length, 8 ) );
	if ( message )
		message->message = n_frame_build_text( &build, (n_text){ (const uint8_t *)text, length } );
	if ( n_frame_build_end( &build, N_COMMAND_ERROR_SCHEMA, NULL, 0, &frame, &bytes ) < 0 )
		return;
	SendFrame( frame, bytes );
	n_free( frame );
}


/*
=================
Nocturne_CloseOutput

溜めている行とログを出し終え、端末に終わりを知らせる。
=================
*/
static void FlushLine( void );

void Nocturne_CloseOutput( int status )
{
	const struct n_command_done done = { .status = status };
	struct n_frame *frame;
	uint64_t bytes;

	FlushLine();
	StopLog();

	if ( !terminal.out || n_frame_make( N_COMMAND_DONE_SCHEMA, &done, sizeof( done ), NULL, 0, &frame, &bytes ) < 0 )
		return;
	SendFrame( frame, bytes );
	n_free( frame );
}


/*
=================
Sys_Print

一行ずつ、色の印を除いて、プロセスのログと端末へ出す。Com_Printf は行の途中で区切って呼ぶので、改行まで溜める。
=================
*/

// text の UTF-8 の一字の byte の数。UTF-8 でなければ 0。
static size_t CharacterBytes( const byte *text, size_t left )
{
	const size_t bytes = text[0] < 0x80 ? 1 : text[0] < 0xC2 ? 0 : text[0] < 0xE0 ? 2 : text[0] < 0xF0 ? 3 : text[0] < 0xF5 ? 4 : 0;
	size_t i;

	if ( bytes > left )
		return 0;
	for ( i = 1; i < bytes; i++ ) {
		if ( ( text[i] & 0xC0 ) != 0x80 )
			return 0;
	}
	// 長すぎる形、サロゲート、U+10FFFF の上
	if ( ( text[0] == 0xE0 && text[1] < 0xA0 ) || ( text[0] == 0xED && text[1] >= 0xA0 ) ||
			( text[0] == 0xF0 && text[1] < 0x90 ) || ( text[0] == 0xF4 && text[1] >= 0x90 ) )
		return 0;
	return bytes;
}


static void AppendTail( const char *text, size_t length )
{
	if ( length > sizeof( tail.text ) / 2 )
		return;
	if ( tail.length + length > sizeof( tail.text ) ) {
		// 古い方の行を落とす
		size_t drop = tail.length + length - sizeof( tail.text ) / 2;

		while ( drop < tail.length && tail.text[ drop - 1 ] != '\n' )
			drop++;
		memmove( tail.text, tail.text + drop, tail.length - drop );
		tail.length -= drop;
	}
	memcpy( tail.text + tail.length, text, length );
	tail.length += length;
}


static void FlushLine( void )
{
	size_t i = 0;

	if ( !lineLength )
		return;

	while ( i < lineLength ) {
		const size_t bytes = CharacterBytes( (const byte *)line + i, lineLength - i );

		if ( !bytes )
			line[i] = '?';
		i += bytes ? bytes : 1;
	}

	LogLine( line, lineLength );
	SendText( line, lineLength );
	AppendTail( line, lineLength );
	AppendTail( "\n", 1 );
	lineLength = 0;
}


void Sys_Print( const char *msg )
{
	while ( *msg != '\0' ) {
		if ( Q_IsColorString( msg ) ) {
			msg += 2;
			continue;
		}
		if ( *msg == '\n' ) {
			FlushLine();
		} else if ( ( *msg >= ' ' && *msg != 127 ) || *msg == '\t' ) {
			if ( lineLength == sizeof( line ) )
				FlushLine();
			line[ lineLength++ ] = *msg;
		}
		msg++;
	}
}


/*
=================
Sys_ConsoleInput

端末から来た次の行を返す。無ければ NULL。端末の中断は quit になる。
=================
*/
static n_result Receive( n_handle *channel )
{
	n_result r;

	if ( !*channel )
		return -N_ERR_NOT_READY;

	r = n_channel_take( *channel, false, NULL, &terminal.frame, &terminal.capacity );
	if ( r == -N_ERR_CLOSED )
		*channel = 0;
	return r;
}


char *Sys_ConsoleInput( void )
{
	static char command[ MAX_STRING_CHARS ];
	struct n_command_input input;
	struct n_command_text piped;
	struct n_frame_slice slice;
	n_text text;
	n_result r;

	if ( !terminal.waiting && !Nocturne_Happened( COMPLETION_TERMINAL ) )
		return NULL;
	terminal.waiting = qtrue;

	while ( ( r = Receive( &terminal.control ) ) >= 0 ) {
		const qboolean interrupt = n_frame_fits( terminal.frame, (uint64_t)r ) && n_frame_is( terminal.frame, N_COMMAND_INTERRUPT_SCHEMA );

		n_frame_close( terminal.frame, (uint64_t)r );
		if ( interrupt )
			return strcpy( command, "quit" );
	}

	while ( ( r = Receive( &terminal.in ) ) >= 0 ) {
		qboolean taken = qfalse;

		if ( N_FRAME_READ( terminal.frame, (uint64_t)r, N_COMMAND_INPUT_SCHEMA, &input ) >= 0 ) {
			slice = input.line;
			taken = qtrue;
		} else if ( N_FRAME_READ( terminal.frame, (uint64_t)r, N_COMMAND_TEXT_SCHEMA, &piped ) >= 0 ) {
			// 前のコマンドの出力が、パイプで来る
			slice = piped.text;
			taken = qtrue;
		}
		if ( taken && n_frame_read_text( terminal.frame, slice, &text ) && text.byte_len < sizeof( command ) ) {
			memcpy( command, text.utf8_ptr, text.byte_len );
			command[ text.byte_len ] = '\0';
		} else {
			taken = qfalse;
		}
		n_frame_close( terminal.frame, (uint64_t)r );
		if ( taken )
			return command;
	}

	terminal.waiting = qfalse;
	return NULL;
}


/*
=================
致命的な誤りの窓
=================
*/
typedef struct {
	n_text		language;	// BCP 47
	const char	*title;
	const char	*heading;
	const char	*copy;
	const char	*quit;
} errorWords_t;

static const errorWords_t errorWords[] = {
	{ { (const uint8_t *)"en", 2 }, "Quake3e error", "Quake3e has stopped", "Copy", "Quit" },
	{ { (const uint8_t *)"ja", 2 }, "Quake3e のエラー", "Quake3e は続けられなくなりました", "コピー", "終了" },
};


static void CopyError( const char *error )
{
	const size_t length = strlen( error );
	char *text = malloc( length + 2 + tail.length );

	if ( !text )
		return;
	memcpy( text, error, length );
	text[ length ] = text[ length + 1 ] = '\n';
	memcpy( text + length + 2, tail.text, tail.length );
	ui_clipboard_set( text, length + 2 + tail.length );
	free( text );
}


static void TextNode( struct view_message *m, const char *text, size_t length )
{
	view_node( m, "text" );
	view_strn( m, "text", text, length );
	view_num( m, "wrap", 1 );
}


static void ErrorWindow( const char *error )
{
	const n_result chosen = n_language_choose( (n_text){ 0 }, &errorWords[0].language, ARRAY_LEN( errorWords ), sizeof( errorWords[0] ) );
	const errorWords_t *words = &errorWords[ chosen < 0 ? 0 : chosen ];
	struct ui_session *session;
	struct view_message m;
	struct view_event e;
	uint32_t copy, quit;
	qboolean open = qtrue;

	if ( ui_session_new( &session ) < 0 )
		return;
	if ( view_window_open( session, ERROR_WINDOW, 640, 420, UI_WINDOW_FLAGS_RESIZABLE | UI_WINDOW_FLAGS_CENTER, words->title, NULL, NULL ) < 0 ) {
		ui_session_free( session );
		return;
	}

	view_start( &m, ERROR_WINDOW );
	view_node( &m, "column" );
	view_num( &m, "padding", 16 );
	view_num( &m, "gap", 12 );
		view_node( &m, "text" );
		view_str( &m, "text", words->heading );
		view_str( &m, "style", "heading" );
		view_end( &m );
		TextNode( &m, error, strlen( error ) );
		view_end( &m );
		view_node( &m, "scroll" );
		view_num( &m, "grow", 1 );
		view_str( &m, "width", "fill" );
			TextNode( &m, tail.text, tail.length );
			view_num( &m, "mono", 1 );
			view_num( &m, "size", 12 );
			view_end( &m );
			view_node( &m, "spacer" );
			view_num( &m, "height", 1 );
			view_num( &m, "reveal", 1 );
			view_end( &m );
		view_end( &m );
		view_node( &m, "row" );
		view_num( &m, "gap", 8 );
		view_str( &m, "justify", "end" );
			copy = view_node( &m, "button" );
			view_str( &m, "text", words->copy );
			view_end( &m );
			quit = view_node( &m, "button" );
			view_str( &m, "text", words->quit );
			view_str( &m, "variant", "primary" );
			view_end( &m );
		view_end( &m );
	view_end( &m );
	if ( view_send( session, &m ) < 0 ) {
		ui_session_free( session );
		return;
	}

	while ( open && ui_session_has_windows( session ) ) {
		char text[ 32 ];

		ui_session_wait( session, -1 );
		while ( open && view_next_event( session, &e, text, sizeof( text ) ) ) {
			if ( e.kind == UI_VIEW_EVENT_CLOSE )
				open = qfalse;
			else if ( e.kind == UI_VIEW_EVENT_CLICK && e.node == copy )
				CopyError( error );
			else if ( e.kind == UI_VIEW_EVENT_CLICK && e.node == quit )
				open = qfalse;
			else if ( e.kind == UI_VIEW_EVENT_KEY && !( e.flags & UI_VIEW_UP ) && ( !strcmp( e.text, "Escape" ) || !strcmp( e.text, "Enter" ) ) )
				open = qfalse;
		}
	}

	ui_session_free( session );
}


void Nocturne_ShowError( const char *error )
{
	FlushLine();

	if ( terminal.out )
		SendError( error );
	else
		ErrorWindow( error );
}
