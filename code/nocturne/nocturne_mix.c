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

// 音の混ぜ合わせのベクターのループ（client/snd_mix.c が呼ぶ）。どの関数も、下限の命令で動く道と、AVX-512 を持つ CPU の道を持つ。

#include <string.h>

#include "../client/snd_local.h"

#define WIDE_PATH [[nocturne::path("avx512f,avx512bw,avx512vl")]]

typedef int32_t [[nocturne::vector(16)]] int32x16_t;
typedef int16_t [[nocturne::vector(16)]] int16x16_t;
typedef int16_t [[nocturne::vector(8)]] int16x8_t;

// 左右の音量を交互に並べる。
#define VOLUMES(l, r) ((int32x16_t){ l, r, l, r, l, r, l, r, l, r, l, r, l, r, l, r })

// 混ぜた音（8 bit の小数を持つ）の小数を落とし、16 bit に切り詰める。
#define PACK(mixed) \
	nocturne_convert( nocturne_vector_min( nocturne_vector_max( (mixed) >> 8, VOLUMES( -32768, -32768 ) ), VOLUMES( 32767, 32767 ) ), int16x16_t )

// 左右の組が並ぶ音に音量を掛ける。
#define SCALE(stereo, volumes) ( ( nocturne_convert( stereo, int32x16_t ) * (volumes) ) >> 8 )

// モノラルの音を左右の組に並べる。
#define SPREAD(mono) nocturne_vector_shuffle( mono, mono, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6, 7, 7 )


// src の count 個の混ぜた音を 16 bit にして dst へ書く。
WIDE_PATH void S_PackSamples16( const int32_t *src, short *dst, int count )
{
	int32x16_t mixed;
	int16x16_t packed;

	for ( ; count >= 16; count -= 16, src += 16, dst += 16 ) {
		memcpy( &mixed, src, sizeof( mixed ) );
		packed = PACK( mixed );
		memcpy( dst, &packed, sizeof( packed ) );
	}

	if ( count > 0 ) {
		mixed = VOLUMES( 0, 0 );
		memcpy( &mixed, src, count * sizeof( *src ) );
		packed = PACK( mixed );
		memcpy( dst, &packed, count * sizeof( *dst ) );
	}
}


// モノラルの音 src の count 個に左右の音量を掛け、samp へ足す。
WIDE_PATH void S_MixMono16( portable_samplepair_t *samp, const short *src, int count, int32_t leftvol, int32_t rightvol )
{
	const int32x16_t volumes = VOLUMES( leftvol, rightvol );
	int16x8_t mono;
	int32x16_t mixed;

	for ( ; count >= 8; count -= 8, src += 8, samp += 8 ) {
		memcpy( &mono, src, sizeof( mono ) );
		memcpy( &mixed, samp, sizeof( mixed ) );
		mixed += SCALE( SPREAD( mono ), volumes );
		memcpy( samp, &mixed, sizeof( mixed ) );
	}

	if ( count > 0 ) {
		mono = (int16x8_t){ 0 };
		mixed = VOLUMES( 0, 0 );
		memcpy( &mono, src, count * sizeof( *src ) );
		memcpy( &mixed, samp, count * sizeof( *samp ) );
		mixed += SCALE( SPREAD( mono ), volumes );
		memcpy( samp, &mixed, count * sizeof( *samp ) );
	}
}


// 左右の組が並ぶ音 src の count 組に左右の音量を掛け、samp へ足す。
WIDE_PATH void S_MixStereo16( portable_samplepair_t *samp, const short *src, int count, int32_t leftvol, int32_t rightvol )
{
	const int32x16_t volumes = VOLUMES( leftvol, rightvol );
	int16x16_t stereo;
	int32x16_t mixed;

	for ( ; count >= 8; count -= 8, src += 16, samp += 8 ) {
		memcpy( &stereo, src, sizeof( stereo ) );
		memcpy( &mixed, samp, sizeof( mixed ) );
		mixed += SCALE( stereo, volumes );
		memcpy( samp, &mixed, sizeof( mixed ) );
	}

	if ( count > 0 ) {
		stereo = (int16x16_t){ 0 };
		mixed = VOLUMES( 0, 0 );
		memcpy( &stereo, src, count * 2 * sizeof( *src ) );
		memcpy( &mixed, samp, count * sizeof( *samp ) );
		mixed += SCALE( stereo, volumes );
		memcpy( samp, &mixed, count * sizeof( *samp ) );
	}
}
