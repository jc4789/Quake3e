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

// Nocturne の音：ミキサーが書く輪（dma.buffer）の中身を、ポンプのスレッドが audio.NLIB の鳴らす流れへ順に写す。
// 流れは一つのスレッドで使う約束なので、書く・問う仕事はポンプだけが行う。

#include <threads.h>

#include "../qcommon/q_shared.h"
#include "../client/snd_local.h"
#include "../client/client.h"

#include <nocturne/audio.h>
#include "nocturne_local.h"

#define RING_SAMPLES	65536	// 輪のモノラルのサンプルの数。2 の冪
#define CHANNELS		2

// ポンプが流れを見る間隔と、その中でポンプが走る時間の取り置き
#define PUMP_PERIOD_NS	( 4 * N_NS_PER_MS )
#define PUMP_BUDGET_NS	( PUMP_PERIOD_NS / 16 )

// ポンプが一度に写す frame の数の上限
#define CHUNK_FRAMES	4096

static struct n_audio_stream	*stream;
static thrd_t					pumpThread;

// ポンプとミキサーが分け合う物。
static mtx_t	ringLock;		// 輪の中身と、下の二つを守る
static uint64_t	ringFrame;		// ポンプが次に読む frame。流れを開いてからの数
static qboolean	pumpStop;


static int SNDDMA_KHzToHz( int khz )
{
	switch ( khz ) {
	case 48: return 48000;
	case 44: return 44100;
	case 22: return 22050;
	case 11: return 11025;
	case 8:  return 8000;
	default: return 0;
	}
}


/*
===============
SNDDMA_Take

輪の次の count frame を chunk へ写し、読む所を進める。写した数を返す。止まるよう言われていれば負。
===============
*/
static int64_t SNDDMA_Take( int16_t *chunk, uint64_t count )
{
	const int16_t *ring = (const int16_t *)dma.buffer;
	uint64_t i;

	mtx_lock( &ringLock );
	if ( pumpStop ) {
		mtx_unlock( &ringLock );
		return -1;
	}
	for ( i = 0; i < count; ) {
		const uint64_t at = ( ringFrame + i ) & ( dma.fullsamples - 1 );
		const uint64_t run = MIN( count - i, dma.fullsamples - at );

		Com_Memcpy( chunk + i * CHANNELS, ring + at * CHANNELS, run * CHANNELS * sizeof( *ring ) );
		i += run;
	}
	ringFrame += count;
	mtx_unlock( &ringLock );

	return (int64_t)count;
}


/*
===============
SNDDMA_Pump

流れがまだ混ぜていない frame を、keep だけ持たせておく。音が切れたら keep を倍にする。
===============
*/
static int SNDDMA_Pump( void *unused )
{
	static int16_t chunk[ CHUNK_FRAMES * CHANNELS ];
	const uint64_t rate = (uint64_t)dma.speed;
	const uint64_t frameBytes = CHANNELS * sizeof( chunk[0] );
	struct n_schedule schedule = { .sched_class = N_SCHEDULE_DEADLINE, .period_ns = PUMP_PERIOD_NS, .budget_ns = PUMP_BUDGET_NS };
	uint64_t keep = 3 * PUMP_PERIOD_NS * rate / N_NS_PER_S;
	uint64_t underruns = 0;
	int64_t taken = 0, given = 0;	// chunk へ写した frame の数と、そのうち流れへ書いた数

	(void)unused;

	n_handle_call( n_thread_self(), N_THREAD_NAME, "sound", 5 );
	// 取り置きを断られたら、普通のスレッドのまま走る
	n_handle_call( n_thread_self(), N_THREAD_SCHEDULE, &schedule, sizeof( schedule ) );

	for ( ;; ) {
		const uint64_t wake = n_clock_after( PUMP_PERIOD_NS );
		struct n_audio_status status = { .bytes = sizeof( status ) };
		uint64_t want = 0;

		if ( n_audio_status( stream, &status ) >= 0 ) {
			if ( status.underruns != underruns ) {
				underruns = status.underruns;
				keep = MIN( keep * 2, status.capacity );
			}
			if ( status.held < keep )
				want = MIN( keep - status.held, CHUNK_FRAMES );
		}

		if ( given == taken ) {
			taken = SNDDMA_Take( chunk, want );
			if ( taken < 0 )
				break;
			given = 0;
		}
		if ( given < taken ) {
			const n_result wrote = n_audio_write( stream, (const uint8_t *)( chunk + given * CHANNELS ),
				(uint64_t)( taken - given ) * frameBytes );

			if ( wrote > 0 )
				given += wrote;
		}

		n_sleep_until( wake );
	}

	return 0;
}


