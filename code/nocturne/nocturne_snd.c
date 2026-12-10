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

// Nocturne の音：ミキサーが書く輪（dma.buffer）を、audio.NLIB の鳴らす流れ（n_audio_open）へ順に書く。
// 輪の読み位置は、流れが聞かせ終えた frame の数（n_audio_status の position）で、ミキサーはその先を書く。
// 流れは一つのスレッドで使う約束なので、書く・問う仕事はポンプのスレッドだけが行い、位置は atomic で渡す。

#include <stdatomic.h>
#include <threads.h>

#include "../qcommon/q_shared.h"
#include "../client/snd_local.h"
#include "../client/client.h"

#include <nocturne/audio.h>
#include "nocturne_local.h"

#define RING_SAMPLES		65536	// 輪のモノラルのサンプルの数：32768 frame、48 kHz で 0.68 秒
#define KEEP_AHEAD_MS		80		// ポンプが、聞こえている音からどれだけ先まで流れへ書いておくか
#define PUMP_SLEEP_MS		1
#define MAX_CHUNK_FRAMES	4096

static struct n_audio_stream *stream;
static qboolean snd_inited;
static atomic_bool pumpStop;
static atomic_uint_fast64_t playedFrames;
static thrd_t pumpThread;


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
SNDDMA_Pump

書いた所からの輪の中身で、流れを聞こえている所から KEEP_AHEAD_MS 先まで満たしておく。
一周ごとに一つ以上の frame を書くか、1 ミリ秒止まる。pumpStop が立てば終わる。
===============
*/
static int SNDDMA_Pump( void *unused )
{
	const uint64_t ringFrames = (uint64_t)dma.fullsamples;
	const uint64_t frameBytes = (uint64_t)dma.channels * ( dma.samplebits / 8 );
	const uint64_t keepFrames = (uint64_t)dma.speed * KEEP_AHEAD_MS / 1000;
	uint64_t sent = 0;

	(void)unused;

	while ( !atomic_load( &pumpStop ) ) {
		struct n_audio_status status = { .bytes = sizeof( status ) };

		if ( n_audio_status( stream, &status ) < 0 ) {
			n_sleep_until( n_clock_after( PUMP_SLEEP_MS * N_NS_PER_MS ) );
			continue;
		}

		atomic_store( &playedFrames, status.position );

		if ( sent - status.position < keepFrames ) {
			uint64_t at = sent % ringFrames;
			uint64_t count = keepFrames - ( sent - status.position );
			n_result taken;

			if ( count > MAX_CHUNK_FRAMES )
				count = MAX_CHUNK_FRAMES;
			if ( count > ringFrames - at )
				count = ringFrames - at;

			taken = n_audio_write( stream, (const uint8_t *)dma.buffer + at * frameBytes, count * frameBytes );
			if ( taken > 0 ) {
				sent += (uint64_t)taken;
				continue;
			}
		}

		n_sleep_until( n_clock_after( PUMP_SLEEP_MS * N_NS_PER_MS ) );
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
	struct n_audio_open how = { .bytes = sizeof( how ), .direction = N_AUDIO_OUTPUT };
	n_result r;

	if ( snd_inited )
		return qtrue;

	dma.speed = SNDDMA_KHzToHz( s_khz->integer );
	if ( dma.speed == 0 )
		dma.speed = 22050;

	dma.channels = 2;
	dma.samplebits = 16;
	dma.isfloat = 0;
	dma.samples = RING_SAMPLES;
	dma.fullsamples = dma.samples / dma.channels;
	dma.submission_chunk = 1;
	dma.driver = "Nocturne audio";

	// 左と右（USB Audio 2.0 の 4.1 の bmChannelConfig の D0 と D1）、16 bit の符号付きの整数
	how.format = (struct n_audio_format){ .rate = (uint64_t)dma.speed, .channels = (uint64_t)dma.channels, .positions = 3,
		.sample = { .bits = 16, .container = 2, .floating = 0 } };
	how.frames = (uint64_t)dma.speed * KEEP_AHEAD_MS / 1000;

	r = n_audio_open( 0, &how, 0, 0, &stream );
	if ( r < 0 ) {
		Com_Printf( "n_audio_open が失敗した：%i\n", (int)-r );
		stream = NULL;
		return qfalse;
	}

	dma.buffer = calloc( 1, (size_t)dma.samples * ( dma.samplebits / 8 ) );
	if ( !dma.buffer ) {
		n_audio_close( stream );
		stream = NULL;
		return qfalse;
	}

	atomic_store( &playedFrames, 0 );
	atomic_store( &pumpStop, false );

	if ( thrd_create( &pumpThread, SNDDMA_Pump, NULL ) != thrd_success ) {
		Com_Printf( "音のスレッドを始められない\n" );
		free( dma.buffer );
		dma.buffer = NULL;
		n_audio_close( stream );
		stream = NULL;
		return qfalse;
	}

	Com_Printf( "Nocturne の音：%i Hz、%i チャンネル、16 bit、輪は %i frame\n", dma.speed, dma.channels, dma.fullsamples );

	snd_inited = qtrue;
	return qtrue;
}


/*
===============
SNDDMA_GetDMAPos

聞こえている音の輪の位置（モノラルのサンプルの数）。
===============
*/
int SNDDMA_GetDMAPos( void )
{
	uint64_t frames = atomic_load( &playedFrames );

	return (int)( ( frames % (uint64_t)dma.fullsamples ) * (uint64_t)dma.channels );
}


/*
===============
SNDDMA_Shutdown
===============
*/
void SNDDMA_Shutdown( void )
{
	if ( !snd_inited )
		return;

	atomic_store( &pumpStop, true );
	thrd_join( pumpThread, NULL );

	// まだ鳴っていない音を捨ててから閉じるので、閉じた後に残りを鳴らさない
	n_audio_flush( stream );
	n_audio_close( stream );
	stream = NULL;

	free( dma.buffer );
	dma.buffer = NULL;

	snd_inited = qfalse;
}


// ミキサーが輪を書き、ポンプは聞こえている位置の後ろを読む（音の装置の DMA が輪を読むのと同じ）。どちらもロックを
// 持たない。
void SNDDMA_BeginPainting( void )
{
}


void SNDDMA_Submit( void )
{
}