/*
===============
SNDDMA_Init
===============
*/
qboolean SNDDMA_Init( void )
{
	// 左と右、16 bit の符号付きの整数
	struct n_audio_open how = { .bytes = sizeof( how ), .direction = N_AUDIO_OUTPUT,
		.format = { .channels = CHANNELS, .positions = 3, .sample = { .bits = 16, .container = 2 } } };
	n_result r;

	if ( stream )
		return qtrue;

	dma.speed = SNDDMA_KHzToHz( s_khz->integer );
	if ( dma.speed == 0 )
		dma.speed = 22050;

	dma.channels = CHANNELS;
	dma.samplebits = 16;
	dma.isfloat = qfalse;
	dma.samples = RING_SAMPLES;
	dma.fullsamples = RING_SAMPLES / CHANNELS;
	dma.submission_chunk = 1;
	dma.driver = "Nocturne audio";

	how.format.rate = (uint64_t)dma.speed;
	r = n_audio_open( 0, &how, 0, 0, &stream );
	if ( r < 0 ) {
		Com_Printf( S_COLOR_YELLOW "n_audio_open failed, result %i\n", (int)r );
		stream = NULL;
		return qfalse;
	}

	ringFrame = 0;
	pumpStop = qfalse;
	dma.buffer = calloc( RING_SAMPLES, sizeof( int16_t ) );
	if ( dma.buffer && mtx_init( &ringLock, mtx_plain ) == thrd_success ) {
		if ( thrd_create( &pumpThread, SNDDMA_Pump, NULL ) == thrd_success )
			return qtrue;
		mtx_destroy( &ringLock );
	}

	Com_Printf( S_COLOR_YELLOW "Not enough memory for the sound thread\n" );
	free( dma.buffer );
	dma.buffer = NULL;
	n_audio_close( stream );
	stream = NULL;
	return qfalse;
}


/*
===============
SNDDMA_GetDMAPos

return the current sample WRITE position (in mono samples)
inside the recirculating dma buffer, so the mixing code will know
how many sample are required to fill it up.
===============
*/
int SNDDMA_GetDMAPos( void )
{
	uint64_t frame;

	if ( !stream )
		return 0;

	mtx_lock( &ringLock );
	frame = ringFrame;
	mtx_unlock( &ringLock );

	return (int)( ( frame * CHANNELS ) & ( RING_SAMPLES - 1 ) );
}


/*
===============
SNDDMA_Shutdown
===============
*/
void SNDDMA_Shutdown( void )
{
	struct n_audio_status status = { .bytes = sizeof( status ) };

	if ( !stream )
		return;

	mtx_lock( &ringLock );
	pumpStop = qtrue;
	mtx_unlock( &ringLock );
	thrd_join( pumpThread, NULL );
	mtx_destroy( &ringLock );

	if ( n_audio_status( stream, &status ) >= 0 )
		Com_DPrintf( "Nocturne audio: %i frames played, %i underruns (%i ms)\n", (int)status.position, (int)status.underruns,
			(int)( status.underrun_ns / N_NS_PER_MS ) );

	// まだ鳴っていない音を捨ててから閉じるので、閉じた後に残りを鳴らさない
	n_audio_flush( stream );
	n_audio_close( stream );
	stream = NULL;

	free( dma.buffer );
	dma.buffer = NULL;
}


/*
===============
SNDDMA_BeginPainting

ミキサーが輪を書いている間、ポンプは輪を読まない。
===============
*/
void SNDDMA_BeginPainting( void )
{
	if ( stream )
		mtx_lock( &ringLock );
}


void SNDDMA_Submit( void )
{
	if ( stream )
		mtx_unlock( &ringLock );
}
